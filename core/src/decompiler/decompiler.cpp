// Decompiler: per-instruction expression emitter, CFG structurer and the
// HBCFile::decompile() formatter. Uses only HBCFile's public API.

#include "decompiler/decompiler.h"
#include "cfg/cfg.h"
#include "analysis/dataflow.h"
#include "util/slp.h"
#include "format/opcode_categories.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hbc {

static std::string regName(const DecompileContext& ctx, uint32_t idx) {
    if (idx < ctx.regNames.size()) return ctx.regNames[idx];
    return "r" + std::to_string(idx);
}

static std::string strAt(const DecompileContext& ctx, uint32_t idx) {
    if (idx < ctx.strings.size()) return ctx.strings[idx];
    return "<str" + std::to_string(idx) + ">";
}

// IdentifierName: valid after a dot (`x.in` is legal), not necessarily as a
// variable name.
static bool isIdentifierName(const std::string& s) {
    if (s.empty()) return false;
    if (!(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_' || s[0] == '$')) return false;
    for (size_t i = 1; i < s.size(); i++) {
        char c = s[i];
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$')) return false;
    }
    return true;
}

// A name usable as a variable / function name: an IdentifierName that is not a
// reserved word (debug info can name a slot `in` or `catch`, from compiler
// temporaries).
static bool isValidIdentifier(const std::string& s) {
    static const std::unordered_set<std::string> RESERVED = {
        "break", "case", "catch", "class", "const", "continue", "debugger", "default",
        "delete", "do", "else", "enum", "export", "extends", "false", "finally", "for",
        "function", "if", "import", "in", "instanceof", "new", "null", "return", "super",
        "switch", "this", "throw", "true", "try", "typeof", "var", "void", "while", "with",
        "yield", "let", "static", "implements", "interface", "package", "private",
        "protected", "public", "await",
    };
    return isIdentifierName(s) && !RESERVED.count(s);
}

// Name of a referenced function (CreateClosure* / CallDirect*). Anonymous
// functions and names that aren't valid JS identifiers (Metro/Babel labels
// like "?anon_0_foo" or "get Networking", seen on ridemovi.hbc) become func_N.
static std::string functionRefName(const std::vector<FunctionInfo>& functions, uint32_t idx);

static std::string funcRefName(const DecompileContext& ctx, uint32_t idx) {
    return functionRefName(ctx.functions, idx);
}

static std::string functionRefName(const std::vector<FunctionInfo>& functions, uint32_t idx) {
    if (idx >= functions.size()) return "func_" + std::to_string(idx);
    const std::string& name = functions[idx].name;
    if (name.rfind("anonymous_func_", 0) == 0 || !isValidIdentifier(name))
        return "func_" + std::to_string(idx);
    return name;
}

static std::string jsStringLiteral(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:   out += c;
        }
    }
    out += "\"";
    return out;
}

// obj.prop or obj["non-identifier prop"]
static std::string propAccess(const std::string& objExpr, const std::string& propName) {
    if (isIdentifierName(propName)) return objExpr + "." + propName;
    return objExpr + "[" + jsStringLiteral(propName) + "]";
}

static std::string formatDouble(double d) {
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
    if (d == static_cast<double>(static_cast<int64_t>(d)) && std::abs(d) < 1e15) {
        return std::to_string(static_cast<int64_t>(d));
    }
    std::ostringstream oss;
    oss.precision(17);
    oss << d;
    return oss.str();
}

// SerializedLiteral (SLP) rendering of the array/object literal buffers. The
// buffer decoding itself is in util/slp.h.
namespace {

// nullopt on a truncated or malformed buffer: the caller falls back to an
// untyped placeholder instead of failing.
std::optional<std::vector<std::string>> decodeSLPElements(
    const std::string& buf, uint32_t start, uint32_t count, const DecompileContext& ctx)
{
    auto elems = decodeSLP(buf, start, count);
    if (!elems) return std::nullopt;

    std::vector<std::string> out;
    out.reserve(elems->size());
    for (const SLPElement& e : *elems) {
        switch (e.tag) {
            case SLPTag::Null:    out.push_back("null");  break;
            case SLPTag::True:    out.push_back("true");  break;
            case SLPTag::False:   out.push_back("false"); break;
            case SLPTag::Number:  out.push_back(formatDouble(e.number)); break;
            case SLPTag::Integer: out.push_back(std::to_string(e.integer)); break;
            case SLPTag::LongString: case SLPTag::ShortString: case SLPTag::ByteString:
                out.push_back(jsStringLiteral(strAt(ctx, e.stringIndex)));
                break;
        }
    }
    return out;
}

// "" (never a valid literal, which is at least "[]"/"{}") means decode failure.
std::string renderArrayLiteral(uint32_t bufOffset, uint32_t count, const DecompileContext& ctx) {
    auto elems = decodeSLPElements(ctx.arrayBuffer, bufOffset, count, ctx);
    if (!elems) return "";
    std::string s = "[";
    for (size_t i = 0; i < elems->size(); i++) {
        if (i) s += ", ";
        s += (*elems)[i];
    }
    return s + "]";
}

std::string renderObjectLiteral(uint32_t keyBufOffset, uint32_t valBufOffset, uint32_t count,
                                const DecompileContext& ctx)
{
    auto keys = decodeSLPElements(ctx.objKeyBuffer, keyBufOffset, count, ctx);
    auto vals = decodeSLPElements(ctx.objValueBuffer, valBufOffset, count, ctx);
    if (!keys || !vals || keys->size() != vals->size()) return "";
    std::string s = "{";
    for (size_t i = 0; i < keys->size(); i++) {
        if (i) s += ", ";
        // Decoded keys are a quoted string or a bare integer: both valid as `key: value`.
        s += (*keys)[i] + ": " + (*vals)[i];
    }
    return s + "}";
}

} // namespace

static std::string emitExpressionImpl(const Instruction& instr, const DecompileContext& ctx);

std::string emitExpression(const Instruction& instr, const DecompileContext& ctx) {
    std::string out = emitExpressionImpl(instr, ctx);
    if (out.empty() || !ctx.annots) return out;
    auto it = ctx.annots->find(instr.offset);
    if (it != ctx.annots->end() && !it->second.comment.empty())
        out += "  // " + it->second.comment;
    return out;
}

static std::string emitExpressionImpl(const Instruction& instr, const DecompileContext& ctx) {
    const auto& op = instr.operands;
    const std::string& mn = instr.mnemonic;

    const InstrAnnot* annot = nullptr;
    if (ctx.annots) {
        auto it = ctx.annots->find(instr.offset);
        if (it != ctx.annots->end()) annot = &it->second;
    }
    // A source register holding a named value is printed as that name.
    auto reg = [&](size_t i) {
        if (annot && i < annot->operandNames.size() && !annot->operandNames[i].empty())
            return annot->operandNames[i];
        return regName(ctx, op[i].u32);
    };

    // ---- Suppressed: VM bookkeeping with no JS equivalent ----
    // LoadParam/LoadThisNS destinations are already named this/param_N, so an
    // assignment would be redundant ("param_0 = param_0;").
    static const std::unordered_set<std::string> SUPPRESSED = {
        "LoadParam", "LoadParamLong", "LoadThisNS",
        "CreateEnvironment", "GetEnvironment",
        "ProfilePoint", "AsyncBreakCheck", "Debugger", "ReifyArguments",
        "Catch",  // the register is extracted directly by structureCFG
        // Generator scaffolding: the control-flow meaning (yield, resume, the
        // implicit end) is reconstructed by structureCFG, see the generator arms.
        "StartGenerator", "CompleteGenerator", "ResumeGenerator",
        "SaveGenerator", "SaveGeneratorLong",
    };
    if (SUPPRESSED.count(mn)) return "";

    // ---- Binary arithmetic: dest = left <op> right ----
    static const std::unordered_map<std::string, std::string> BIN_ARITH = {
        {"Add", "+"}, {"AddN", "+"}, {"Sub", "-"}, {"SubN", "-"},
        {"Mul", "*"}, {"MulN", "*"}, {"Div", "/"}, {"DivN", "/"}, {"Mod", "%"},
        {"BitAnd", "&"}, {"BitOr", "|"}, {"BitXor", "^"},
        {"LShift", "<<"}, {"RShift", ">>"}, {"URshift", ">>>"},
    };
    {
        auto it = BIN_ARITH.find(mn);
        if (it != BIN_ARITH.end() && op.size() >= 3)
            return reg(0) + " = " + reg(1) + " " + it->second + " " + reg(2) + ";";
    }

    // ---- Comparisons: dest = left <op> right ----
    static const std::unordered_map<std::string, std::string> COMPARE = {
        {"Eq", "=="}, {"StrictEq", "==="}, {"Neq", "!="}, {"StrictNeq", "!=="},
        {"Less", "<"}, {"LessEq", "<="}, {"Greater", ">"}, {"GreaterEq", ">="},
    };
    {
        auto it = COMPARE.find(mn);
        if (it != COMPARE.end() && op.size() >= 3)
            return reg(0) + " = " + reg(1) + " " + it->second + " " + reg(2) + ";";
    }
    if (mn == "InstanceOf" && op.size() >= 3)
        return reg(0) + " = " + reg(1) + " instanceof " + reg(2) + ";";
    if (mn == "IsIn" && op.size() >= 3)
        return reg(0) + " = " + reg(1) + " in " + reg(2) + ";";

    // ---- Unary: dest = <op> src ----
    if (mn == "Negate" && op.size() >= 2) return reg(0) + " = -" + reg(1) + ";";
    if (mn == "Not" && op.size() >= 2)    return reg(0) + " = !" + reg(1) + ";";
    if (mn == "BitNot" && op.size() >= 2) return reg(0) + " = ~" + reg(1) + ";";
    if (mn == "TypeOf" && op.size() >= 2) return reg(0) + " = typeof " + reg(1) + ";";
    if (mn == "Inc" && op.size() >= 2)    return reg(0) + " = " + reg(1) + " + 1;";
    if (mn == "Dec" && op.size() >= 2)    return reg(0) + " = " + reg(1) + " - 1;";
    if ((mn == "ToNumber" || mn == "ToNumeric") && op.size() >= 2)
        return reg(0) + " = +" + reg(1) + ";";
    if (mn == "ToInt32" && op.size() >= 2) return reg(0) + " = " + reg(1) + " | 0;";
    if (mn == "CoerceThisNS" && op.size() >= 2) return reg(0) + " = " + reg(1) + ";";
    if (mn == "AddEmptyString" && op.size() >= 2) return reg(0) + " = \"\" + " + reg(1) + ";";
    if (mn == "ThrowIfEmpty" && op.size() >= 2) return reg(0) + " = " + reg(1) + ";";

    // ---- Mov ----
    if ((mn == "Mov" || mn == "MovLong") && op.size() >= 2)
        return reg(0) + " = " + reg(1) + ";";

    // ---- Constants ----
    if (mn == "LoadConstUInt8" && op.size() >= 2) return reg(0) + " = " + std::to_string(op[1].u32) + ";";
    if (mn == "LoadConstInt" && op.size() >= 2)    return reg(0) + " = " + std::to_string(op[1].i32) + ";";
    if (mn == "LoadConstDouble" && op.size() >= 2) return reg(0) + " = " + formatDouble(op[1].f64) + ";";
    if (mn == "LoadConstString" || mn == "LoadConstStringLongIndex") {
        if (op.size() >= 2) return reg(0) + " = " + jsStringLiteral(strAt(ctx, op[1].u32)) + ";";
    }
    if (mn == "LoadConstBigInt" || mn == "LoadConstBigIntLongIndex") {
        const uint32_t id = op.size() >= 2 ? op[1].u32 : 0;
        if (id < ctx.bigints.size() && ctx.bigints[id].ok)
            return reg(0) + " = " + ctx.bigints[id].decimal + "n;";
        // An id outside the table or an unreadable entry: keep a visible placeholder.
        return reg(0) + " = 0n; /* BigInt table #" + std::to_string(id) + ", not resolved */";
    }
    if (mn == "LoadConstEmpty")     return reg(0) + " = undefined; /* <empty> */";
    if (mn == "LoadConstUndefined") return reg(0) + " = undefined;";
    if (mn == "LoadConstNull")      return reg(0) + " = null;";
    if (mn == "LoadConstTrue")      return reg(0) + " = true;";
    if (mn == "LoadConstFalse")     return reg(0) + " = false;";
    if (mn == "LoadConstZero")      return reg(0) + " = 0;";

    // ---- Objects / arrays ----
    if (mn == "NewObject") return reg(0) + " = {};";
    if (mn == "NewObjectWithParent" && op.size() >= 2) return reg(0) + " = Object.create(" + reg(1) + ");";
    if (mn == "NewObjectWithBuffer" || mn == "NewObjectWithBufferLong") {
        if (op.size() >= 5) {
            std::string lit = renderObjectLiteral(op[3].u32, op[4].u32, op[2].u32, ctx);
            if (!lit.empty()) return reg(0) + " = " + lit + ";";
        }
        return reg(0) + " = {}; /* buffer literal, content not resolved */";
    }
    if (mn == "NewArray") return reg(0) + " = [];";
    if (mn == "NewArrayWithBuffer" || mn == "NewArrayWithBufferLong") {
        if (op.size() >= 4) {
            std::string lit = renderArrayLiteral(op[3].u32, op[2].u32, ctx);
            if (!lit.empty()) return reg(0) + " = " + lit + ";";
        }
        return reg(0) + " = []; /* buffer literal, content not resolved */";
    }
    if (mn == "PutOwnByIndex" || mn == "PutOwnByIndexL") {
        if (op.size() >= 3) return reg(0) + "[" + std::to_string(op[2].u32) + "] = " + reg(1) + ";";
    }

    // ---- Property access by string (GetById*/PutById*) ----
    static const std::unordered_set<std::string> GET_BY_ID = {
        "GetByIdShort", "GetById", "GetByIdLong", "TryGetById", "TryGetByIdLong",
    };
    if (GET_BY_ID.count(mn) && op.size() >= 4)
        return reg(0) + " = " + propAccess(reg(1), strAt(ctx, op[3].u32)) + ";";

    static const std::unordered_set<std::string> PUT_BY_ID = {
        "PutById", "PutByIdLong", "TryPutById", "TryPutByIdLong",
    };
    if (PUT_BY_ID.count(mn) && op.size() >= 4)
        return propAccess(reg(0), strAt(ctx, op[3].u32)) + " = " + reg(1) + ";";

    static const std::unordered_set<std::string> PUT_NEW_OWN_BY_ID = {
        "PutNewOwnByIdShort", "PutNewOwnById", "PutNewOwnByIdLong",
        "PutNewOwnNEById", "PutNewOwnNEByIdLong",
    };
    if (PUT_NEW_OWN_BY_ID.count(mn) && op.size() >= 3)
        return propAccess(reg(0), strAt(ctx, op[2].u32)) + " = " + reg(1) + ";";

    if ((mn == "DelById" || mn == "DelByIdLong") && op.size() >= 3)
        return reg(0) + " = delete " + propAccess(reg(1), strAt(ctx, op[2].u32)) + ";";

    // ---- Property access by value (GetByVal/PutByVal) ----
    if (mn == "GetByVal" && op.size() >= 3)
        return reg(0) + " = " + reg(1) + "[" + reg(2) + "];";
    if ((mn == "PutByVal" || mn == "PutOwnByVal") && op.size() >= 3)
        return reg(0) + "[" + reg(1) + "] = " + reg(2) + ";";
    if (mn == "DelByVal" && op.size() >= 3)
        return reg(0) + " = delete " + reg(1) + "[" + reg(2) + "];";

    // ---- Calls ----
    if ((mn == "Call1" || mn == "Call2" || mn == "Call3" || mn == "Call4") && op.size() >= 3) {
        // Operand 2 is `this`. Known undefined: a plain call; the callee's own
        // base object: a method call (the callee name already reads base.m).
        const bool skipThis = annot && (annot->dropThis || annot->methodCall);
        std::string args;
        for (size_t i = skipThis ? 3 : 2; i < op.size(); i++) {
            if (i > (skipThis ? 3u : 2u)) args += ", ";
            args += reg(i);
        }
        return reg(0) + " = " + reg(1) + "(" + args + ");";
    }
    if ((mn == "Call" || mn == "CallLong") && op.size() >= 3)
        return reg(0) + " = " + reg(1) + "(/* " + std::to_string(op[2].u32) + " arg(s), not resolved */);";
    if ((mn == "Construct" || mn == "ConstructLong") && op.size() >= 3)
        return reg(0) + " = new " + reg(1) + "(/* " + std::to_string(op[2].u32) + " arg(s), not resolved */);";
    if ((mn == "CallDirect" || mn == "CallDirectLongIndex") && op.size() >= 3)
        return reg(0) + " = " + funcRefName(ctx, op[2].u32) + "(/* " + std::to_string(op[1].u32) + " arg(s), not resolved */);";
    // The callee must stay a valid identifier once comments are stripped:
    // "= /* comment */(...)" becomes "= (...)", a SyntaxError (seen on ridemovi.hbc).
    if ((mn == "CallBuiltin" || mn == "CallBuiltinLong") && op.size() >= 3)
        return reg(0) + " = builtin_" + std::to_string(op[1].u32) +
               "(/* " + std::to_string(op[2].u32) + " arg(s), not resolved */);";
    if (mn == "GetBuiltinClosure" && op.size() >= 2)
        return reg(0) + " = builtin_" + std::to_string(op[1].u32) + ";";

    // ---- Closures ----
    static const std::unordered_set<std::string> CREATE_CLOSURE = {
        "CreateClosure", "CreateClosureLongIndex",
        "CreateGeneratorClosure", "CreateGeneratorClosureLongIndex",
        "CreateAsyncClosure", "CreateAsyncClosureLongIndex",
        "CreateGenerator", "CreateGeneratorLongIndex",
    };
    if (CREATE_CLOSURE.count(mn) && op.size() >= 3)
        return reg(0) + " = " + funcRefName(ctx, op[2].u32) + ";";

    if (mn == "CreateThis" && op.size() >= 2)
        return reg(0) + " = Object.create(" + reg(1) + ");";
    if (mn == "SelectObject" && op.size() >= 3)
        return reg(0) + " = (" + reg(2) + " instanceof Object) ? " + reg(2) + " : " + reg(1) + ";";
    if (mn == "GetGlobalObject") return reg(0) + " = globalThis;";
    if (mn == "GetNewTarget")    return reg(0) + " = new.target;";

    // ---- Environment (closure-captured variables) ----
    // Slots of the function's own environment (ctx.ownEnvReg) are named via
    // scope_variables(); any other environment (an outer function's, from
    // GetEnvironment) falls back to envSlot_N, see decompiler.h.
    auto envSlotName = [&](uint32_t envReg, uint32_t slot) {
        if (annot && !annot->slotName.empty()) return annot->slotName;
        if (static_cast<int64_t>(envReg) == ctx.ownEnvReg &&
            slot < ctx.envSlotNames.size() && isValidIdentifier(ctx.envSlotNames[slot]))
            return ctx.envSlotNames[slot];
        return "envSlot_" + std::to_string(slot);
    };
    if (isEnvStore(mn) && op.size() >= 3)
        return envSlotName(op[0].u32, op[1].u32) + " = " + reg(2) + ";";
    if (isEnvLoad(mn) && op.size() >= 3) {
        if (annot && !annot->loadValue.empty())
            return reg(0) + " = " + annot->loadValue + ";  // " + envSlotName(op[1].u32, op[2].u32);
        return reg(0) + " = " + envSlotName(op[1].u32, op[2].u32) + ";";
    }

    // ---- Miscellaneous ----
    if (mn == "DeclareGlobalVar" && op.size() >= 1)
        return "var " + strAt(ctx, op[0].u32) + ";";
    if (mn == "GetArgumentsLength" && op.size() >= 2)
        return reg(0) + " = arguments.length;";
    if (mn == "GetArgumentsPropByVal" && op.size() >= 3)
        return reg(0) + " = arguments[" + reg(1) + "];";
    if (mn == "DirectEval" && op.size() >= 2)
        return reg(0) + " = eval(" + reg(1) + ");";
    if (mn == "CreateRegExp" && op.size() >= 3)
        return reg(0) + " = /" + strAt(ctx, op[1].u32) + "/" + strAt(ctx, op[2].u32) + ";";

    // ---- "Leaf" control flow (Ret/Throw - Jmp* is handled by structureCFG) ----
    if (mn == "Ret" && op.size() >= 1)   return "return " + reg(0) + ";";
    if (mn == "Throw" && op.size() >= 1) return "throw " + reg(0) + ";";
    if (mn == "Unreachable")             return "throw new Error(\"unreachable\");";

    // ---- Fallback: unmapped mnemonic - raw comment, never a crash ----
    std::string raw = "/* " + mn;
    for (const auto& o : op) {
        raw += " ";
        switch (o.type) {
            case Operand::Type::StringID: raw += jsStringLiteral(strAt(ctx, o.u32)); break;
            case Operand::Type::Double:   raw += formatDouble(o.f64); break;
            case Operand::Type::Imm32:    raw += std::to_string(o.i32); break;
            case Operand::Type::Reg8:
            case Operand::Type::Reg32:    raw += regName(ctx, o.u32); break;
            default:                      raw += std::to_string(o.u32);
        }
    }
    raw += " */";
    return raw;
}

// =============================================================================
// structureCFG()
// =============================================================================

namespace {

constexpr uint32_t NO_BLOCK = std::numeric_limits<uint32_t>::max();

// Nearest preceding source location of an address (same strategy as
// cli/display.py's build_src_lookup/lookup_src_line).
struct SrcLookup {
    std::vector<uint32_t> addrs;
    std::vector<SourceLocation> locs;  // parallel to addrs, sorted by address

    explicit SrcLookup(const std::vector<SourceLocation>& sl) {
        addrs.reserve(sl.size());
        locs.reserve(sl.size());
        for (const auto& s : sl) {
            addrs.push_back(s.address);
            locs.push_back(s);
        }
    }

    const SourceLocation* lookup(uint32_t addr) const {
        if (addrs.empty()) return nullptr;
        auto it = std::upper_bound(addrs.begin(), addrs.end(), addr);
        if (it == addrs.begin()) return nullptr;
        return &locs[static_cast<size_t>((it - addrs.begin()) - 1)];
    }
};

// Jumps (Jmp*, J<compare>*) and SwitchImm have no line of their own: the
// if/while/try structure already expresses them. Every HBC jump mnemonic
// starts with 'J'.
bool isBranchMnemonic(const std::string& mn) {
    return !mn.empty() && mn[0] == 'J';
}

std::string indentStr(int level) {
    return std::string(static_cast<size_t>(level) * 2, ' ');
}

// JS boolean expression for the last instruction of a conditional block.
// Invariant: true exactly when the CondTaken edge is followed, so callers can
// always write `if (cond) { <CondTaken> } else { <CondFallThru> }` whatever
// the jump mnemonic.
std::string conditionText(const Instruction& instr, const DecompileContext& ctx) {
    const auto& op = instr.operands;
    const std::string& mn = instr.mnemonic;
    auto reg = [&](size_t i) { return regName(ctx, op[i].u32); };

    if (op.size() < 2) return "/* " + mn + " */true";

    if (mn.rfind("JmpTrue", 0) == 0)      return reg(1);
    if (mn.rfind("JmpFalse", 0) == 0)     return "!(" + reg(1) + ")";
    if (mn.rfind("JmpUndefined", 0) == 0) return reg(1) + " === undefined";

    if (op.size() < 3) return "/* " + mn + " */true";

    // The "Long" variants (Addr32 target) have the same semantics.
    std::string base = mn;
    if (base.size() > 4 && base.compare(base.size() - 4, 4, "Long") == 0)
        base = base.substr(0, base.size() - 4);

    // {symbol, negated}: "Not<cmp>" mnemonics negate the base comparison.
    static const std::unordered_map<std::string, std::pair<std::string, bool>> J_CMP = {
        {"JLess", {"<", false}},          {"JLessN", {"<", false}},
        {"JNotLess", {"<", true}},        {"JNotLessN", {"<", true}},
        {"JLessEqual", {"<=", false}},    {"JLessEqualN", {"<=", false}},
        {"JNotLessEqual", {"<=", true}},  {"JNotLessEqualN", {"<=", true}},
        {"JGreater", {">", false}},       {"JGreaterN", {">", false}},
        {"JNotGreater", {">", true}},     {"JNotGreaterN", {">", true}},
        {"JGreaterEqual", {">=", false}}, {"JGreaterEqualN", {">=", false}},
        {"JNotGreaterEqual", {">=", true}}, {"JNotGreaterEqualN", {">=", true}},
        {"JEqual", {"==", false}},        {"JNotEqual", {"==", true}},
        {"JStrictEqual", {"===", false}}, {"JStrictNotEqual", {"===", true}},
    };
    auto it = J_CMP.find(base);
    if (it != J_CMP.end()) {
        std::string cmp = reg(1) + " " + it->second.first + " " + reg(2);
        return it->second.second ? ("!(" + cmp + ")") : cmp;
    }
    return "/* " + mn + " */true";
}

// Logical negation of a condition string, unwrapping a single `!(...)` layer so
// repeated negation doesn't pile up parentheses.
std::string negateCond(const std::string& c) {
    if (c.size() > 3 && c.compare(0, 2, "!(") == 0 && c.back() == ')')
        return c.substr(2, c.size() - 3);
    return "!(" + c + ")";
}

// Drops a redundant `continue;` left as the very last statement of a loop body
// (the back-edge at the tail of the body is implicit). Mid-body `continue;`
// statements, which do skip code, are kept.
void stripTrailingContinue(std::string& body) {
    size_t end = body.find_last_not_of(" \t\n");
    if (end == std::string::npos) return;
    size_t nl = body.rfind('\n', end);
    size_t lineStart = (nl == std::string::npos) ? 0 : nl + 1;
    size_t firstCh = body.find_first_not_of(" \t", lineStart);
    if (firstCh != std::string::npos &&
        body.compare(firstCh, end - firstCh + 1, "continue;") == 0)
        body.erase(lineStart);
}

uint32_t findBlockAtOffset(const CFGData& cfg, uint32_t offset) {
    for (const auto& bb : cfg.blocks)
        if (bb.startOffset == offset) return bb.id;
    return NO_BLOCK;
}

// Block a conditional/unconditional jump transfers to (operand 0 is the Addr8/
// Addr32 target, relative to the jump's own offset - same convention as
// cfg.cpp). NO_BLOCK if the block doesn't end in a jump or the target isn't a
// block start. Used to recover a back-edge's original orientation, which the
// CFG discards (it rewrites the CondTaken edge to BackEdge, see cfg.cpp).
uint32_t jumpTargetBlock(const CFGData& cfg, const BasicBlock& bb) {
    if (bb.instructions.empty()) return NO_BLOCK;
    const Instruction& last = bb.instructions.back();
    if (!isBranchMnemonic(last.mnemonic) || last.operands.empty()) return NO_BLOCK;
    const uint32_t target =
        static_cast<uint32_t>(static_cast<int32_t>(last.offset) + last.operands[0].i32);
    return findBlockAtOffset(cfg, target);
}

// Blocks of the natural loop of the back-edge(s) into `headerId`: the header
// plus every block that can reach a latch (a predecessor of the header via a
// BackEdge) without passing through the header. Standard predecessor-closure
// algorithm, linear in the loop size. Empty if the header has no back-edge.
std::vector<bool> naturalLoop(const CFGData& cfg, uint32_t headerId) {
    std::vector<bool> inLoop(cfg.blocks.size(), false);
    if (headerId >= cfg.blocks.size()) return inLoop;

    std::vector<uint32_t> work;
    for (uint32_t p : cfg.blocks[headerId].predecessors) {
        if (p >= cfg.blocks.size()) continue;
        for (const auto& e : cfg.blocks[p].successors)
            if (e.kind == EdgeKind::BackEdge && e.targetId == headerId) {
                if (!inLoop[p]) { inLoop[p] = true; work.push_back(p); }
                break;
            }
    }
    if (work.empty()) return {};  // not actually a loop header

    inLoop[headerId] = true;  // header is in the loop; stops the back-walk
    while (!work.empty()) {
        uint32_t b = work.back();
        work.pop_back();
        for (uint32_t p : cfg.blocks[b].predecessors)
            if (p < cfg.blocks.size() && !inLoop[p]) {
                inLoop[p] = true;
                work.push_back(p);
            }
    }
    return inLoop;
}

// Merges the handlers sharing a target into one [min(start), max(end)) region.
// Hermes often emits several entries for one `catch` (e.g. one for the
// condition check, which excludes the comparison itself, and one for the
// branch that throws): same target, disjoint ranges that together cover the
// try body. Merged, the try start can be found by CONTAINMENT on the first
// reachable block, even if that block also holds preceding "safe" instructions
// (e.g. LoadParam); wrapping them in try{} is harmless.
std::vector<ExceptionHandlerInfo> mergeHandlersByTarget(
    const std::vector<ExceptionHandlerInfo>& handlers)
{
    std::vector<ExceptionHandlerInfo> merged;
    for (const auto& eh : handlers) {
        auto it = std::find_if(merged.begin(), merged.end(),
            [&](const ExceptionHandlerInfo& m) { return m.target == eh.target; });
        if (it == merged.end()) {
            merged.push_back(eh);
        } else {
            it->start = std::min(it->start, eh.start);
            it->end   = std::max(it->end, eh.end);
        }
    }
    return merged;
}

// Approximates the immediate post-dominator of two branches with the first
// block reachable from both (BFS over forward edges only: BackEdge and
// ExceptionHandler are not part of the flow being structured).
uint32_t findJoin(const CFGData& cfg, uint32_t a, uint32_t b) {
    auto reachable = [&](uint32_t start) {
        std::vector<bool> seen(cfg.blocks.size(), false);
        std::vector<uint32_t> order;
        std::vector<uint32_t> queue{start};
        seen[start] = true;
        for (size_t qi = 0; qi < queue.size(); qi++) {
            uint32_t id = queue[qi];
            order.push_back(id);
            for (const auto& e : cfg.blocks[id].successors) {
                if (e.kind == EdgeKind::BackEdge || e.kind == EdgeKind::ExceptionHandler) continue;
                if (!seen[e.targetId]) { seen[e.targetId] = true; queue.push_back(e.targetId); }
            }
        }
        return std::make_pair(seen, order);
    };
    auto [seenA, orderA] = reachable(a);
    auto [seenB, orderB] = reachable(b);
    for (uint32_t id : orderA)
        if (seenB[id]) return id;
    return NO_BLOCK;
}

struct CondEdges {
    const CFGEdge* taken    = nullptr;
    const CFGEdge* fallthru = nullptr;
};

CondEdges condEdges(const BasicBlock& bb) {
    CondEdges ce;
    for (const auto& e : bb.successors) {
        if (e.kind == EdgeKind::CondTaken) ce.taken = &e;
        if (e.kind == EdgeKind::CondFallThru) ce.fallthru = &e;
    }
    return ce;
}

bool blockHas(const BasicBlock& bb, const char* mnemonic) {
    for (const auto& i : bb.instructions)
        if (i.mnemonic == mnemonic) return true;
    return false;
}

// Rebuilds the structure of the CFG region by region. Every block is visited
// at most once; whatever is left unvisited is dumped by structureCFG().
class Structurer {
public:
    Structurer(const CFGData& cfg, std::vector<ExceptionHandlerInfo> handlers,
               const DecompileContext& ctx, const SrcLookup& src,
               bool isGenerator = false)
        : cfg_(cfg), handlers_(std::move(handlers)), ctx_(ctx), src_(src),
          visited_(cfg.blocks.size(), false), isGenerator_(isGenerator) {}

    bool visited(uint32_t id) const { return visited_[id]; }

    // Emits the blocks from startId up to (excluding) stopId.
    // skipTryCheckOnFirst: don't let the first block open a try again. Set by
    // the recursion over a try's own body, which restarts from the block that
    // opened it and would otherwise recognize it forever.
    // skipLoopCheckOnFirst: don't let the first block re-enter emitLoop. Set by
    // the recursion over a loop's own body, which restarts from the loop header.
    // Either flag also bypasses the visited guard on the first block (the caller
    // has already marked it visited).
    std::string emitRange(uint32_t startId, uint32_t stopId, int indent,
                          bool skipTryCheckOnFirst = false,
                          bool skipLoopCheckOnFirst = false)
    {
        // Safety net against a pathological / irreducible CFG driving the
        // mutual recursion (emitRange / emitLoop / emitTry / if-else) past the
        // stack: degrade to a comment instead of crashing. Well above any real
        // nesting depth seen in shipped bundles.
        struct Pop { int& d; ~Pop() { --d; } } _pop{depth_};
        if (++depth_ > 1500)
            return indentStr(indent) + "// decompiler: nesting limit reached, region left unstructured\n";

        std::string out;
        std::string ind = indentStr(indent);
        uint32_t cur = startId;
        bool firstIteration = true;

        for (;;) {
            if (cur == NO_BLOCK || cur == stopId || cur >= cfg_.blocks.size()) break;

            const bool isFirst = firstIteration;
            // The first block of a try/loop-body recursion is already marked
            // visited by the caller: bypass the guard for that iteration only.
            if (!(isFirst && (skipTryCheckOnFirst || skipLoopCheckOnFirst)) && visited_[cur])
                break;
            firstIteration = false;

            const BasicBlock& bb = cfg_.blocks[cur];

            if (!(isFirst && skipTryCheckOnFirst)) {
                const int ehIdx = findOpeningHandler(bb);
                if (ehIdx >= 0) {
                    out += emitTry(cur, static_cast<size_t>(ehIdx), indent, cur);
                    continue;
                }
            }

            visited_[cur] = true;

            // do-while: the block has a back-edge to itself.
            const CFGEdge* selfBack = nullptr;
            const CFGEdge* exitEdge = nullptr;
            for (const auto& e : bb.successors) {
                if (e.kind == EdgeKind::BackEdge && e.targetId == cur) selfBack = &e;
                else if (e.kind == EdgeKind::CondFallThru || e.kind == EdgeKind::FallThrough) exitEdge = &e;
            }
            if (selfBack && !bb.instructions.empty()) {
                out += ind + "do {\n";
                out += emitBlock(bb, indent + 1, /*skipLastIfBranch=*/true);
                out += ind + "} while (" + conditionText(bb.instructions.back(), ctx_) + ");\n";
                cur = exitEdge ? exitEdge->targetId : NO_BLOCK;
                continue;
            }

            const CondEdges ce = condEdges(bb);

            // Generator dispatch (resume / completion guard): a block with a
            // ResumeGenerator whose CondTaken side goes to a completion guard
            // (a CompleteGenerator block reached only on .return()/.throw()).
            // Drop the guard: emit the real statements, suppress the guard
            // subtree, and fall straight into the body (CondFallThru).
            if (isGenerator_ && ce.taken && ce.fallthru && blockHas(bb, "ResumeGenerator") &&
                ce.taken->targetId < cfg_.blocks.size() &&
                blockHas(cfg_.blocks[ce.taken->targetId], "CompleteGenerator")) {
                out += emitBlock(bb, indent, /*skipLastIfBranch=*/true);
                suppressCompletion(ce.taken->targetId);
                cur = ce.fallthru->targetId;
                continue;
            }

            // Generator yield: a block ending `... SaveGenerator L; Ret V` whose
            // only real successor is the synthetic GeneratorResume edge to L.
            // The Ret is the suspend, not a return: emit `yield V` and resume at L.
            {
                const size_t nins = bb.instructions.size();
                uint32_t resumeTarget = NO_BLOCK;
                for (const auto& e : bb.successors)
                    if (e.kind == EdgeKind::GeneratorResume) { resumeTarget = e.targetId; break; }
                if (isGenerator_ && resumeTarget != NO_BLOCK && nins >= 2 &&
                    bb.instructions[nins - 1].mnemonic == "Ret" &&
                    (bb.instructions[nins - 2].mnemonic == "SaveGenerator" ||
                     bb.instructions[nins - 2].mnemonic == "SaveGeneratorLong") &&
                    !bb.instructions[nins - 1].operands.empty()) {
                    out += emitBlock(bb, indent, /*skipLastIfBranch=*/false, /*skipLastRet=*/true);
                    out += ind + "yield " + regName(ctx_, bb.instructions[nins - 1].operands[0].u32) + ";\n";
                    cur = resumeTarget;
                    continue;
                }
            }

            // Loop header: reconstruct a natural loop (while / do-while / for,
            // test on top or at the latch, with break/continue). Falls back to
            // the old approximation when the shape isn't recognized. Skipped on
            // the first block of a loop-body recursion, which restarts from the
            // header and would otherwise re-enter emitLoop forever.
            if (bb.isLoopHeader && !(isFirst && skipLoopCheckOnFirst)) {
                std::string loopOut;
                uint32_t loopNext = NO_BLOCK;
                if (emitLoop(cur, indent, loopOut, loopNext)) {
                    out += loopOut;
                    cur = loopNext;
                    continue;
                }
                // Top-test shape only (unconditional/irregular back-edge handled
                // by the final dump).
                if (ce.taken && ce.fallthru && !bb.instructions.empty()) {
                    out += emitBlock(bb, indent, /*skipLastIfBranch=*/true);
                    out += ind + "while (" + conditionText(bb.instructions.back(), ctx_) + ") {\n";
                    out += emitRange(ce.taken->targetId, cur, indent + 1);
                    out += ind + "}\n";
                    cur = ce.fallthru->targetId;
                    continue;
                }
                out += emitBlock(bb, indent, false);
                out += ind + "while (true) { /* body not fully structured, see below */ }\n";
                cur = NO_BLOCK;
                continue;
            }

            // break / continue: a block inside a loop whose terminator jumps to
            // the innermost loop's continue target (the test: the header of a
            // top-test while, the latch of a do-while) or its exit (break). The
            // CFG rewrote the back-edge's CondTaken label to BackEdge, so the
            // jump's orientation is recovered from the instruction (jumpTargetBlock).
            if (!loopStack_.empty() && !bb.instructions.empty() &&
                isBranchMnemonic(bb.instructions.back().mnemonic)) {
                const LoopCtx& L = loopStack_.back();
                const Instruction& last = bb.instructions.back();
                const uint32_t jt = jumpTargetBlock(cfg_, bb);
                if (jt != NO_BLOCK && (jt == L.continueTarget || jt == L.exit)) {
                    const char* kw = (jt == L.continueTarget) ? "continue" : "break";
                    out += emitBlock(bb, indent, /*skipLastIfBranch=*/true);
                    if (last.operands.size() >= 2) {  // conditional jump: if (cond) kw;
                        out += ind + "if (" + conditionText(last, ctx_) + ") " + kw + ";\n";
                        cur = findBlockAtOffset(cfg_, bb.endOffset);  // fall-through side
                    } else {                          // unconditional jump
                        out += ind + kw + ";\n";
                        cur = NO_BLOCK;
                    }
                    continue;
                }
            }

            // break: a block inside a switch whose terminator jumps to the
            // switch's join (the block after the switch) becomes `break;`.
            // Distinct from the loop arm above: a loop exit and a switch join
            // are different blocks, so at most one arm matches a given jump.
            if (!switchStack_.empty() && !bb.instructions.empty() &&
                isBranchMnemonic(bb.instructions.back().mnemonic)) {
                const uint32_t joinB = switchStack_.back();
                const Instruction& last = bb.instructions.back();
                const uint32_t jt = jumpTargetBlock(cfg_, bb);
                if (jt != NO_BLOCK && jt == joinB) {
                    out += emitBlock(bb, indent, /*skipLastIfBranch=*/true);
                    if (last.operands.size() >= 2) {  // conditional: if (cond) break;
                        out += ind + "if (" + conditionText(last, ctx_) + ") break;\n";
                        cur = findBlockAtOffset(cfg_, bb.endOffset);  // fall-through side
                    } else {                          // unconditional
                        out += ind + "break;\n";
                        cur = NO_BLOCK;
                    }
                    continue;
                }
            }

            // Terminal block (Ret/Throw). A block inside a try always has an
            // ExceptionHandler edge, which isn't a continuation of normal flow.
            const bool hasRealSuccessor = std::any_of(bb.successors.begin(), bb.successors.end(),
                [](const CFGEdge& e) { return e.kind != EdgeKind::ExceptionHandler; });
            if (!hasRealSuccessor) {
                // A generator's implicit end (`LoadConstUndefined u; CompleteGenerator;
                // Ret u`) is the end of the function body, not a real `return undefined`.
                if (isGenerator_ && isImplicitGenEnd(bb)) { cur = NO_BLOCK; continue; }
                out += emitBlock(bb, indent, false);
                cur = NO_BLOCK;
                continue;
            }

            // if / if-else
            if (ce.taken && ce.fallthru && !bb.instructions.empty()) {
                out += emitBlock(bb, indent, /*skipLastIfBranch=*/true);
                const uint32_t joinId = findJoin(cfg_, ce.taken->targetId, ce.fallthru->targetId);
                out += ind + "if (" + conditionText(bb.instructions.back(), ctx_) + ") {\n";
                out += emitRange(ce.taken->targetId, joinId, indent + 1);
                if (ce.fallthru->targetId != joinId) {
                    out += ind + "} else {\n";
                    out += emitRange(ce.fallthru->targetId, joinId, indent + 1);
                }
                out += ind + "}\n";
                cur = joinId;
                continue;
            }

            // Linear continuation: a single Jump/FallThrough/BackEdge successor.
            if (bb.successors.size() == 1 &&
                (bb.successors[0].kind == EdgeKind::Jump ||
                 bb.successors[0].kind == EdgeKind::FallThrough ||
                 bb.successors[0].kind == EdgeKind::BackEdge)) {
                out += emitBlock(bb, indent, true);
                cur = bb.successors[0].targetId;
                continue;
            }

            // switch: reconstruct a structured switch from a SwitchImm jump
            // table. Falls through to the raw dump below when the shape can't be
            // resolved (empty table, unresolvable target, etc.), so no regression.
            if (!bb.instructions.empty() &&
                bb.instructions.back().mnemonic == "SwitchImm" &&
                !bb.instructions.back().switchTargets.empty()) {
                std::string swOut;
                uint32_t swNext = NO_BLOCK;
                if (emitSwitch(cur, indent, swOut, swNext)) {
                    out += swOut;
                    cur = swNext;
                    continue;
                }
            }

            // Switch or irregular CFG: raw dump, no recursion. Blocks reached
            // via SwitchCase/SwitchDefault stay unvisited and are collected by
            // structureCFG(): no instruction is lost, just not nested in a switch{}.
            out += ind + "// unstructured region: B" + std::to_string(cur) + "\n";
            out += emitBlock(bb, indent, false);
            cur = NO_BLOCK;
        }
        return out;
    }

    // Emits the unvisited blocks one by one (see structureCFG).
    std::string emitUnvisited(int indent) {
        std::string out;
        for (uint32_t i = 0; i < cfg_.blocks.size(); i++) {
            if (visited_[i]) continue;
            out += indentStr(indent) + "// unstructured region: B" + std::to_string(i) + "\n";
            out += emitBlock(cfg_.blocks[i], indent, false);
        }
        return out;
    }

private:
    // Index of the handler whose try range starts inside `bb` (by containment,
    // Reconstructs a natural loop whose header is `headerId` (already marked
    // visited by the caller). Handles the test on top (while/for) and at the
    // latch (do-while, and for/while whose body is entered by fall-through).
    // Writes the structured text to `out`, sets `next` to the block where flow
    // resumes after the loop, and returns true. Returns false (out untouched)
    // for shapes it can't structure, so the caller falls back without regression.
    bool emitLoop(uint32_t headerId, int indent, std::string& out, uint32_t& next) {
        const std::vector<bool> inLoop = naturalLoop(cfg_, headerId);
        if (inLoop.empty()) return false;
        const BasicBlock& header = cfg_.blocks[headerId];
        const std::string ind = indentStr(indent);

        // ---- Top-test (while/for): the header tests and one edge leaves L. ----
        const CondEdges hce = condEdges(header);
        if (hce.taken && hce.fallthru && !header.instructions.empty()) {
            const bool takenIn = inLoop[hce.taken->targetId];
            const bool ftIn    = inLoop[hce.fallthru->targetId];
            if (takenIn != ftIn) {  // exactly one branch stays in the loop
                const uint32_t bodyId = takenIn ? hce.taken->targetId : hce.fallthru->targetId;
                const uint32_t exitId = takenIn ? hce.fallthru->targetId : hce.taken->targetId;
                if (bodyId != headerId) {
                    std::string cond = conditionText(header.instructions.back(), ctx_);
                    if (!takenIn) cond = negateCond(cond);  // loop while we ENTER the body
                    out += emitBlock(header, indent, /*skipLastIfBranch=*/true);
                    out += ind + "while (" + cond + ") {\n";
                    loopStack_.push_back({headerId, exitId});
                    std::string body = emitRange(bodyId, headerId, indent + 1);
                    loopStack_.pop_back();
                    stripTrailingContinue(body);
                    out += body;
                    out += ind + "}\n";
                    next = exitId;
                    return true;
                }
            }
        }

        // ---- Bottom-test (do-while / fall-through for/while): single latch. ----
        uint32_t latchId = NO_BLOCK;
        int latchCount = 0;
        for (uint32_t p : header.predecessors)
            for (const auto& e : cfg_.blocks[p].successors)
                if (e.kind == EdgeKind::BackEdge && e.targetId == headerId) {
                    latchId = p;
                    latchCount++;
                    break;
                }
        if (latchCount == 1 && latchId != NO_BLOCK && latchId != headerId) {
            const BasicBlock& latch = cfg_.blocks[latchId];
            const CondEdges lce = condEdges(latch);  // CondTaken was rewritten to BackEdge
            if (lce.fallthru && !latch.instructions.empty() &&
                isBranchMnemonic(latch.instructions.back().mnemonic) &&
                latch.instructions.back().operands.size() >= 2) {
                const uint32_t jt     = jumpTargetBlock(cfg_, latch);  // the back-edge target
                const uint32_t exitId = lce.fallthru->targetId;
                if (!inLoop[exitId]) {
                    std::string cond = conditionText(latch.instructions.back(), ctx_);
                    if (jt != headerId) cond = negateCond(cond);  // true == repeat
                    out += ind + "do {\n";
                    // No continue target: see LoopCtx. Only break (exit) is labeled.
                    loopStack_.push_back({NO_BLOCK, exitId});
                    // The body restarts from the header: skip BOTH the loop and
                    // the try check on that first block. When the header opens a
                    // try, emitRange reached it via emitTry first (try is checked
                    // before the loop), so the try is already open here; re-opening
                    // it would recurse emitTry<->emitLoop forever.
                    std::string body = emitRange(headerId, latchId, indent + 1,
                                                 /*skipTryCheckOnFirst=*/true,
                                                 /*skipLoopCheckOnFirst=*/true);
                    body += emitBlock(latch, indent + 1, /*skipLastIfBranch=*/true);
                    loopStack_.pop_back();
                    visited_[latchId] = true;
                    stripTrailingContinue(body);
                    out += body;
                    out += ind + "} while (" + cond + ");\n";
                    next = exitId;
                    return true;
                }
            }
        }
        return false;
    }

    // Reconstructs `switch (disc) { case K: ...; default: ... }` from a SwitchImm
    // jump table (header already marked visited). `next` receives the block after
    // the switch (its join), or NO_BLOCK when every case is terminal (all
    // return/throw, so there is nothing after). Returns false (out untouched) for
    // anything it can't resolve, so the caller falls back to the raw dump with no
    // regression. The discriminant is shown as its register name; there is no
    // value/expression reconstruction for it yet (see B40).
    bool emitSwitch(uint32_t headId, int indent, std::string& out, uint32_t& next) {
        const BasicBlock& head = cfg_.blocks[headId];
        if (head.instructions.empty()) return false;
        const Instruction& sw = head.instructions.back();
        if (sw.mnemonic != "SwitchImm" || sw.switchTargets.empty() || sw.operands.size() < 5)
            return false;

        uint32_t defaultId = NO_BLOCK;
        for (const auto& e : head.successors)
            if (e.kind == EdgeKind::SwitchDefault) { defaultId = e.targetId; break; }
        if (defaultId == NO_BLOCK) return false;

        const uint32_t minVal = sw.operands[3].u32;

        // Distinct case bodies in first-appearance order, each with its case
        // values. switchTargets[i] is the target for value minVal + i (dense
        // table); entries that point at the default block are range holes (the
        // value has no real case) and are dropped.
        std::vector<uint32_t> bodyOrder;
        std::vector<std::vector<uint32_t>> bodyValues;
        auto bodyIndex = [&](uint32_t id) -> int {
            for (size_t k = 0; k < bodyOrder.size(); k++)
                if (bodyOrder[k] == id) return static_cast<int>(k);
            return -1;
        };
        for (size_t i = 0; i < sw.switchTargets.size(); i++) {
            const uint32_t bodyId = findBlockAtOffset(cfg_, sw.switchTargets[i]);
            if (bodyId == NO_BLOCK) return false;  // corrupt / truncated table
            if (bodyId == defaultId) continue;     // hole -> default
            const uint32_t value = minVal + static_cast<uint32_t>(i);
            const int bi = bodyIndex(bodyId);
            if (bi < 0) { bodyOrder.push_back(bodyId); bodyValues.push_back({value}); }
            else bodyValues[static_cast<size_t>(bi)].push_back(value);
        }
        if (bodyOrder.empty()) return false;  // nothing but holes

        // Follow block (after the switch): the block the most case/default
        // bodies reconverge at via forward edges (at least two of them). NO_BLOCK
        // when every case is terminal (all return/throw) - a valid switch with
        // nothing after. The join can itself be a direct case target (an empty
        // `case K: break;` that Hermes points straight at the follow block), so
        // it is found by reconvergence, not excluded as a "body".
        std::vector<uint32_t> allBodies = bodyOrder;
        allBodies.push_back(defaultId);
        const uint32_t nblk = static_cast<uint32_t>(cfg_.blocks.size());
        std::vector<uint32_t> reachCount(nblk, 0);
        for (uint32_t body : allBodies) {
            std::vector<bool> seen(nblk, false);
            std::vector<uint32_t> stack{body};
            seen[body] = true;
            while (!stack.empty()) {
                const uint32_t id = stack.back(); stack.pop_back();
                for (const auto& e : cfg_.blocks[id].successors) {
                    if (e.kind == EdgeKind::BackEdge || e.kind == EdgeKind::ExceptionHandler) continue;
                    if (!seen[e.targetId]) { seen[e.targetId] = true; stack.push_back(e.targetId); }
                }
            }
            for (uint32_t b = 0; b < nblk; b++)
                if (seen[b] && b != body) reachCount[b]++;
        }
        uint32_t joinId = NO_BLOCK;
        for (uint32_t b = 0; b < nblk; b++) {
            if (reachCount[b] < 2) continue;
            if (joinId == NO_BLOCK || reachCount[b] > reachCount[joinId] ||
                (reachCount[b] == reachCount[joinId] &&
                 cfg_.blocks[b].startOffset < cfg_.blocks[joinId].startOffset))
                joinId = b;
        }

        // A case whose target IS the join is an empty case (`case K: break;`):
        // split those values out so the join block is not emitted as a body.
        std::vector<uint32_t> emptyValues;
        if (joinId != NO_BLOCK) {
            const int ji = bodyIndex(joinId);
            if (ji >= 0) {
                emptyValues = bodyValues[static_cast<size_t>(ji)];
                bodyOrder.erase(bodyOrder.begin() + ji);
                bodyValues.erase(bodyValues.begin() + ji);
            }
        }

        // Emit order: case bodies plus the default body (when it has one, i.e.
        // the default is not just the join), sorted by start offset = bytecode
        // order (which preserves JS fall-through between adjacent cases).
        std::vector<uint32_t> emitOrder = bodyOrder;
        const bool defaultHasBody = (defaultId != joinId);
        if (defaultHasBody && bodyIndex(defaultId) < 0) emitOrder.push_back(defaultId);
        std::sort(emitOrder.begin(), emitOrder.end(), [&](uint32_t x, uint32_t y) {
            return cfg_.blocks[x].startOffset < cfg_.blocks[y].startOffset;
        });

        const std::string ind = indentStr(indent);
        const std::string lind = indentStr(indent + 1);
        const std::string disc = regName(ctx_, sw.operands[0].u32);

        // Statements before the dispatch (discriminant setup, etc.); the trailing
        // SwitchImm is dropped by emitBlock.
        out += emitBlock(head, indent, /*skipLastIfBranch=*/false);
        out += ind + "switch (" + disc + ") {\n";

        switchStack_.push_back(joinId);
        // Empty cases (`case K: break;`) first: they exit immediately, so there
        // is no fall-through into the real bodies that follow.
        for (uint32_t v : emptyValues)
            out += lind + "case " + std::to_string(v) + ":\n";
        if (!emptyValues.empty())
            out += indentStr(indent + 2) + "break;\n";
        for (size_t k = 0; k < emitOrder.size(); k++) {
            const uint32_t bodyId = emitOrder[k];
            if (bodyId == defaultId) {
                out += lind + "default:\n";
            } else {
                for (uint32_t v : bodyValues[static_cast<size_t>(bodyIndex(bodyId))])
                    out += lind + "case " + std::to_string(v) + ":\n";
            }
            // Confine the body to the next case boundary (or the join for the
            // last one): a case with no `break` flows into the next body, and
            // recursion stops at that boundary - implicit JS fall-through.
            const uint32_t stopB = (k + 1 < emitOrder.size()) ? emitOrder[k + 1] : joinId;
            out += emitRange(bodyId, stopB, indent + 2);
        }
        switchStack_.pop_back();

        out += ind + "}\n";
        next = joinId;
        return true;
    }

    // Index of the handler whose try range starts inside `bb` (by containment,
    // see mergeHandlersByTarget), or -1.
    int findOpeningHandler(const BasicBlock& bb) const {
        for (size_t i = 0; i < handlers_.size(); i++)
            if (bb.startOffset <= handlers_[i].start && handlers_[i].start < bb.endOffset)
                return static_cast<int>(i);
        return -1;
    }

    // try { body } catch (e) { handler }. `next` receives the block where
    // normal flow resumes after the construct.
    std::string emitTry(uint32_t cur, size_t ehIdx, int indent, uint32_t& next) {
        // Mark visited BEFORE recursing: the body recursion restarts from this
        // same block with skipTryCheckOnFirst, so it runs the normal dispatch.
        visited_[cur] = true;

        const ExceptionHandlerInfo& eh = handlers_[ehIdx];
        const uint32_t catchId = findBlockAtOffset(cfg_, eh.target);
        // Re-entry point: first block reachable from both the try body and the
        // catch body (same technique as the if/else join).
        const uint32_t afterId = (catchId != NO_BLOCK) ? findJoin(cfg_, cur, catchId) : NO_BLOCK;
        const std::string ind = indentStr(indent);

        std::string out = ind + "try {\n";
        out += emitRange(cur, afterId, indent + 1, /*skipTryCheckOnFirst=*/true);

        std::string catchReg = "e";
        if (catchId != NO_BLOCK && !cfg_.blocks[catchId].instructions.empty()) {
            const Instruction& first = cfg_.blocks[catchId].instructions[0];
            if (first.mnemonic == "Catch" && !first.operands.empty())
                catchReg = regName(ctx_, first.operands[0].u32);
        }
        out += ind + "} catch (" + catchReg + ") {\n";
        if (catchId != NO_BLOCK)
            out += emitRange(catchId, afterId, indent + 1);
        out += ind + "}\n";

        next = afterId;
        return out;
    }

    // Instructions of a block, with a "// line N" marker when the source line changes.
    std::string emitBlock(const BasicBlock& bb, int indent, bool skipLastIfBranch,
                          bool skipLastRet = false) const {
        std::string out;
        const std::string ind = indentStr(indent);
        bool havePrevLine = false;
        uint32_t prevLine = 0;
        const size_t n = bb.instructions.size();

        for (size_t i = 0; i < n; i++) {
            const Instruction& instr = bb.instructions[i];
            if (instr.mnemonic == "SwitchImm") continue;  // not structured, see emitRange
            if (skipLastIfBranch && i + 1 == n && isBranchMnemonic(instr.mnemonic)) continue;
            if (skipLastRet && i + 1 == n && instr.mnemonic == "Ret") continue;  // yield: Ret is the suspend

            const SourceLocation* loc = src_.lookup(instr.offset);
            if (loc && (!havePrevLine || loc->line != prevLine)) {
                out += ind + "// line " + std::to_string(loc->line) + "\n";
                prevLine = loc->line;
                havePrevLine = true;
            }

            const std::string line = emitExpression(instr, ctx_);
            if (!line.empty()) out += ind + line + "\n";
        }
        return out;
    }

    // Marks a generator completion guard (the .return()/.throw() path of a
    // dispatch) and any chained completion blocks visited, so they are not
    // emitted. Bounded: only follows successors that are themselves completion
    // blocks (contain CompleteGenerator), which in practice are dead-end
    // `CompleteGenerator; Ret` blocks.
    void suppressCompletion(uint32_t id) {
        std::vector<uint32_t> stack{id};
        while (!stack.empty()) {
            const uint32_t b = stack.back();
            stack.pop_back();
            if (b >= cfg_.blocks.size() || visited_[b]) continue;
            visited_[b] = true;
            for (const auto& e : cfg_.blocks[b].successors)
                if (e.kind != EdgeKind::ExceptionHandler &&
                    e.targetId < cfg_.blocks.size() &&
                    blockHas(cfg_.blocks[e.targetId], "CompleteGenerator"))
                    stack.push_back(e.targetId);
        }
    }

    // True when `bb` is a generator's implicit end: `LoadConstUndefined u`,
    // the suppressed `CompleteGenerator`, and `Ret u` of that same register,
    // with no other real statement. A genuine `return x` (any other value) is
    // not matched and renders normally.
    bool isImplicitGenEnd(const BasicBlock& bb) const {
        if (bb.instructions.empty()) return false;
        const Instruction& ret = bb.instructions.back();
        if (ret.mnemonic != "Ret" || ret.operands.empty()) return false;
        const uint32_t r = ret.operands[0].u32;
        bool loadsUndef = false;
        for (size_t i = 0; i + 1 < bb.instructions.size(); i++) {
            const Instruction& in = bb.instructions[i];
            if (in.mnemonic == "LoadConstUndefined" && !in.operands.empty() &&
                in.operands[0].u32 == r) { loadsUndef = true; continue; }
            if (in.mnemonic == "CompleteGenerator") continue;
            return false;  // a real statement precedes the Ret: genuine return
        }
        return loadsUndef;
    }

    // Innermost-first stack of the loops currently being emitted, so a jump to a
    // loop's continue target / exit becomes continue / break (see emitRange).
    // continueTarget is the block a JS `continue` resumes at, the header of a
    // top-test while (the condition). It is NO_BLOCK for a do-while: `continue`
    // there resumes at the test, but a Hermes `for` keeps its update step in the
    // latch block, and a bare `continue` would skip it, so such jumps are left to
    // the if/else structuring instead. `exit` (break) is always safe.
    struct LoopCtx { uint32_t continueTarget; uint32_t exit; };

    const CFGData& cfg_;
    std::vector<ExceptionHandlerInfo> handlers_;
    const DecompileContext& ctx_;
    const SrcLookup& src_;
    std::vector<bool> visited_;
    std::vector<LoopCtx> loopStack_;
    std::vector<uint32_t> switchStack_;  // innermost-first switch join blocks (break target)
    bool isGenerator_ = false;           // entry starts with StartGenerator (function*)
    int depth_ = 0;  // emitRange recursion depth, for the nesting-limit safety net
};

} // namespace

std::string structureCFG(
    const CFGData& cfg,
    const std::vector<ExceptionHandlerInfo>& exceptionHandlers,
    const std::vector<SourceLocation>& srcLocs,
    const DecompileContext& ctx,
    bool isGenerator)
{
    if (cfg.blocks.empty()) return "";

    SrcLookup srcLookup(srcLocs);
    Structurer structurer(cfg, mergeHandlersByTarget(exceptionHandlers), ctx, srcLookup,
                          isGenerator);

    std::string out = structurer.emitRange(cfg.entryId, NO_BLOCK, 1);
    // Blocks the structuring never reached (switch, irregular CFG) are still
    // emitted, so no instruction is silently lost.
    out += structurer.emitUnvisited(1);
    return out;
}

// =============================================================================
// HBCFile::decompile()
// =============================================================================

namespace {

// Register names: rN by default, `this` / param_N from LoadParam/LoadThisNS.
std::vector<std::string> buildRegNames(const FunctionInfo& fi, const std::vector<Instruction>& instrs) {
    uint32_t maxReg = fi.frameSize;
    for (const auto& instr : instrs)
        for (const auto& op : instr.operands)
            if ((op.type == Operand::Type::Reg8 || op.type == Operand::Type::Reg32) &&
                op.u32 + 1 > maxReg)
                maxReg = op.u32 + 1;

    std::vector<std::string> regNames(maxReg);
    for (uint32_t i = 0; i < maxReg; i++) regNames[i] = "r" + std::to_string(i);

    for (const auto& instr : instrs) {
        if ((instr.mnemonic == "LoadParam" || instr.mnemonic == "LoadParamLong") &&
            instr.operands.size() >= 2) {
            uint32_t dest = instr.operands[0].u32;
            uint32_t idx  = instr.operands[1].u32;
            if (dest < regNames.size())
                regNames[dest] = (idx == 0) ? "this" : ("param_" + std::to_string(idx - 1));
        } else if (instr.mnemonic == "LoadThisNS" && !instr.operands.empty()) {
            uint32_t dest = instr.operands[0].u32;
            if (dest < regNames.size()) regNames[dest] = "this";
        }
    }

    // Hermes reuses registers aggressively: one named "this" can later be
    // overwritten with an unrelated value (seen on ridemovi.hbc, not in the
    // synthetic corpus). Emitting `this = <value>;` is a SyntaxError in any
    // mode, so such registers go back to rN. This is NOT done for param_N:
    // assigning to a parameter is valid JS, and the name stays more readable.
    static const std::unordered_set<std::string> NO_DEST_REG0 = {
        "Ret", "Throw",
        "PutById", "PutByIdLong", "TryPutById", "TryPutByIdLong",
        "PutNewOwnByIdShort", "PutNewOwnById", "PutNewOwnByIdLong",
        "PutNewOwnNEById", "PutNewOwnNEByIdLong",
        "PutByVal", "PutOwnByVal", "PutOwnByIndex", "PutOwnByIndexL",
        "StoreToEnvironment", "StoreToEnvironmentL",
        "StoreNPToEnvironment", "StoreNPToEnvironmentL",
        "SwitchImm",
    };
    for (const auto& instr : instrs) {
        if (instr.mnemonic == "LoadParam" || instr.mnemonic == "LoadParamLong" ||
            instr.mnemonic == "LoadThisNS" || NO_DEST_REG0.count(instr.mnemonic) ||
            instr.operands.empty())
            continue;
        const auto& op0 = instr.operands[0];
        if (op0.type != Operand::Type::Reg8 && op0.type != Operand::Type::Reg32) continue;
        uint32_t r = op0.u32;
        if (r < regNames.size() && regNames[r] == "this")
            regNames[r] = "r" + std::to_string(r);
    }
    return regNames;
}

// Name for a function in its own header: anonymous or non-identifier names become func_N.
std::string headerName(const FunctionInfo& fi, uint32_t functionIndex) {
    if (fi.name.rfind("anonymous_func_", 0) == 0 || !isValidIdentifier(fi.name))
        return "func_" + std::to_string(functionIndex);
    return fi.name;
}

} // namespace

namespace {

const char* const kFactoryParamNames[] = {"this", "global", "require", "importDefault",
                                          "importAll", "module", "exports", "dependencyMap"};

} // namespace

std::string HBCFile::decompile(uint32_t functionIndex) const {
    const auto& funcs = functions();
    if (functionIndex >= funcs.size()) {
        throw std::out_of_range(
            "decompile: function index " + std::to_string(functionIndex) +
            " out of range (functionCount=" + std::to_string(funcs.size()) + ")");
    }
    const FunctionInfo& fi = funcs[functionIndex];

    // "show source" directive (see Function Source Table): Hermes kept the
    // function's original source, which beats any decompilation.
    if (fi.hasPreservedSource && !fi.sourceIsHidden) {
        std::ostringstream out;
        out << "// func[" << functionIndex << "] " << fi.name
            << " \xe2\x80\x94 ORIGINAL SOURCE, NOT decompiled\n";
        out << "// Recovered verbatim from Hermes' Function Source Table "
               "(\"show source\" directive) \xe2\x80\x94 comments and formatting are the author's.\n";
        out << fi.preservedSource << "\n";
        return out.str();
    }

    const auto instrs  = disasm(functionIndex);
    // Generator resume edges (SaveGenerator block -> its resume point) let the
    // structurer reconstruct `function*`/`yield` (B23); a non-generator has no
    // SaveGenerator, so this adds no edges there.
    const auto cfgData = buildCFG(instrs, fi.bytecodeSizeInBytes, version(),
                                  fi.exceptionHandlers, /*generatorResume=*/true);

    auto regNames = buildRegNames(fi, instrs);

    // A Metro factory's parameters are (global, require, importDefault,
    // importAll, module, exports, dependencyMap).
    bool isFactory = false;
    for (const auto& mod : recover_modules())
        if (mod.functionIndex == functionIndex) { isFactory = true; break; }
    auto paramName = [&](uint32_t jsIndex) -> std::string {  // 0-based JS parameter
        if (isFactory && jsIndex + 1 < 8) return kFactoryParamNames[jsIndex + 1];
        return "param_" + std::to_string(jsIndex);
    };
    if (isFactory)
        for (auto& n : regNames)
            if (n.rfind("param_", 0) == 0) n = paramName(std::stoul(n.substr(6)));

    // Names of the function's OWN scope variables, and the register of its
    // environment (from its first CreateEnvironment). Outer scopes aren't resolved.
    std::vector<std::string> envSlotNames;
    if (fi.hasDebugInfo)
        for (const auto& v : scope_variables(functionIndex)) envSlotNames.push_back(v.name);

    int64_t ownEnvReg = -1;
    for (const auto& instr : instrs) {
        if (instr.mnemonic == "CreateEnvironment" && !instr.operands.empty()) {
            ownEnvReg = instr.operands[0].u32;
            break;
        }
    }

    // ---- Analysis annotations (value_flow, env_accesses, resolved_calls) ----
    std::unordered_map<uint32_t, InstrAnnot> annots;
    {
        std::map<uint32_t, bool> esModule;
        auto isES = [&](uint32_t m) {
            auto it = esModule.find(m);
            if (it == esModule.end()) it = esModule.emplace(m, module_exports(m).esModule).first;
            return it->second;
        };
        using K = AbstractValue::Kind;
        // Name of a value that is an entity worth naming; "" for constants,
        // object literals and anything unknown (the register stays rN).
        std::function<std::string(const AbstractValue&)> render = [&](const AbstractValue& v) -> std::string {
            switch (v.kind) {
                case K::FactoryParam:  return v.index < 8 ? kFactoryParamNames[v.index] : "";
                case K::GlobalObject:  return "globalThis";
                case K::Global:        return isValidIdentifier(v.name) ? v.name : "";
                case K::Closure:       return functionRefName(funcs, v.index);
                case K::Module:        return "module_" + std::to_string(v.index);
                case K::ImportDefault: return isES(v.index) ? "module_" + std::to_string(v.index)
                                                            : "importDefaultOf(module_" + std::to_string(v.index) + ")";
                case K::DepIndex:      return "dependencyMap[" + std::to_string(v.index) + "]";
                case K::Prop: {
                    if (!v.base) return "";
                    // _interopRequireDefault(m).default is m itself for a CommonJS module
                    if (v.base->kind == K::ImportDefault && v.name == "default" && !isES(v.base->index))
                        return "module_" + std::to_string(v.base->index);
                    const std::string b = render(*v.base);
                    return b.empty() ? "" : propAccess(b, v.name);
                }
                default: return "";
            }
        };

        std::unordered_map<uint32_t, EnvAccess> envAt;
        for (const auto& a : env_accesses(functionIndex)) envAt[a.offset] = a;
        std::map<uint32_t, std::vector<std::string>> debugNames;  // owner -> scope variables
        auto slotName = [&](const EnvAccess& a) -> std::string {
            if (!a.resolved) return "";
            if (a.env.function == functionIndex) {
                if (a.slot < envSlotNames.size() && isValidIdentifier(envSlotNames[a.slot]))
                    return envSlotNames[a.slot];
                return "envSlot_" + std::to_string(a.slot);
            }
            auto it = debugNames.find(a.env.function);
            if (it == debugNames.end()) {
                std::vector<std::string> names;
                if (a.env.function < funcs.size() && funcs[a.env.function].hasDebugInfo)
                    for (const auto& sv : scope_variables(a.env.function)) names.push_back(sv.name);
                it = debugNames.emplace(a.env.function, std::move(names)).first;
            }
            if (a.slot < it->second.size() && isValidIdentifier(it->second[a.slot]))
                return it->second[a.slot];
            return "f" + std::to_string(a.env.function) + "_slot" + std::to_string(a.slot);
        };

        std::unordered_map<uint32_t, const Instruction*> instrAt;
        for (const auto& i : instrs) instrAt[i.offset] = &i;
        for (const auto& iv : value_flow(functionIndex)) {
            auto ii = instrAt.find(iv.offset);
            if (ii == instrAt.end()) continue;
            const Instruction& instr = *ii->second;
            InstrAnnot an;
            const auto written = writtenRegisters(instr);
            const bool writesOp0 = !written.empty() && !instr.operands.empty() &&
                                   isRegisterOperand(instr.operands[0]) &&
                                   written.front() == instr.operands[0].u32;
            an.operandNames.resize(iv.operands.size());
            for (size_t k = 0; k < iv.operands.size(); ++k)
                if (iv.operands[k] && !(k == 0 && writesOp0))
                    an.operandNames[k] = render(*iv.operands[k]);
            const std::string& mn = instr.mnemonic;
            if ((mn == "Call1" || mn == "Call2" || mn == "Call3" || mn == "Call4") &&
                iv.operands.size() >= 3) {
                const auto& callee = iv.operands[1];
                const auto& self = iv.operands[2];
                if (self && self->kind == K::Undefined) an.dropThis = true;
                else if (self && callee && callee->kind == K::Prop && callee->base &&
                         *callee->base == *self && !an.operandNames[1].empty())
                    an.methodCall = true;
                if (callee && callee->kind == K::FactoryParam && callee->index == 2 &&
                    iv.result && iv.result->kind == K::Module)
                    an.comment = render(*iv.result);
            }
            if (isEnvLoad(mn) && iv.result)
                an.loadValue = render(*iv.result);
            annots[iv.offset] = std::move(an);
        }
        for (const auto& [off, a] : envAt) annots[off].slotName = slotName(a);
        for (const auto& rc : resolved_calls(functionIndex))
            if (rc.via == ResolvedCall::Via::Export) {
                auto& an = annots[rc.offset];
                const std::string target = "-> func[" + std::to_string(rc.callee) + "] " + funcs[rc.callee].name;
                an.comment = an.comment.empty() ? target : an.comment + ", " + target;
            }
    }

    DecompileContext ctx{regNames, funcs, strings(), envSlotNames, ownEnvReg,
                         array_buffer(), obj_key_buffer(), obj_value_buffer(), bigints(), &annots};

    std::vector<SourceLocation> srcLocs;
    if (fi.hasDebugInfo) srcLocs = source_locations(functionIndex);

    // Declare the scope variables, or `count = ...;` would assign to an
    // undeclared identifier (ReferenceError in strict mode).
    std::string body;
    std::string declared;
    for (const auto& name : envSlotNames) {
        if (!isValidIdentifier(name)) continue;
        if (!declared.empty()) declared += ", ";
        declared += name;
    }
    if (!declared.empty()) body += "  let " + declared + ";\n";

    // A generator inner function starts its body with StartGenerator; this drives
    // both the `function*` keyword and the yield/resume reconstruction.
    const bool isGenerator =
        cfgData.entryId < cfgData.blocks.size() &&
        !cfgData.blocks[cfgData.entryId].instructions.empty() &&
        cfgData.blocks[cfgData.entryId].instructions[0].mnemonic == "StartGenerator";

    body += structureCFG(cfgData, fi.exceptionHandlers, srcLocs, ctx, isGenerator);

    const uint32_t jsParams = fi.paramCount > 0 ? fi.paramCount - 1 : 0;  // paramCount includes `this`
    std::string params;
    for (uint32_t i = 0; i < jsParams; i++) {
        if (i > 0) params += ", ";
        params += paramName(i);
    }

    // CallDirect is rare in RN: user functions are mostly closures (CreateClosure*).
    bool calledDirectly = false;
    for (const auto& cs : call_graph())
        if (cs.calleeIndex == functionIndex && cs.isDirect) { calledDirectly = true; break; }

    int32_t moduleId = -1;
    for (const auto& mod : recover_modules())
        if (mod.functionIndex == functionIndex) { moduleId = static_cast<int32_t>(mod.moduleId); break; }

    const std::string name = headerName(fi, functionIndex);

    std::ostringstream out;
    out << "// func[" << functionIndex << "] " << fi.name << " \xe2\x80\x94 decompiled by hermit\n";
    out << "// paramCount = " << fi.paramCount << " (this + " << jsParams
        << (jsParams == 1 ? " param" : " params") << "), JS params = " << jsParams << "\n";
    if (moduleId >= 0) out << "// module #" << moduleId << "\n";

    const char* star = isGenerator ? "*" : "";
    if (calledDirectly)
        out << "function" << star << " " << name << "(" << params << ") {\n";
    else
        out << "const " << name << " = function" << star << "(" << params << ") {\n";
    out << body;
    out << "}\n";

    return out.str();
}

} // namespace hbc
