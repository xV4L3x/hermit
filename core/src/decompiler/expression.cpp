// Decompiler: one instruction as a line of pseudo-JS.

#include "decompiler/expression.h"
#include "decompiler/local_facts.h"
#include "util/slp.h"
#include "format/opcode_categories.h"
#include "hbc/format_version.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hbc {

std::string regName(const DecompileContext& ctx, uint32_t idx) {
    if (idx < ctx.regNames.size()) return ctx.regNames[idx];
    return "r" + std::to_string(idx);
}

static std::string strAt(const DecompileContext& ctx, uint32_t idx) {
    if (idx < ctx.strings.size()) return ctx.strings[idx];
    return "<str" + std::to_string(idx) + ">";
}

// IdentifierName: valid after a dot (`x.in` is legal), not necessarily as a
// variable name.
bool isIdentifierName(const std::string& s) {
    if (s.empty()) return false;
    if (!(isAsciiLetter(s[0]) || s[0] == '_' || s[0] == '$')) return false;
    for (size_t i = 1; i < s.size(); i++) {
        char c = s[i];
        if (!(isAsciiLetter(c) || isAsciiDigit(c) || c == '_' || c == '$')) return false;
    }
    return true;
}

// A name usable as a variable / function name: an IdentifierName that is not a
// reserved word (debug info can name a slot `in` or `catch`, from compiler
// temporaries).
bool isValidIdentifier(const std::string& s) {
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

// The parser names a function without a name anonymous_func_N.
bool isAnonymous(const FunctionInfo& fi) {
    return fi.name.empty() || fi.name.rfind("anonymous_func_", 0) == 0;
}

// Name of a function, in its header and where it is referenced. Anonymous
// functions and names that aren't valid JS identifiers (Metro/Babel labels
// like "?anon_0_foo" or "get Networking", seen on ridemovi.hbc) become func_N.
std::string functionRefName(const std::vector<FunctionInfo>& functions, uint32_t idx) {
    if (idx >= functions.size()) return "func_" + std::to_string(idx);
    const FunctionInfo& fi = functions[idx];
    return isAnonymous(fi) || !isValidIdentifier(fi.name) ? "func_" + std::to_string(idx) : fi.name;
}

// The code unit of the unpaired surrogate at s[i] (3 bytes, WTF-8), or 0.
static uint32_t surrogateAt(const std::string& s, size_t i) {
    auto byte = [&](size_t k) { return static_cast<uint32_t>(static_cast<unsigned char>(s[k])); };
    if (byte(i) != 0xED || i + 2 >= s.size() || byte(i + 1) < 0xA0) return 0;
    return 0xD000 | ((byte(i + 1) & 0x3F) << 6) | (byte(i + 2) & 0x3F);
}

static std::string hexEscape(const char* prefix, uint32_t value, int digits) {
    std::string out = prefix;
    for (int shift = 4 * (digits - 1); shift >= 0; shift -= 4) out += "0123456789abcdef"[(value >> shift) & 15];
    return out;
}

// `s` with its unpaired surrogates as \uXXXX, for a regexp literal.
static std::string escapeSurrogates(const std::string& s) {
    if (s.find('\xED') == std::string::npos) return s;
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        const uint32_t unit = surrogateAt(s, i);
        if (unit) { out += hexEscape("\\u", unit, 4); i += 2; }
        else out += s[i];
    }
    return out;
}

// A name shown in a `//` comment must stay on that line.
std::string commentText(std::string s) {
    for (char& c : s)
        if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    for (const char* separator : {"\xE2\x80\xA8", "\xE2\x80\xA9"})
        for (size_t i; (i = s.find(separator)) != std::string::npos;) s.replace(i, 3, " ");
    return s;
}

std::string jsStringLiteral(const std::string& s) {
    std::string out = "\"";
    for (size_t i = 0; i < s.size(); i++) {
        const char c = s[i];
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (const uint32_t unit = surrogateAt(s, i)) { out += hexEscape("\\u", unit, 4); i += 2; }
                else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
                    out += hexEscape("\\x", static_cast<unsigned char>(c), 2);
                else out += c;
        }
    }
    out += "\"";
    return out;
}

std::string builtinRef(const DecompileContext& ctx, uint32_t id) {
    const char* name = ctx.format ? ctx.format->builtinName(id) : nullptr;
    return name ? name : "builtin_" + std::to_string(id);
}

// Test for a TypeOfIs / JmpTypeOfIs mask (TypeOfIsTypes in the Hermes source).
std::string typeOfIsText(const std::string& value, uint32_t mask) {
    static const char* const NAMES[] = {"undefined", "object", "string", "symbol", "boolean",
                                        "number", "bigint", "function"};
    constexpr uint32_t OBJECT = 1u << 1, NULL_BIT = 1u << 8, ALL = (1u << 9) - 1;
    mask &= ALL;
    if (mask == ALL) return "true";
    auto any = [&](uint32_t bits) {
        std::vector<std::string> tests;
        for (uint32_t i = 0; i < 8; i++) {
            if (!(bits & (1u << i))) continue;
            std::string t = "typeof " + value + " === \"" + NAMES[i] + "\"";
            // "object" means non-null here, unless null is accepted as well.
            if ((1u << i) == OBJECT && !(bits & NULL_BIT)) t = "(" + t + " && " + value + " !== null)";
            tests.push_back(t);
        }
        if ((bits & NULL_BIT) && !(bits & OBJECT)) tests.push_back(value + " === null");
        std::string out;
        for (const auto& t : tests) out += (out.empty() ? "" : " || ") + t;
        return out.empty() ? std::string("false") : out;
    };
    size_t count = 0;
    for (uint32_t i = 0; i < 9; i++) count += (mask >> i) & 1u;
    return count <= 4 ? any(mask) : "!(" + any(ALL & ~mask) + ")";
}

// obj.prop or obj["non-identifier prop"]
std::string propAccess(const std::string& objExpr, const std::string& propName) {
    if (isIdentifierName(propName)) return objExpr + "." + propName;
    return objExpr + "[" + jsStringLiteral(propName) + "]";
}

static std::string formatDouble(double d) {
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
    if (d == 0 && std::signbit(d)) return "-0";
    if (std::abs(d) < 1e15 && d == static_cast<double>(static_cast<int64_t>(d))) {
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
    auto elems = decodeSLP(buf, start, count, ctx.format && ctx.format->literalTag6IsUndefined());
    if (!elems) return std::nullopt;

    std::vector<std::string> out;
    out.reserve(elems->size());
    for (const SLPElement& e : *elems) {
        switch (e.tag) {
            case SLPTag::Null:    out.push_back("null");  break;
            case SLPTag::Undefined: out.push_back("undefined"); break;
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
        // Plain `"__proto__": v` would set the prototype.
        s += ((*keys)[i] == "\"__proto__\"" ? "[" + (*keys)[i] + "]" : (*keys)[i]) + ": " + (*vals)[i];
    }
    return s + "}";
}

} // namespace

static std::string emitExpressionImpl(const Instruction& instr, const DecompileContext& ctx);

// `a, b, ...c`: the elements of an array literal, or the arguments of a call.
static std::string listText(const ListText& list, const DecompileContext& ctx) {
    std::string out;
    if (list.literal) {
        out = renderArrayLiteral(list.literal->operands[3].u32, list.literal->operands[2].u32, ctx);
        if (out.size() > 2) out = out.substr(1, out.size() - 2) + ", ";
        else out.clear();
    }
    for (uint32_t r : list.regs) out += regName(ctx, r) + ", ";
    return out + "..." + regName(ctx, list.spread);
}

// The VM helpers behind spread, object rest and `__proto__: v`, which JS can't
// reach. `args` are their arguments, from index 1 on. "" for any other builtin.
static std::string spreadBuiltinText(const Instruction& instr, const std::string& builtin,
                                     const std::vector<std::string>& args, const InstrAnnot* annot,
                                     const DecompileContext& ctx) {
    const std::string dest = regName(ctx, instr.operands[0].u32);
    auto assignTo = [&](const std::vector<uint32_t>& regs) {
        std::string out;
        for (uint32_t r : regs) out += regName(ctx, r) + " = ";
        return out;
    };

    // arraySpread(array, source, index) stores the elements of `source` from
    // `index` on and returns the index after the last one.
    if (builtin == "HermesBuiltin.arraySpread" && args.size() >= 4) {
        if (annot && annot->spread) {
            const auto& targets = annot->spread->targets;
            const std::string array = "[" + listText(*annot->spread->list, ctx) + "]";
            if (targets.empty()) return dest + " = " + array + ".length;";
            return assignTo(targets) + array + "; " + dest + " = " + regName(ctx, targets.front()) + ".length;";
        }
        // Holes before the spread count in the length even if it adds nothing, as
        // the language says. The VM forgets those after another spread when
        // `source` is an empty iterable but not an array.
        return dest + " = [..." + args[2] + "].reduce((i, v) => (" + args[1] + "[i] = v, i + 1), " + args[1] +
               ".length = " + args[3] + ");";
    }

    // apply(callee, array[, this]): a construction without the third argument.
    if (builtin == "HermesBuiltin.apply" && args.size() >= 3) {
        const bool construct = args.size() == 3;
        if (annot && annot->apply) {
            const std::string list = listText(annot->apply->list, ctx);
            if (construct) return dest + " = new " + args[1] + "(" + list + ");";
            if (annot->apply->methodId)
                return dest + " = " + propAccess(args[3], strAt(ctx, *annot->apply->methodId)) + "(" + list + ");";
            if (annot->lastIsUndefined) return dest + " = " + args[1] + "(" + list + ");";
            return dest + " = Reflect.apply(" + args[1] + ", " + args[3] + ", [" + list + "]);";
        }
        if (construct) return dest + " = Reflect.construct(" + args[1] + ", " + args[2] + ");";
        return dest + " = Reflect.apply(" + args[1] + ", " + args[3] + ", " + args[2] + ");";
    }
    if (builtin == "HermesBuiltin.applyWithNewTarget" && ctx.inDerivedConstructor && args.size() >= 5)
        return dest + " = super(..." + args[2] + ");";
    if (builtin == "HermesBuiltin.applyWithNewTarget" && args.size() >= 5)
        return dest + " = Reflect.construct(" + args[1] + ", " + args[2] + ", " + args[4] + ");";
    // applyArguments(callee, this[, newTarget]) passes on the caller's arguments.
    if (builtin == "HermesBuiltin.applyArguments" && args.size() >= 3) {
        if (ctx.inDerivedConstructor && args.size() >= 4 && !(annot && annot->lastIsUndefined))
            return dest + " = super(...arguments);";
        if (args.size() >= 4 && !(annot && annot->lastIsUndefined))
            return dest + " = " + args[3] + " === undefined ? Reflect.apply(" + args[1] + ", " + args[2] +
                   ", arguments) : Reflect.construct(" + args[1] + ", arguments, " + args[3] + ");";
        return dest + " = Reflect.apply(" + args[1] + ", " + args[2] + ", arguments);";
    }

    // copyDataProperties(target, source[, excluded]) defines the own enumerable
    // properties of `source` that aren't own properties of `excluded`, and
    // returns `target`.
    if (builtin == "HermesBuiltin.copyDataProperties" && args.size() >= 3) {
        const std::string &target = args[1], &source = args[2];
        if (annot && annot->spread) {
            const auto& base = annot->spread->base;
            return assignTo(annot->spread->targets) + "{" + (base ? "..." + regName(ctx, *base) + ", " : "") +
                   "..." + source + "};";
        }
        if (args.size() == 3 || (annot && annot->lastIsUndefined))
            return dest + " = Object.defineProperties(" + target +
                   ", Object.getOwnPropertyDescriptors({..." + source + "}));";
        // The getters of the excluded properties must not run.
        return "Reflect.ownKeys(Object(" + source + ")).forEach((k) => { if (!Object.prototype.hasOwnProperty.call(" +
               args[3] + " ?? {}, k) && Object.prototype.propertyIsEnumerable.call(" + source +
               ", k)) Object.defineProperty(" + target + ", k, {value: " + source +
               "[k], writable: true, enumerable: true, configurable: true}); }); " + dest + " = " + target + ";";
    }

    // silentSetPrototypeOf(object, parent) ignores a parent that can't be one.
    if (builtin == "HermesBuiltin.silentSetPrototypeOf" && args.size() >= 3) {
        const std::string set = "Reflect.setPrototypeOf(" + args[1] + ", " + args[2] + "); ";
        const std::string test = annot && annot->lastIsNull ? ""
            : "if (" + args[2] + " === null || Object(" + args[2] + ") === " + args[2] + ") ";
        return test + set + dest + " = undefined;";
    }

    if (builtin == "HermesBuiltin.exponentiationOperator" && args.size() >= 3)
        return dest + " = " + args[1] + " ** " + args[2] + ";";

    // A regexp literal sets up the names of its groups by itself.
    if (builtin == "HermesBuiltin.initRegexNamedGroups") return dest + " = undefined;";

    // The strings of a tagged template, one object per place in the source: only
    // a tagged template makes one.
    if (builtin == "HermesBuiltin.getTemplateObject" && annot && !annot->templateRaw.empty()) {
        std::string text;
        for (uint32_t id : annot->templateRaw) text += (text.empty() ? "`" : "${0}") + strAt(ctx, id);
        const bool plain = text.find(KEPT_NEWLINE) == std::string::npos && escapeSurrogates(text) == text;
        std::replace(text.begin(), text.end(), '\n', KEPT_NEWLINE);
        if (plain) return dest + " = ((strings) => strings)" + text + "`;";
    }

    // Destructuring of null or undefined.
    if (builtin == "HermesBuiltin.throwTypeError" && args.size() >= 2)
        return "throw new TypeError(\"\" + " + args[1] + ");";
    return "";
}

std::string emitExpression(const Instruction& instr, const DecompileContext& ctx) {
    std::string out = emitExpressionImpl(instr, ctx);
    if (out.empty() || !ctx.annots) return out;
    auto it = ctx.annots->find(instr.offset);
    if (it != ctx.annots->end() && !it->second.comment.empty())
        out += "  // " + it->second.comment;
    return out;
}

// Makes a generator whose yields give [value, returning] behave as usual from
// outside. Suspended at a yield, .return() resumes it, so that its `finally` runs;
// in any other state the native method does.
static const char* const DRIVE_WITH_FLAG =
    "((g) => { let paused = false, busy = false; const {next, throw: thrown, return: ret} = g; "
    "const run = (f, v) => { if (busy) return f.call(g, v); busy = true; paused = false; "
    "try { const r = f.call(g, v); paused = !r.done; return r; } finally { busy = false; } }; "
    "return Object.defineProperties(g, {next: {value: (v) => run(next, [v, false])}, "
    "throw: {value: (v) => run(thrown, v)}, "
    "return: {value: (v) => paused ? run(next, [v, true]) : run(ret, v)}}); })";

// `yield*` in such a generator: gives [value, returning] too. Otherwise what the
// VM does for it.
const char* const DELEGATE_WITH_FLAG =
    "(function*(source) { const it = source[Symbol.iterator](); "
    "const check = (r, m) => { if (Object(r) !== r) throw new TypeError(m + \" an object\"); return r; }; "
    "check(it, \"iterator is not\"); const next = it.next; let v, returning = false, r = next.call(it, v); "
    "check(r, \"iterator.next() did not return\"); for (;;) { if (r.done) return [r.value, returning]; "
    "try { [v, returning] = yield r.value; } catch (e) { const thrown = it.throw; if (thrown == null) { "
    "const ret = it.return; if (ret != null) check(ret.call(it), \"iterator.return() did not return\"); "
    "throw new TypeError(\"yield* delegate must have a .throw() method\"); } "
    "returning = false; r = check(thrown.call(it, e), \"iterator.throw() did not return\"); continue; } "
    "if (returning) { const ret = it.return; if (ret == null) return [v, true]; "
    "r = check(ret.call(it, v), \"iterator.return() did not return\"); } "
    "else r = check(next.call(it, v), \"iterator.next() did not return\"); } })";

// HermesBuiltin.spawnAsync, where the async function could not be rebuilt.
static const char* const SPAWN_ASYNC =
    "(async function(make, self, args) { const g = make.apply(self, args); let r = g.next(); while (!r.done) { "
    "let v; try { v = await r.value; } catch (e) { r = g.throw(e); continue; } r = g.next(v); } return r.value; })";

// A private name (#x) as an object, for want of the class body it belongs to: `new`
// adds the field to an object, the rest is what it says.
static std::string privateName(const std::string& description) {
    std::string name = !description.empty() && description[0] == '#' ? description.substr(1) : description;
    if (!isIdentifierName(name) || name == "constructor") name = "x";
    name = "#" + name;
    return "class extends (function(o) { return o; }) { " + name + "; constructor(o, v) { super(o); this." + name +
           " = v; } static get(o) { return o." + name + "; } static set(o, v) { o." + name +
           " = v; } static has(o) { return " + name + " in o; } }";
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
    static const std::unordered_set<std::string> SUPPRESSED = {
        "CreateEnvironment", "GetEnvironment", "GetParentEnvironment",
        "CreateInnerEnvironment", "CreateFunctionEnvironment", "CreateTopLevelEnvironment",
        "ProfilePoint", "AsyncBreakCheck", "Debugger",
        "CacheNewObject",  // v98: shape cache of a constructor
        "Catch",  // the register is extracted directly by structureCFG
        // Generator scaffolding: the control-flow meaning (yield, resume, the
        // implicit end) is reconstructed by structureCFG, see the generator arms.
        "StartGenerator", "CompleteGenerator", "ResumeGenerator",
        "SaveGenerator", "SaveGeneratorLong",
    };
    if (annot && !annot->newScope.empty()) return annot->newScope;
    if (SUPPRESSED.count(mn) || (annot && annot->drop)) return "";

    auto paramText = [&](uint32_t jsIndex) {
        return ctx.paramNames && jsIndex < ctx.paramNames->size() ? (*ctx.paramNames)[jsIndex]
                                                                  : "param_" + std::to_string(jsIndex);
    };
    // Nothing to emit when the register is itself named after the parameter
    // (see buildRegNames); otherwise it is a real copy.
    if (const auto index = loadedParam(instr)) {
        const std::string source = *index > 0 ? paramText(*index - 1) : "this";
        const std::string dest = regName(ctx, op[0].u32);
        return dest == source ? "" : dest + " = " + source + ";";
    }

    // ---- Binary arithmetic: dest = left <op> right ----
    static const std::unordered_map<std::string, std::string> BIN_ARITH = {
        {"Add", "+"}, {"AddN", "+"}, {"AddS", "+"}, {"Sub", "-"}, {"SubN", "-"},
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

    if (mn == "TypeOfIs" && op.size() >= 3)
        return reg(0) + " = " + typeOfIsText(reg(1), op[2].u32) + ";";

    // ---- Unary: dest = <op> src ----
    if (mn == "Negate" && op.size() >= 2) return reg(0) + " = -" + reg(1) + ";";
    if (mn == "Not" && op.size() >= 2)    return reg(0) + " = !" + reg(1) + ";";
    if (mn == "BitNot" && op.size() >= 2) return reg(0) + " = ~" + reg(1) + ";";
    if (mn == "TypeOf" && op.size() >= 2) return reg(0) + " = typeof " + reg(1) + ";";
    // Not `x + 1`: Inc converts to a number first ("1" becomes 2).
    if ((mn == "Inc" || mn == "Dec") && op.size() >= 2) {
        const std::string step = reg(0) + (mn == "Inc" ? "++;" : "--;");
        return op[0].u32 == op[1].u32 ? step : reg(0) + " = " + reg(1) + "; " + step;
    }
    if ((mn == "ToNumber" || mn == "ToNumeric") && op.size() >= 2)
        return reg(0) + " = +" + reg(1) + ";";
    if (mn == "ToInt32" && op.size() >= 2) return reg(0) + " = " + reg(1) + " | 0;";
    if (mn == "CoerceThisNS" && op.size() >= 2) return reg(0) + " = " + reg(1) + ";";
    if (mn == "AddEmptyString" && op.size() >= 2) return reg(0) + " = \"\" + " + reg(1) + ";";
    // A variable whose declaration hasn't run yet, or `this` before super(), holds a
    // value of the VM that no JS value is equal to.
    static const std::string EMPTY = "Symbol.for(\"uninitialized\")";
    if (mn == "ThrowIfThisInitialized" && !op.empty())
        return (annot && annot->isEmpty ? "" : "if (" + reg(0) + " !== " + EMPTY + ") ") +
               "throw new ReferenceError(\"Cannot call super constructor twice\");";
    if ((mn == "ThrowIfEmpty" || mn == "ThrowIfUndefined") && op.size() >= 2) {
        const std::string copy = op[0].u32 == op[1].u32 ? "" : reg(0) + " = " + reg(1) + ";";
        if (annot && annot->isEmpty == false) return copy;
        const std::string fail = "throw new ReferenceError(\"accessing an uninitialized variable\");";
        if (annot && annot->isEmpty == true) return fail;
        return "if (" + reg(1) + " === " + (mn == "ThrowIfEmpty" ? EMPTY : "undefined") + ") " + fail +
               (copy.empty() ? "" : " " + copy);
    }

    // ---- Mov ----
    if (isMove(mn) && op.size() >= 2)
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
    if (mn == "LoadConstEmpty")     return reg(0) + " = " + EMPTY + ";";
    if (mn == "LoadConstUndefined") return reg(0) + " = undefined;";
    if (mn == "LoadConstNull")      return reg(0) + " = null;";
    if (mn == "LoadConstTrue")      return reg(0) + " = true;";
    if (mn == "LoadConstFalse")     return reg(0) + " = false;";
    if (mn == "LoadConstZero")      return reg(0) + " = 0;";

    // ---- Objects / arrays ----
    if (mn == "NewObject") return reg(0) + " = {};";
    // Like the opcode, `__proto__:` ignores a parent that is neither an object nor
    // null, where Object.create would throw.
    if (mn == "NewObjectWithParent" && annot && annot->isThis) return reg(0) + " = this;";
    if (mn == "NewObjectWithParent" && op.size() >= 2) return reg(0) + " = {__proto__: " + reg(1) + "};";
    if (mn == "NewObjectWithBufferAndParent" && op.size() >= 2) {
        const std::string proto = reg(0) + " = {__proto__: " + reg(1);
        if (annot && annot->literal) {
            const LiteralRef& l = *annot->literal;
            const std::string lit = renderObjectLiteral(l.keys, l.values, l.count, ctx);
            if (lit.size() > 2) return proto + ", " + lit.substr(1) + ";";
        }
        return proto + "}; /* buffer literal, content not resolved */";
    }
    if (mn == "NewObjectWithBuffer" || mn == "NewObjectWithBufferLong") {
        if (annot && annot->literal) {
            const LiteralRef& l = *annot->literal;
            const std::string lit = renderObjectLiteral(l.keys, l.values, l.count, ctx);
            if (!lit.empty()) return reg(0) + " = " + lit + ";";
        } else if (op.size() >= 5) {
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
    // An own property store that must not run a setter.
    if (annot && annot->defineOwn) {
        std::string key;
        bool enumerable = true;
        if (mn == "PutOwnByVal" || mn == "DefineOwnByVal") {
            key = reg(2);
            enumerable = op.size() < 4 || op[3].u32;
        } else if (annot->slotKey) {
            key = jsStringLiteral(strAt(ctx, *annot->slotKey));
        } else if (annot->slotIndex) {
            key = std::to_string(*annot->slotIndex);
        } else if (mn.find("ByIndex") != std::string::npos) {
            key = std::to_string(op[2].u32);
        } else {
            key = jsStringLiteral(strAt(ctx, op[mn.rfind("DefineOwnById", 0) == 0 ? 3 : 2].u32));
            enumerable = mn.rfind("PutNewOwnNE", 0) != 0;
        }
        return "Object.defineProperty(" + reg(0) + ", " + key + ", {value: " + reg(1) +
               ", writable: true, enumerable: " + (enumerable ? "true" : "false") + ", configurable: true});";
    }
    if (mn == "PutOwnByIndex" || mn == "PutOwnByIndexL" ||
        mn == "DefineOwnByIndex" || mn == "DefineOwnByIndexL" ||
        mn == "DefineOwnInDenseArray" || mn == "DefineOwnInDenseArrayL") {
        if (op.size() >= 3) return reg(0) + "[" + std::to_string(op[2].u32) + "] = " + reg(1) + ";";
    }

    // ---- Accessors ----
    // Defines only the accessors that are there: the other one of an existing
    // pair stays as it is.
    if (isAccessorDefinition(mn) && op.size() >= 5) {
        std::string desc;
        auto accessor = [&](const char* name, size_t i, std::optional<bool> present) {
            if (present && !*present) return;
            const std::string field = std::string(name) + ": " + reg(i);
            desc += present ? field + ", " : "...(" + reg(i) + " && {" + field + "}), ";
        };
        accessor("get", 2, annot ? annot->hasGetter : std::nullopt);
        accessor("set", 3, annot ? annot->hasSetter : std::nullopt);
        return "Object.defineProperty(" + reg(0) + ", " + reg(1) + ", {" + desc +
               "enumerable: " + (op[4].u32 ? "true" : "false") + ", configurable: true});";
    }
    // Conversion to a string or symbol, done once: the key may be an object.
    if (mn == "ToPropertyKey" && op.size() >= 2) {
        const std::string key = reg(1);
        return reg(0) + " = " + (key[0] == '"' ? key : "Reflect.ownKeys({[" + key + "]: 0})[0]") + ";";
    }

    // ---- Property access by string (GetById*/PutById*) ----
    if (annot && !annot->globalName.empty()) return reg(0) + " = " + annot->globalName + ";";
    if (isGetById(mn) && op.size() >= 4)
        return reg(0) + " = " + propAccess(reg(1), strAt(ctx, op[3].u32)) + ";";

    static const std::unordered_set<std::string> PUT_BY_ID = {
        "PutById", "PutByIdLong", "TryPutById", "TryPutByIdLong",
        "PutByIdLoose", "PutByIdStrict", "PutByIdLooseLong", "PutByIdStrictLong",
        "TryPutByIdLoose", "TryPutByIdStrict", "TryPutByIdLooseLong", "TryPutByIdStrictLong",
        "DefineOwnById", "DefineOwnByIdLong",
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
    if (mn == "GetByIndex" && op.size() >= 3)
        return reg(0) + " = " + reg(1) + "[" + std::to_string(op[2].u32) + "];";
    if ((mn == "PutByVal" || mn == "PutByValLoose" || mn == "PutByValStrict") && op.size() >= 3)
        return reg(0) + "[" + reg(1) + "] = " + reg(2) + ";";
    // Unlike PutByVal, these take the value before the key.
    if ((mn == "PutOwnByVal" || mn == "DefineOwnByVal") && op.size() >= 3)
        return reg(0) + "[" + reg(2) + "] = " + reg(1) + ";";
    if ((mn == "PutOwnBySlotIdx" || mn == "PutOwnBySlotIdxLong") && annot && annot->slotKey)
        return propAccess(reg(0), strAt(ctx, *annot->slotKey)) + " = " + reg(1) + ";";
    if ((mn == "PutOwnBySlotIdx" || mn == "PutOwnBySlotIdxLong") && annot && annot->slotIndex)
        return reg(0) + "[" + std::to_string(*annot->slotIndex) + "] = " + reg(1) + ";";
    if (mn == "DelByVal" && op.size() >= 3)
        return reg(0) + " = delete " + reg(1) + "[" + reg(2) + "];";

    // ---- Classes ----
    if (mn == "LoadParentNoTraps" && op.size() >= 2)
        return reg(0) + " = Object.getPrototypeOf(" + reg(1) + ");";
    if (mn == "GetByIdWithReceiverLong" && op.size() >= 5)
        return reg(0) + " = Reflect.get(" + reg(1) + ", " + jsStringLiteral(strAt(ctx, op[4].u32)) + ", " + reg(3) + ");";
    if (mn == "GetByValWithReceiver" && op.size() >= 4)
        return reg(0) + " = Reflect.get(" + reg(1) + ", " + reg(2) + ", " + reg(3) + ");";
    if (mn == "PutByValWithReceiver" && op.size() >= 5) {
        auto set = [&](const std::string& receiver) {
            return "Reflect.set(" + reg(0) + ", " + reg(1) + ", " + reg(2) + ", " + receiver + ")";
        };
        if (!op[4].u32) return set(reg(3)) + ";";
        // The language throws whenever the store fails. The VM doesn't if what refuses
        // it is a property the receiver already has, or a primitive receiver: it does
        // if a property can't be added, or if the parent refuses (then so does `{}`).
        return "if (!" + set(reg(3)) + " && ((Object(" + reg(3) + ") === " + reg(3) +
               " && !Object.prototype.hasOwnProperty.call(" + reg(3) + ", " + reg(1) + ")) || !" + set("{}") +
               ")) throw new TypeError(\"Cannot assign to read-only property\");";
    }
    if (mn == "CreatePrivateName" && op.size() >= 2)
        return reg(0) + " = " + privateName(strAt(ctx, op[1].u32)) + ";";
    if (mn == "AddOwnPrivateBySym" && op.size() >= 3)
        return "new " + reg(2) + "(" + reg(0) + ", " + reg(1) + ");";
    if (mn == "GetOwnPrivateBySym" && op.size() >= 4)
        return reg(0) + " = " + reg(3) + ".get(" + reg(1) + ");";
    if (mn == "PutOwnPrivateBySym" && op.size() >= 4)
        return reg(3) + ".set(" + reg(0) + ", " + reg(1) + ");";
    if (mn == "PrivateIsIn" && op.size() >= 3)
        return reg(0) + " = " + reg(1) + ".has(" + reg(2) + ");";
    if (mn == "CreateThisForSuper" && !op.empty()) return reg(0) + " = undefined;";  // super() makes it
    if (isClassCreation(mn) && op.size() > createdFunctionOperand(mn)) {
        const uint32_t made = op[createdFunctionOperand(mn)].u32;
        const std::string text = ctx.closureText ? ctx.closureText(instr, made) : "";
        // The class goes last in the VM too, when it is the same register.
        return reg(0) + " = " + (text.empty() ? functionRefName(ctx.functions, made) : text) + ";" +
               (op[0].u32 == op[1].u32 ? "" : " " + regName(ctx, op[1].u32) + " = " + reg(0) + ".prototype;");
    }

    // ---- Calls ----
    // `args` starts with `this`. Passing it is implicit when it is undefined or
    // the object the method comes from, else it takes an explicit .call().
    auto call = [&](const std::string& callee, const std::vector<std::string>& args) {
        std::string target = callee;
        size_t first = 1;
        if (annot && (annot->dropThis || annot->methodCall)) {}  // the name already reads base.m
        else if (annot && annot->methodId && !args.empty())
            target = propAccess(args[0], strAt(ctx, *annot->methodId));
        else { target += ".call"; first = 0; }
        std::string list;
        for (size_t i = first; i < args.size(); i++) list += (i > first ? ", " : "") + args[i];
        return target + "(" + list + ")";
    };
    if ((mn == "Call1" || mn == "Call2" || mn == "Call3" || mn == "Call4") && op.size() >= 3) {
        std::vector<std::string> args;
        for (size_t i = 2; i < op.size(); i++) args.push_back(reg(i));
        return reg(0) + " = " + call(reg(1), args) + ";";
    }
    if (const FrameArgs frame = frameArgs(instr); frame.used) {
        const bool known = ctx.thisReg >= 0 && static_cast<int64_t>(frame.count) <= ctx.thisReg + 1;
        std::vector<std::string> args;  // `this` first
        for (uint32_t i = 0; known && i < frame.count; i++)
            args.push_back(regName(ctx, static_cast<uint32_t>(ctx.thisReg) - i));
        std::string list = known ? "" : "/* " + std::to_string(frame.count) + " arg(s), not resolved */";
        for (size_t i = 1; i < args.size(); i++) list += (i > 1 ? ", " : "") + args[i];

        // The callee must stay a valid identifier once comments are stripped:
        // "= /* comment */(...)" becomes "= (...)", a SyntaxError (seen on ridemovi.hbc).
        const std::string builtin = mn.rfind("CallBuiltin", 0) == 0 ? builtinRef(ctx, op[1].u32) : "";
        // The VM's version reads the frame of its caller: out of reach from JS.
        if (isRestArgsCopy(instr, ctx.format)) {
            if (annot && annot->isRestParam && annot->lastArg)
                return reg(0) + " = " + paramText(*annot->lastArg) + ";";
            return reg(0) + " = Array.prototype.slice.call(arguments, " + list + ");";
        }
        if (builtin == "HermesBuiltin.setFunctionName" && args.size() >= 3) {
            static const char* const PREFIXES[] = {"", "\"get \" + ", "\"set \" + "};
            const std::string& key = args[2];
            std::string prefix;
            if (annot && annot->lastArg && *annot->lastArg < 3) prefix = PREFIXES[*annot->lastArg];
            else if (args.size() >= 4) prefix = "[\"\", \"get \", \"set \"][" + args[3] + "] + ";
            return reg(0) + " = void Object.defineProperty(" + args[1] + ", \"name\", {value: " + prefix +
                   "(typeof " + key + " !== \"symbol\" ? " + key + " : " + key +
                   ".description === undefined ? \"\" : \"[\" + " + key + ".description + \"]\"), configurable: true});";
        }
        if (const std::string text = spreadBuiltinText(instr, builtin, args, annot, ctx); !text.empty())
            return text;
        if (!builtin.empty())
            return reg(0) + " = " + builtin + "(" + list + ");";
        if (mn.rfind("Construct", 0) == 0)
            return (annot && annot->newInto ? regName(ctx, *annot->newInto) : reg(0)) +
                   " = new " + reg(1) + "(" + list + ");";
        if (mn == "CallWithNewTarget" && ctx.inDerivedConstructor) return reg(0) + " = super(" + list + ");";
        if (mn == "CallWithNewTarget")
            return reg(0) + " = Reflect.construct(" + reg(1) + ", [" + list + "], " + reg(2) + ");";
        const std::string callee = mn.rfind("CallDirect", 0) == 0 ? functionRefName(ctx.functions, op[2].u32) : reg(1);
        return reg(0) + " = " + (known ? call(callee, args) : callee + "(" + list + ")") + ";";
    }
    if (mn == "GetBuiltinClosure" && op.size() >= 2) {
        const std::string name = builtinRef(ctx, op[1].u32);
        return reg(0) + " = " + (name == "HermesBuiltin.spawnAsync" ? SPAWN_ASYNC : name) + ";";
    }

    // ---- Closures ----
    if (isClosureOrGenerator(mn) && op.size() >= 3 && ctx.closureText) {
        const std::string text = ctx.closureText(instr, op[2].u32);
        // CreateGenerator makes the generator object itself, with this call's
        // `this` and arguments.
        const bool makesGenerator = !text.empty() && !isClosureCreation(mn);
        // Static Hermes compiles the body to a plain step(action, value).
        if (makesGenerator && text.rfind("function*", 0) != 0)
            return reg(0) + " = ((step) => Object.create({next: (v) => step(0, v), throw: (v) => step(1, v), "
                   "return: (v) => step(2, v), [Symbol.iterator]() { return this; }}))(" + text + ");";
        if (makesGenerator && ctx.resumedWithFlag && ctx.resumedWithFlag(op[2].u32))
            return reg(0) + " = " + DRIVE_WITH_FLAG + "((" + text + ").apply(this, arguments));";
        if (makesGenerator) return reg(0) + " = (" + text + ").apply(this, arguments);";
        if (!text.empty()) return reg(0) + " = " + text + ";";
    }
    if (isClosureOrGenerator(mn) && op.size() >= 3)
        return reg(0) + " = " + functionRefName(ctx.functions, op[2].u32) + ";";

    if (mn == "CreateThis" && op.size() >= 2)
        return reg(0) + " = Object.create(" + reg(1) + ");";
    if (mn == "CreateThisForNew" && op.size() >= 2)
        return reg(0) + " = Object.create(" + reg(1) + ".prototype);";
    if (mn == "SelectObject" && op.size() >= 3 && annot && annot->selectsNew)
        return op[0].u32 == op[2].u32 ? "" : reg(0) + " = " + reg(2) + ";";
    // for-in, when the loop itself could not be rebuilt (see Structurer::findForIn).
    if (mn == "GetPNameList" && op.size() >= 4)
        return reg(0) + " = " + reg(1) + " == null ? undefined : []; for (" + regName(ctx, op[2].u32) +
               " in " + reg(1) + ") " + reg(0) + ".push(" + regName(ctx, op[2].u32) + ");";
    if (mn == "GetNextPName" && op.size() >= 5)
        return "do { " + reg(0) + " = " + reg(1) + "?.shift(); } while (" + reg(0) + " !== undefined && !(" +
               reg(0) + " in Object(" + reg(2) + ")));";
    // The iterator protocol, spelled out where no for-of was found (see
    // Structurer::findForOf), e.g. in array destructuring. `undefined` in the
    // iterator register means "done", as in the VM. The register that holds the
    // source is left alone: the VM caches `next` in it.
    if (mn == "IteratorBegin" && op.size() >= 2)
        return reg(0) + " = " + reg(1) + "[Symbol.iterator]();";
    if (mn == "IteratorNext" && op.size() >= 3)
        return reg(0) + " = " + reg(1) + ".next(); if (" + reg(0) + ".done) " + reg(0) + " = " + reg(1) +
               " = undefined; else " + reg(0) + " = " + reg(0) + ".value;";
    if (mn == "IteratorClose" && op.size() >= 2) {
        const std::string close = reg(0) + "?.return?.();";
        return op[1].u32 ? "try { " + close + " } catch (ignored) {}" : close;
    }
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
    if (mn.rfind("ReifyArguments", 0) == 0 && !op.empty()) return reg(0) + " = arguments;";
    if (mn == "GetArgumentsLength" && op.size() >= 2)
        return reg(0) + " = arguments.length;";
    if ((mn == "GetArgumentsPropByVal" || mn == "GetArgumentsPropByValLoose" ||
         mn == "GetArgumentsPropByValStrict") && op.size() >= 3)
        return reg(0) + " = arguments[" + reg(1) + "];";
    if (mn == "DirectEval" && op.size() >= 2)
        return reg(0) + " = eval(" + reg(1) + ");";
    if (mn == "CreateRegExp" && op.size() >= 3)
        return reg(0) + " = /" + escapeSurrogates(strAt(ctx, op[1].u32)) + "/" + strAt(ctx, op[2].u32) + ";";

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

} // namespace hbc
