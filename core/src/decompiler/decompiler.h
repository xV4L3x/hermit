// Private header. The free functions are declared here so the unit tests can
// call them without going through HBCFile::decompile().
#pragma once

#include "hbc/hbc.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace hbc {

// What the analyses know about one instruction, in render form (built by
// HBCFile::decompile() from value_flow(), env_accesses(), resolved_calls()).
// Empty strings mean "nothing known": the emitter then falls back to the plain
// register / slot names.
struct InstrAnnot {
    // Per operand: the name of the value a SOURCE register holds (module_2,
    // module_2.AppRegistry, require, exports, dependencyMap[3], func_84, ...).
    // Never set for a destination register.
    std::vector<std::string> operandNames;
    std::string slotName;   // Load/Store*Environment: the resolved slot's name
    std::string loadValue;  // LoadFromEnvironment: the name of the loaded value
    bool dropThis   = false;  // Call1-4: `this` is undefined -> f(args)
    bool methodCall = false;  // Call1-4: `this` is the callee's base -> base.m(args)
    std::string comment;      // appended as `// comment`
};

// Everything needed to turn raw operands (register, string and function
// indices) into readable JS identifiers.
struct DecompileContext {
    // Display name per register: rN, `this` or param_N.
    const std::vector<std::string>&  regNames;
    // The function table, to name the target of CreateClosure*/CallDirect*.
    const std::vector<FunctionInfo>& functions;
    // Raw strings. Never use Operand::resolvedString: it carries the
    // " [identifier]" / " [string]" suffix.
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
};

// One leaf (non control-flow) instruction as a line of pseudo-JS; also Ret and
// Throw. Jumps are consumed by structureCFG. Returns "" for VM bookkeeping with
// no JS equivalent (CreateEnvironment, ProfilePoint, ...): the caller skips it
// without emitting an empty line.
std::string emitExpression(const Instruction& instr, const DecompileContext& ctx);

// Rebuilds the control flow (if/else, loops, switch, try/catch, yield) from the
// CFG and returns the function body (no signature). A function it can't rebuild
// faithfully (irreducible CFG) is dumped per block under "// unstructured
// region: B<n>" comments, with its jumps as comments.
std::string structureCFG(
    const CFGData&                            cfg,
    const std::vector<ExceptionHandlerInfo>&  exceptionHandlers,
    const std::vector<SourceLocation>&        srcLocs,
    const DecompileContext&                   ctx,
    bool                                      isGenerator = false);

} // namespace hbc
