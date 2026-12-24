// Private header. The free functions are declared here so the unit tests can
// call them without going through HBCFile::decompile().
#pragma once

#include "hbc/hbc.h"

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace hbc {

class FormatVersion;

// What the analyses know about one instruction, in render form (built by
// HBCFile::decompile() from value_flow(), env_accesses(), resolved_calls()).
// Empty strings mean "nothing known": the emitter then falls back to the plain
// register / slot names.
struct LiteralRef { uint32_t keys = 0, count = 0, values = 0; };  // offsets in the literal buffers

// The elements of a new array: a literal's, then the ones held by `regs`, then
// `...spread`.
struct ListText {
    const Instruction*    literal = nullptr;  // NewArrayWithBuffer*
    std::vector<uint32_t> regs;
    uint32_t              spread = 0;
};

// HermesBuiltin.arraySpread / copyDataProperties written as `[..., ...x]` or
// `{...}`, assigned to every register that goes on being used.
struct SpreadText {
    std::vector<uint32_t>   targets;
    std::optional<ListText> list;      // arraySpread
    std::optional<uint32_t> base;      // copyDataProperties: the object so far, if not empty
    uint32_t                source = 0;
};

// HermesBuiltin.apply on such an array: a call with a spread argument.
struct ApplyText {
    ListText                list;
    std::optional<uint32_t> methodId;  // string id: the callee is `this`.<methodId>
};

struct InstrAnnot {
    // Per operand: the name of the value a SOURCE register holds (module_2,
    // module_2.AppRegistry, require, exports, dependencyMap[3], func_84, ...).
    // Never set for a destination register.
    std::vector<std::string> operandNames;
    std::string slotName;   // Load/Store*Environment: the resolved slot's name
    std::string loadValue;  // LoadFromEnvironment: the name of the loaded value
    std::string globalName; // TryGetById: written as this name, an error if there is none
    std::string newScope;   // Create*Environment: the line that marks where it runs
    bool dropThis   = false;  // `this` is undefined -> f(args)
    bool methodCall = false;  // Call1-4: `this` is the callee's base -> base.m(args)
    std::optional<uint32_t> methodId;    // string id: the callee is `this`.<methodId>
    bool isThis     = false;  // NewObjectWithParent: `this` of a base class constructor
    std::optional<bool> isEmpty;  // ThrowIfEmpty, ThrowIfThisInitialized: what is tested, if known
    bool selectsNew = false;  // SelectObject after `new`: a plain copy of its result
    std::optional<uint32_t> newInto;     // Construct: register that gets the new object
    bool drop       = false;  // the instruction has no effect of its own in JS
    // Accessor definitions: whether the getter / setter register holds one.
    // Unset when unknown (an absent one is `undefined` in the bytecode).
    std::optional<bool> hasGetter, hasSetter;
    bool defineOwn  = false;  // own property store that an accessor could intercept
    // The last argument of a CallBuiltin, or the key of an own property store,
    // when it is a small integer constant, `undefined` or `null`.
    std::optional<uint32_t> lastArg;
    bool lastIsUndefined = false, lastIsNull = false;
    std::optional<SpreadText> spread;
    std::optional<ApplyText>  apply;
    bool isRestParam = false; // copyRestArgs: the function's rest parameter
    std::optional<LiteralRef> literal;   // NewObjectWithBuffer*, v98+
    std::optional<uint32_t>   slotKey;   // PutOwnBySlotIdx: string id of the property
    std::optional<uint32_t>   slotIndex; // PutOwnBySlotIdx: the property, if named by an integer
    std::vector<uint32_t>     templateRaw;  // getTemplateObject: string ids of the raw parts
    std::string comment;      // appended as `// comment`
};

// Everything needed to turn raw operands (register, string and function
// indices) into readable JS identifiers.
struct DecompileContext {
    // Display name per register: rN, `this` or param_N.
    const std::vector<std::string>&  regNames;
    // The function table, to name the target of CreateClosure*/CallDirect*.
    const std::vector<FunctionInfo>& functions;
    // Raw strings (HBCFile::strings_wtf8()). Never use Operand::resolvedString:
    // it carries the " [identifier]" / " [string]" suffix.
    const std::vector<std::string>&  strings;
    // Variables of this function's OWN scope (scope_variables()), indexed by
    // environment slot (slot N is position N).
    const std::vector<std::string>&  envSlotNames;
    // Register holding the environment created by this function (its first
    // CreateEnvironment), or -1. Store/LoadFromEnvironment on that register use
    // envSlotNames. On any other register (an outer function's environment, from
    // GetEnvironment) they fall back to envSlot_N: resolving those would mean
    // walking the closure chain, and a wrong name is worse than a placeholder.
    int64_t ownEnvReg = -1;
    // File-wide literal buffers (HBCFile::array_buffer() etc.).
    // NewArrayWithBuffer/NewObjectWithBuffer carry an offset into them, decoded
    // to render a real `[...]` / `{...}` literal.
    const std::string& arrayBuffer;
    const std::string& objKeyBuffer;
    const std::string& objValueBuffer;
    // The BigInt Table (HBCFile::bigints()), for LoadConstBigInt*.
    const std::vector<BigIntInfo>& bigints;
    // Per-instruction analysis results by offset, or nullptr (plain rendering).
    const std::unordered_map<uint32_t, InstrAnnot>* annots = nullptr;
    // Names of the JS parameters (without `this`), or nullptr for param_N.
    const std::vector<std::string>* paramNames = nullptr;
    // Register of the outgoing `this` of a call, the arguments being in the ones
    // below it; -1 when unknown.
    int64_t thisReg = -1;
    // For the names of builtins, or nullptr.
    const FormatVersion* format = nullptr;
    // Source of a closure as a function expression, or "" to name it instead.
    // Unset: always name it.
    std::function<std::string(const Instruction&, uint32_t)> closureText;
    // Whether the body of this generator function is resumed with [value, returning]
    // (see structureCFG). Unset: never.
    std::function<bool(uint32_t)> resumedWithFlag;
    // The body is written as the constructor of `class ... extends`: `super(...)` works.
    bool inDerivedConstructor = false;
};

// One leaf (non control-flow) instruction as a line of pseudo-JS; also Ret and
// Throw. Jumps are consumed by structureCFG. Returns "" for VM bookkeeping with
// no JS equivalent (CreateEnvironment, ProfilePoint, ...): the caller skips it
// without emitting an empty line.
std::string emitExpression(const Instruction& instr, const DecompileContext& ctx);

struct BodyKind {
    bool generator = false;  // has yields (starts with StartGenerator)
    bool async     = false;  // ... which are the awaits of an async function
    // The first yield only marks the end of the parameters' default values.
    bool setupYield = false;
};

// Rebuilds the control flow (if/else, loops, switch, try/catch, yield) from the
// CFG and returns the function body (no signature). A function it can't rebuild
// faithfully (irreducible CFG) is dumped per block under "// unstructured
// region: B<n>" comments, with its jumps as comments.
// `resumedWithFlag` is set when a generator runs code of its own on .return()
// (a `finally`): each `yield` then gives [value, returning], as in the bytecode,
// and the caller must drive the generator accordingly.
std::string structureCFG(
    const CFGData&                            cfg,
    const std::vector<ExceptionHandlerInfo>&  exceptionHandlers,
    const std::vector<SourceLocation>&        srcLocs,
    const DecompileContext&                   ctx,
    BodyKind                                  kind = {},
    bool*                                     resumedWithFlag = nullptr);

} // namespace hbc
