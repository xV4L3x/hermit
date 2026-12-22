// Decompiler: per-instruction expression emitter, CFG structurer and the
// HBCFile::decompile() formatter. Uses only HBCFile's public API.

#include "decompiler/decompiler.h"
#include "decompiler/local_facts.h"
#include "decompiler/step_generator.h"
#include "cfg/cfg.h"
#include "analysis/dataflow.h"
#include "util/slp.h"
#include "format/opcode_categories.h"
#include "hbc/format_version.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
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

// Not std::isalpha: it follows the locale, which Python sets (on macOS it accepts
// bytes of a UTF-8 sequence).
static bool isAsciiLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }

// IdentifierName: valid after a dot (`x.in` is legal), not necessarily as a
// variable name.
static bool isIdentifierName(const std::string& s) {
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
static std::string commentText(std::string s) {
    for (char& c : s)
        if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    for (const char* separator : {"\xE2\x80\xA8", "\xE2\x80\xA9"})
        for (size_t i; (i = s.find(separator)) != std::string::npos;) s.replace(i, 3, " ");
    return s;
}

// Stands for a line break inside a template literal, where indenting the next
// line would change the text. HBCFile::decompile puts the line breaks back.
static constexpr char KEPT_NEWLINE = '\x01';

static std::string jsStringLiteral(const std::string& s) {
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

static std::string builtinRef(const DecompileContext& ctx, uint32_t id) {
    const char* name = ctx.format ? ctx.format->builtinName(id) : nullptr;
    return name ? name : "builtin_" + std::to_string(id);
}

// Test for a TypeOfIs / JmpTypeOfIs mask (TypeOfIsTypes in the Hermes source).
static std::string typeOfIsText(const std::string& value, uint32_t mask) {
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
static std::string propAccess(const std::string& objExpr, const std::string& propName) {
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
static const char* const DELEGATE_WITH_FLAG =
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
    if (mn == "ThrowIfThisInitialized" && !op.empty())
        return "if (" + reg(0) + " !== undefined) throw new ReferenceError(\"Cannot call super constructor twice\");";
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
    static const std::unordered_set<std::string> GET_BY_ID = {
        "GetByIdShort", "GetById", "GetByIdLong", "TryGetById", "TryGetByIdLong",
    };
    if (GET_BY_ID.count(mn) && op.size() >= 4)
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
        return reg(0) + " = " + (text.empty() ? funcRefName(ctx, made) : text) + ";" +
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
        const std::string callee = mn.rfind("CallDirect", 0) == 0 ? funcRefName(ctx, op[2].u32) : reg(1);
        return reg(0) + " = " + (known ? call(callee, args) : callee + "(" + list + ")") + ";";
    }
    if (mn == "GetBuiltinClosure" && op.size() >= 2) {
        const std::string name = builtinRef(ctx, op[1].u32);
        return reg(0) + " = " + (name == "HermesBuiltin.spawnAsync" ? SPAWN_ASYNC : name) + ";";
    }

    // ---- Closures ----
    static const std::unordered_set<std::string> CREATE_CLOSURE = {
        "CreateClosure", "CreateClosureLongIndex",
        "CreateGeneratorClosure", "CreateGeneratorClosureLongIndex",
        "CreateAsyncClosure", "CreateAsyncClosureLongIndex",
        "CreateGenerator", "CreateGeneratorLongIndex",
    };
    if (CREATE_CLOSURE.count(mn) && op.size() >= 3 && ctx.closureText) {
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
    if (CREATE_CLOSURE.count(mn) && op.size() >= 3)
        return reg(0) + " = " + funcRefName(ctx, op[2].u32) + ";";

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

    if (mn.rfind("JmpBuiltinIs", 0) == 0)
        return reg(2) + (mn.rfind("JmpBuiltinIsNot", 0) == 0 ? " !== " : " === ") + builtinRef(ctx, op[1].u32);

    if (mn == "JmpTypeOfIs") return typeOfIsText(reg(1), op[2].u32);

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

uint32_t findBlockAtOffset(const CFGData& cfg, uint32_t offset) {
    for (const auto& bb : cfg.blocks)
        if (bb.startOffset == offset) return bb.id;
    return NO_BLOCK;
}

constexpr uint32_t FUNCTION_END = NO_BLOCK - 1;  // "control falls off the end of the function"

// Rebuilds structured JS from the CFG using its dominator tree (N. Ramsey,
// "Beyond Relooper", ICFP 2022). The rules that keep the output faithful:
//   - A block with one forward predecessor is emitted inline, where it is
//     reached. A block with several (a merge) is emitted right after the
//     construct of its immediate dominator.
//   - Loops and try ranges are regions. A block outside a region whose dominator
//     is inside it is emitted after the region, never nested in it.
//   - Every jump becomes "fall off the end", break / continue (labeled when it
//     crosses an inner construct), or the inline target. A jump that fits none of
//     these fails the whole reconstruction: the function is then dumped raw,
//     never emitted with a silently missing branch.
class Structurer {
public:
    Structurer(const CFGData& cfg, const std::vector<ExceptionHandlerInfo>& handlers,
               const DecompileContext& ctx, const SrcLookup& src, BodyKind kind,
               std::set<uint32_t>& notForOf, bool& resumedWithFlag)
        : cfg_(cfg), ctx_(ctx), src_(src), isGenerator_(kind.generator), notForOf_(notForOf), kind_(kind),
          resumedWithFlag_(resumedWithFlag) {
        build(handlers);
    }

    // nullopt: try again. A loop written as for-of got in the way, and is in
    // `notForOf` now, so that the next attempt spells it out; or .return() needs
    // code of its own, and `resumedWithFlag` is set.
    std::optional<std::string> run() {
        if (flagMissing_) { resumedWithFlag_ = true; return std::nullopt; }
        std::string out = attempts();
        if (!gaveUp_ || forOf_.empty()) return out;
        if (badForOf_ != NO_BLOCK) notForOf_.insert(nodes_[badForOf_].start);
        else for (const auto& kv : forOf_) notForOf_.insert(nodes_[kv.first].start);
        return std::nullopt;
    }

private:
    std::string attempts() {
        if (!ok_) return rawDump();
        for (int attempt = 0;; attempt++) {
            if (attempt == 64) chaining_ = false;  // give up on `case` fall-through
            emitted_.assign(nodes_.size(), 0);
            emitCount_ = 0;
            scopes_.clear();
            labels_ = 0;
            depth_ = 0;
            failed_ = restart_ = false;
            std::string out;
            emitNode(entry_, FUNCTION_END, 1, out);
            if (failed_) return rawDump();
            if (restart_) continue;
            // Unreachable code: still shown, so no instruction is silently lost.
            for (uint32_t i = 0; i < nodes_.size(); i++)
                if (!emitted_[i] && !nodes_[i].suppressed && !nodes_[i].ins.empty()) {
                    if (rpo_[i] != NO_BLOCK) return rawDump();  // reachable but lost
                    out += indentStr(1) + "// unreachable code: B" +
                           std::to_string(nodes_[i].blockId) + "\n" + statements(nodes_[i], 1, 0);
                }
            return out;
        }
    }

    enum class Term : uint8_t { Exit, Jump, Cond, Switch, Yield };
    enum class Place : uint8_t { Inline, Merge, After, Catch };

    // A basic block, or a piece of one: blocks are split at try range bounds.
    struct Node {
        uint32_t blockId = 0, start = 0, end = 0;
        std::vector<const Instruction*> ins;
        Term term = Term::Exit;
        std::vector<uint32_t> succ;      // Cond: {taken, fall-through}; Switch: {default, cases...}
        std::vector<uint32_t> catches;   // handlers covering this node
        std::vector<uint32_t> preds;     // reachable predecessors, exception edges included
        std::vector<uint32_t> fwdPreds;  // distinct, without exception and back edges
        bool suppressed = false;         // generator completion scaffolding
    };

    struct Region {
        bool isTry = false;
        uint32_t entry = NO_BLOCK;
        uint32_t catchId = NO_BLOCK;
        uint32_t order = 0;              // position in the handler table (inner first)
        int parent = -1;
        std::vector<bool> in;
        std::vector<uint32_t> after;     // blocks emitted right after the region
        size_t count() const { return static_cast<size_t>(std::count(in.begin(), in.end(), true)); }
    };

    struct Scope {
        enum Kind : uint8_t { Loop, Switch, Block, CaseFall } kind = Block;
        uint32_t brk = NO_BLOCK, cont = NO_BLOCK;
        int bodyIndent = -1;             // Loop: indentation of its body
        bool allowTail = false;          // Loop: a condition at the latch may close a do-while
        bool contUsed = false;
        std::string label, tailCond;
    };

    // ---- CFG preparation ----------------------------------------------------

    void build(const std::vector<ExceptionHandlerInfo>& handlers) {
        std::vector<uint32_t> cuts;
        for (const auto& h : handlers) { cuts.push_back(h.start); cuts.push_back(h.end); }
        std::sort(cuts.begin(), cuts.end());

        std::vector<uint32_t> first(cfg_.blocks.size()), lastOf(cfg_.blocks.size());
        for (const auto& bb : cfg_.blocks) {
            first[bb.id] = static_cast<uint32_t>(nodes_.size());
            Node n;
            n.blockId = bb.id;
            n.start = bb.startOffset;
            auto cut = std::upper_bound(cuts.begin(), cuts.end(), bb.startOffset);
            for (const auto& instr : bb.instructions) {
                while (cut != cuts.end() && *cut <= instr.offset) {
                    if (*cut == instr.offset && !n.ins.empty()) {
                        n.end = instr.offset;
                        n.term = Term::Jump;
                        n.succ = {static_cast<uint32_t>(nodes_.size()) + 1};
                        nodes_.push_back(n);
                        n = Node{};
                        n.blockId = bb.id;
                        n.start = instr.offset;
                    }
                    ++cut;
                }
                n.ins.push_back(&instr);
            }
            n.end = bb.endOffset;
            lastOf[bb.id] = static_cast<uint32_t>(nodes_.size());
            nodes_.push_back(n);
        }
        for (const auto& bb : cfg_.blocks) {
            Node& n = nodes_[lastOf[bb.id]];
            // Edge order is the builder's: {taken, fall-through}, {default, cases...}.
            // Kinds are not used to tell them apart, a loop edge loses its own.
            for (const auto& e : bb.successors)
                if (e.kind != EdgeKind::ExceptionHandler) n.succ.push_back(first[e.targetId]);
            const Instruction* last = n.ins.empty() ? nullptr : n.ins.back();
            if (n.succ.empty()) {
                n.term = Term::Exit;
            } else if (last && isTableSwitch(last->mnemonic) && last->operands.size() >= 5) {
                n.term = Term::Switch;
            } else if (last && last->mnemonic == "Ret") {
                n.term = Term::Yield;
                if (n.succ.size() != 1 || n.ins.size() < 2 ||
                    n.ins[n.ins.size() - 2]->mnemonic.rfind("SaveGenerator", 0) != 0) return;
            } else if (n.succ.size() == 2 && last && isBranchMnemonic(last->mnemonic) &&
                       last->operands.size() >= 2) {
                n.term = Term::Cond;
            } else if (n.succ.size() == 1 &&
                       !(last && isBranchMnemonic(last->mnemonic) && last->operands.size() >= 2)) {
                n.term = Term::Jump;
            } else {
                return;  // dangling or unexpected edge
            }
        }
        entry_ = first[cfg_.entryId];
        if (isGenerator_) dropCompletionGuards();
        if (kind_.async) suppressUnreachable(handlers);
        if (kind_.setupYield) setupYield_ = firstYield();

        // Handlers sharing a target are one try (Hermes splits its range around
        // code that must not be covered, e.g. an inlined `finally`).
        std::vector<uint32_t> catchStart;
        for (const auto& h : handlers) {
            const uint32_t block = findBlockAtOffset(cfg_, h.target);
            if (block == NO_BLOCK) return;
            const uint32_t c = first[block];
            size_t k = static_cast<size_t>(
                std::find(catchStart.begin(), catchStart.end(), c) - catchStart.begin());
            if (k == catchStart.size()) catchStart.push_back(c);
            for (auto& n : nodes_)
                if (n.start < h.end && n.end > h.start &&
                    std::find(n.catches.begin(), n.catches.end(), k) == n.catches.end())
                    n.catches.push_back(static_cast<uint32_t>(k));
        }

        findForIn(catchStart);
        findForOf(catchStart);
        // A for-of closes its iterator on .return(): nothing else does.
        for (const auto& [resume, iterator] : closedOnReturn_)
            if (std::none_of(forOf_.begin(), forOf_.end(), [&, r = resume, it = iterator](const auto& kv) {
                    return kv.second.iterator == it && r < kv.second.body.size() && kv.second.body[r];
                })) flagMissing_ = true;
        if (flagMissing_) return;
        if (!computeDominators(catchStart)) return;
        if (!computeRegions(catchStart)) return;
        ok_ = computePlacement();
    }

    static bool has(const Node& n, const char* mnemonic) {
        return std::any_of(n.ins.begin(), n.ins.end(),
                           [&](const Instruction* i) { return i->mnemonic == mnemonic; });
    }

    // The register tested by the branch that ends `n`, before any copy made in `n`.
    static uint32_t testedRegister(const Node& n) {
        uint32_t r = n.ins.back()->operands.at(1).u32;
        for (size_t k = n.ins.size() - 1; k-- > 0;)
            if (isMov(*n.ins[k]) && n.ins[k]->operands[0].u32 == r) r = n.ins[k]->operands[1].u32;
        return r;
    }

    // Whether the code from `b` on only returns the value in `value`, as a JS
    // yield does by itself on .return(). `closes`: iterators it closes first.
    bool onlyReturns(uint32_t b, uint32_t value, std::vector<uint32_t>& closes) const {
        std::set<uint32_t> holds{value};
        for (size_t steps = 0; steps < nodes_.size(); steps++) {
            const Node& n = nodes_[b];
            for (const Instruction* i : n.ins) {
                const std::string& m = i->mnemonic;
                if (m == "Ret") return holds.count(i->operands.at(0).u32) != 0;
                if (m == "CompleteGenerator" || m == "Jmp" || m == "JmpLong") continue;
                if (m == "IteratorClose" && i->operands.size() >= 2 && !i->operands[1].u32) {
                    closes.push_back(i->operands[0].u32);
                } else if (isMov(*i)) {
                    if (holds.count(i->operands[1].u32)) holds.insert(i->operands[0].u32);
                    else holds.erase(i->operands[0].u32);
                } else if (m.rfind("LoadConst", 0) == 0) {
                    holds.erase(i->operands.at(0).u32);
                } else {
                    return false;
                }
            }
            if (n.term != Term::Jump) return false;
            b = n.succ[0];
        }
        return false;
    }

    // After a yield, a branch on the second output of ResumeGenerator leaves when
    // the caller used .return(). If that is all it does, a JS yield does it by
    // itself: drop that edge, and the completion blocks behind it.
    void dropCompletionGuards() {
        std::vector<uint32_t> work;
        for (auto& n : nodes_)
            if (n.term == Term::Cond && (has(n, "ResumeGenerator") || has(n, "YieldStar"))) {
                const bool ifFalse = n.ins.back()->mnemonic.rfind("JmpFalse", 0) == 0;
                if (!ifFalse && n.ins.back()->mnemonic.rfind("JmpTrue", 0) != 0) continue;
                const uint32_t flag = testedRegister(n);
                const auto resume = std::find_if(n.ins.begin(), n.ins.end(), [&](const Instruction* i) {
                    return (i->mnemonic == "ResumeGenerator" || i->mnemonic == "YieldStar") &&
                           i->operands.size() >= 2 && i->operands[1].u32 == flag;
                });
                if (resume == n.ins.end()) continue;
                const size_t done = ifFalse ? 1 : 0;
                // Before the body starts, .return() never gets here.
                if (!has(n, "StartGenerator") || (*resume)->mnemonic == "YieldStar") {
                    if (resumedWithFlag_) continue;
                    // Nobody calls .return() on the generator behind an async function.
                    if (kind_.async) {
                        n.succ = {n.succ[1 - done]};
                        n.term = Term::Jump;
                        continue;
                    }
                    std::vector<uint32_t> closes;
                    if (!onlyReturns(n.succ[done], (*resume)->operands[0].u32, closes)) flagMissing_ = true;
                    for (uint32_t it : closes)
                        closedOnReturn_.push_back({static_cast<uint32_t>(&n - nodes_.data()), it});
                }
                if (has(nodes_[n.succ[done]], "CompleteGenerator")) work.push_back(n.succ[done]);
                n.succ = {n.succ[1 - done]};
                n.term = Term::Jump;
            }
        while (!work.empty()) {
            Node& n = nodes_[work.back()];
            work.pop_back();
            if (n.suppressed) continue;
            n.suppressed = true;
            for (uint32_t s : n.succ)
                if (has(nodes_[s], "CompleteGenerator")) work.push_back(s);
        }
    }

    // What only the dropped edges led to, e.g. a copy of a `finally`.
    void suppressUnreachable(const std::vector<ExceptionHandlerInfo>& handlers) {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{entry_};
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            if (seen[b]) continue;
            seen[b] = true;
            work.insert(work.end(), nodes_[b].succ.begin(), nodes_[b].succ.end());
            for (const auto& h : handlers)
                if (nodes_[b].start < h.end && nodes_[b].end > h.start)
                    for (uint32_t c = 0; c < nodes_.size(); c++)
                        if (nodes_[c].start == h.target) work.push_back(c);
        }
        for (uint32_t b = 0; b < nodes_.size(); b++)
            if (!seen[b]) nodes_[b].suppressed = true;
    }

    uint32_t firstYield() const {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{entry_};
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            if (seen[b]) continue;
            seen[b] = true;
            if (nodes_[b].term == Term::Yield) return b;
            work.insert(work.end(), nodes_[b].succ.begin(), nodes_[b].succ.end());
        }
        return NO_BLOCK;
    }

    // Finds the loops Hermes makes of `for (k in o)`:
    //     list = GetPNameList o; if (list === undefined) goto end;
    //     H: k = GetNextPName list, o; if (k === undefined) goto end; ...; goto H;
    // and drops the first test, which a JS for-in does by itself.
    void findForIn(const std::vector<uint32_t>& catchStart) {
        auto exitsWhenUndefined = [&](const Node& n) {
            return n.term == Term::Cond && n.ins.size() >= 2 && n.succ[0] != n.succ[1] &&
                   n.ins.back()->mnemonic.rfind("JmpUndefined", 0) == 0;
        };
        for (uint32_t p = 0; p < nodes_.size(); p++) {
            Node& pre = nodes_[p];
            if (!exitsWhenUndefined(pre)) continue;
            const Instruction& list = *pre.ins[pre.ins.size() - 2];
            if (list.mnemonic != "GetPNameList" || list.operands.size() < 4) continue;
            const uint32_t end = pre.succ[0], h = pre.succ[1];
            const Node& head = nodes_[h];
            if (h == p || !exitsWhenUndefined(head) || head.succ[0] != end || head.ins.size() != 2) continue;
            const Instruction& next = *head.ins[0];
            if (next.mnemonic != "GetNextPName" || next.operands.size() < 5) continue;
            auto reg = [](const Instruction& i, size_t k) { return i.operands[k].u32; };
            const uint32_t key = reg(next, 0);
            if (reg(*pre.ins.back(), 1) != reg(list, 0) || reg(*head.ins.back(), 1) != key) continue;
            bool same = true;
            for (size_t k = 0; k < 4; k++) same &= reg(next, k + 1) == reg(list, k) && reg(list, k) != key;
            if (!same) continue;

            // The loop must be entered from `pre` only...
            std::vector<bool> outside(nodes_.size(), false);
            std::vector<uint32_t> work{entry_};
            if (entry_ == h) continue;
            outside[entry_] = true;
            while (!work.empty()) {
                const Node& n = nodes_[work.back()];
                work.pop_back();
                auto visit = [&](uint32_t s) {
                    if (s != h && !outside[s]) { outside[s] = true; work.push_back(s); }
                };
                for (uint32_t s : n.succ) visit(s);
                for (uint32_t k : n.catches) visit(catchStart[k]);
            }
            bool loops = false, otherEntry = false;
            std::vector<bool> body(nodes_.size(), false);
            for (uint32_t i = 0; i < nodes_.size(); i++)
                for (uint32_t s : nodes_[i].succ)
                    if (s == h && i != p) {
                        if (outside[i]) otherEntry = true;
                        else if (!body[i]) { loops = true; body[i] = true; work.push_back(i); }
                    }
            if (!loops || otherEntry) continue;
            // ...and its body must leave the iteration state alone.
            body[h] = true;
            for (bool changed = true; changed;) {
                changed = false;
                for (uint32_t i = 0; i < nodes_.size(); i++)
                    if (!body[i] && !outside[i])
                        for (uint32_t s : nodes_[i].succ)
                            if (body[s]) { body[i] = changed = true; break; }
            }
            bool intact = true;
            for (uint32_t i = 0; i < nodes_.size(); i++)
                if (body[i] && i != h)
                    for (const Instruction* in : nodes_[i].ins)
                        for (uint32_t r : writtenRegisters(*in))
                            for (size_t k = 0; k < 4; k++) intact &= r != reg(list, k);
            // GetNextPName leaves `undefined` in the key, a for-in the last key.
            if (!intact || readsFirst(end, key, catchStart)) continue;

            forInLists_.insert(&list);
            forIn_.insert(h);
            pre.ins.pop_back();
            pre.succ = {h};
            pre.term = Term::Jump;
        }
    }

    // A `for (v of source)` found in the graph.
    struct ForOf {
        std::string text;        // "v of source"
        std::vector<bool> body;  // nodes that run before the iterator is closed
        uint32_t iterator = 0;   // register
    };

    // No effect and no exception: may run before or after the iterator is touched.
    static bool isPure(const Instruction& i) {
        const std::string& m = i.mnemonic;
        return m.rfind("Mov", 0) == 0 || m.rfind("LoadConst", 0) == 0 || m.rfind("LoadParam", 0) == 0 ||
               m == "NewArray" || m == "NewObject" || m == "CreateEnvironment" || m == "GetEnvironment" ||
               m == "GetParentEnvironment" || m == "GetGlobalObject" || m == "Ret" || m == "CompleteGenerator" ||
               m == "Jmp" || m == "JmpLong";
    }

    bool isPure(const Node& n) const {
        return std::all_of(n.ins.begin(), n.ins.end(),
                           [&](const Instruction* i) { return isPure(*i) || dropped_.count(i); });
    }

    // Can't throw, so it does not matter that no handler covers it.
    static bool isSafe(const Instruction& i) {
        static const std::unordered_set<std::string> SAFE = {
            "StrictEq", "StrictNeq", "Not", "TypeOf", "CreateClosure", "Catch", "SaveGenerator",
            "SaveGeneratorLong"};
        const std::string& m = i.mnemonic;
        return isPure(i) || SAFE.count(m) || m.rfind("JStrict", 0) == 0 || m.rfind("JmpTrue", 0) == 0 ||
               m.rfind("JmpFalse", 0) == 0 || m.rfind("JmpUndefined", 0) == 0 ||
               m.rfind("LoadFromEnvironment", 0) == 0 || m.rfind("StoreToEnvironment", 0) == 0 ||
               m.rfind("StoreNPToEnvironment", 0) == 0;
    }

    static bool isMov(const Instruction& i) { return i.mnemonic.rfind("Mov", 0) == 0 && i.operands.size() == 2; }

    // True if `r` is undefined whenever control enters `at`.
    bool isUndefinedAt(uint32_t at, uint32_t r, const std::vector<uint32_t>& catchStart) const {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{at};
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            if (b == entry_) return false;
            for (uint32_t p = 0; p < nodes_.size(); p++) {
                const Node& n = nodes_[p];
                if (seen[p]) continue;
                const bool throws = std::any_of(n.catches.begin(), n.catches.end(),
                                                [&](uint32_t k) { return catchStart[k] == b; });
                if (!throws && std::find(n.succ.begin(), n.succ.end(), b) == n.succ.end()) continue;
                bool any = false, last = true, all = true;  // the writes of `r` in n
                for (const Instruction* i : n.ins) {
                    const auto w = writtenRegisters(*i);
                    if (std::find(w.begin(), w.end(), r) == w.end()) continue;
                    any = true;
                    last = i->mnemonic == "LoadConstUndefined";
                    all &= last;
                }
                if (throws ? !all : !last) return false;
                seen[p] = true;
                if (!any || throws) work.push_back(p);
            }
        }
        return true;
    }

    // Finds the loops Hermes makes of `for (v of source)`:
    //     it = IteratorBegin source; ...
    //     H: v = IteratorNext it, source; if (it === undefined) goto end; body; goto H;
    // where every way out of the body closes the iterator first, and a handler
    // over the body does it for exceptions: `catch (e) { IteratorClose it; throw e; }`.
    // A JS for-of does all of that by itself, so those parts are dropped.
    void findForOf(const std::vector<uint32_t>& catchStart) {
        for (uint32_t h = 0; h < nodes_.size(); h++)
            if (has(nodes_[h], "IteratorNext") && !notForOf_.count(nodes_[h].start))
                tryForOf(h, catchStart);
    }

    void tryForOf(uint32_t h, const std::vector<uint32_t>& catchStart) {
        auto reg = [](const Instruction& i, size_t k) { return i.operands[k].u32; };
        const Node head = nodes_[h];  // a copy: nodes_ grows below
        if (h == entry_ || head.term != Term::Cond || head.succ[0] == head.succ[1]) return;

        // ---- The header: next, then the test ----
        std::map<uint32_t, uint32_t> copyOf;
        std::set<uint32_t> undef, tests, written;
        auto root = [&](uint32_t r) { auto it = copyOf.find(r); return it == copyOf.end() ? r : it->second; };
        const Instruction* next = nullptr;
        uint32_t source = 0;
        auto isDoneTest = [&](uint32_t a, uint32_t b) {
            return next && root(a) == reg(*next, 1) && (undef.count(b) || isUndefinedAt(h, b, catchStart));
        };
        for (size_t k = 0; k + 1 < head.ins.size(); k++) {
            const Instruction& i = *head.ins[k];
            if (isMov(i)) {
                copyOf[reg(i, 0)] = root(reg(i, 1));
                undef.erase(reg(i, 0));
            } else if (i.mnemonic == "LoadConstUndefined") {
                undef.insert(reg(i, 0));
                copyOf.erase(reg(i, 0));
            } else if (i.mnemonic == "IteratorNext" && !next && i.operands.size() >= 3) {
                next = &i;
                source = root(reg(i, 2));
                copyOf.erase(reg(i, 0));
                written.erase(reg(i, 0));  // v98+ passes the source in it
                continue;                  // the value and the iterator are handled apart
            } else if (i.mnemonic == "StrictEq" && isDoneTest(reg(i, 1), reg(i, 2))) {
                tests.insert(reg(i, 0));
            } else {
                return;
            }
            written.insert(reg(i, 0));
        }
        if (!next) return;
        const Instruction& test = *head.ins.back();
        const bool tested =
            (test.mnemonic.rfind("JmpTrue", 0) == 0 && tests.count(reg(test, 1))) ||
            (test.mnemonic.rfind("JmpUndefined", 0) == 0 && root(reg(test, 1)) == reg(*next, 1)) ||
            ((test.mnemonic == "JStrictEqual" || test.mnemonic == "JStrictEqualLong") &&
             isDoneTest(reg(test, 1), reg(test, 2)));
        if (!tested) return;
        const uint32_t value = reg(*next, 0), iter = reg(*next, 1), end = head.succ[0], start = head.succ[1];
        if (value == iter || written.count(iter) || written.count(value) || start == h || end == h) return;

        // ---- The handler that closes the iterator ----
        auto closes = [&](const Instruction& i, const std::map<uint32_t, uint32_t>& copies, uint32_t ignore) {
            if (i.mnemonic != "IteratorClose" || reg(i, 1) != ignore) return false;
            auto it = copies.find(reg(i, 0));
            return (it == copies.end() ? reg(i, 0) : it->second) == iter;
        };
        uint32_t closer = NO_BLOCK;
        std::vector<uint32_t> closerNodes;
        for (uint32_t k = 0; k < catchStart.size() && closer == NO_BLOCK; k++) {
            std::vector<uint32_t> chain;
            std::map<uint32_t, uint32_t> copies;
            int stage = 0;
            uint32_t error = 0;
            for (uint32_t b = catchStart[k]; chain.size() < 4; b = nodes_[b].succ[0]) {
                chain.push_back(b);
                for (const Instruction* i : nodes_[b].ins) {
                    if (stage == 0 && i->mnemonic == "Catch") { error = reg(*i, 0); stage = 1; }
                    else if (stage == 1 && isMov(*i)) copies[reg(*i, 0)] = reg(*i, 1);
                    else if (stage == 1 && closes(*i, copies, 1)) stage = 2;
                    else if (stage == 2 && i->mnemonic == "Throw" && reg(*i, 0) == error) stage = 3;
                    else stage = 9;
                }
                if (nodes_[b].term != Term::Jump) break;
            }
            if (stage == 3) { closer = k; closerNodes = chain; }
        }
        auto covered = [&](const Node& n) {
            return std::find(n.catches.begin(), n.catches.end(), closer) != n.catches.end();
        };
        if (covered(head)) return;

        // ---- The body: up to where the iterator is closed ----
        std::vector<bool> body(nodes_.size(), false);
        std::map<uint32_t, size_t> closeAt;  // node that closes -> position of the instruction
        std::vector<uint32_t> work{start};
        body[start] = true;
        bool loops = false;
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            const Node& n = nodes_[b];
            if (b == end || b == entry_) return;
            std::map<uint32_t, uint32_t> copies;
            bool closed = false;
            for (size_t k = 0; k < n.ins.size() && !closed; k++) {
                const Instruction& i = *n.ins[k];
                if (closes(i, copies, 0)) { closeAt[b] = k; closed = true; break; }
                if (isMov(i)) copies[reg(i, 0)] = reg(i, 1);
                for (uint32_t w : writtenRegisters(i)) if (w == iter) return;
                if (!covered(n) && !isSafe(i)) return;
            }
            if (closed) {
                if (covered(n)) return;
                for (size_t k = 0; k < closeAt[b]; k++) if (!isPure(*n.ins[k])) return;
                continue;
            }
            if (n.term == Term::Exit && (n.ins.empty() || n.ins.back()->mnemonic != "Throw")) return;
            auto visit = [&](uint32_t s) {
                if (s == h) loops = true;
                else if (!body[s]) { body[s] = true; work.push_back(s); }
            };
            for (uint32_t s : n.succ) visit(s);
            for (uint32_t k : n.catches)  // a handler around the whole loop is not part of it
                if (k != closer && std::find(head.catches.begin(), head.catches.end(), k) == head.catches.end())
                    visit(catchStart[k]);
        }
        if (!loops) return;

        // ---- Nothing else gets in, and nothing else uses the handler ----
        std::vector<bool> live(nodes_.size(), false);
        live[entry_] = true;
        work = {entry_};
        while (!work.empty()) {
            const Node& n = nodes_[work.back()];
            work.pop_back();
            auto visit = [&](uint32_t s) { if (!live[s]) { live[s] = true; work.push_back(s); } };
            for (uint32_t s : n.succ) visit(s);
            for (uint32_t k : n.catches) visit(catchStart[k]);
        }
        uint32_t pre = NO_BLOCK;
        for (uint32_t b = 0; b < nodes_.size(); b++) {
            if (!live[b]) continue;
            const Node& n = nodes_[b];
            if (closer != NO_BLOCK && covered(n) && !body[b]) return;
            for (uint32_t s : n.succ) {
                if (s == h && !body[b]) {
                    if (pre != NO_BLOCK) return;
                    pre = b;
                }
                if (s != h && body[s] && !body[b] && b != h) return;
            }
            for (uint32_t k : n.catches) if (body[catchStart[k]] && !body[b]) return;
        }
        if (pre == NO_BLOCK) return;

        // ---- IteratorBegin, right before the loop ----
        std::vector<const Instruction*> drop{next};
        const Instruction* begin = nullptr;
        uint32_t it = iter;
        for (uint32_t b = pre; !begin;) {
            const Node& n = nodes_[b];
            if (n.term != Term::Jump || n.catches != head.catches) return;
            for (size_t k = n.ins.size(); k-- > 0;) {
                const Instruction& i = *n.ins[k];
                if (i.mnemonic == "IteratorBegin" && reg(i, 0) == it) { begin = &i; break; }
                if (!isPure(i)) return;
                const auto w = writtenRegisters(i);
                if (isMov(i) && reg(i, 0) == it) { it = reg(i, 1); drop.push_back(&i); }
                else if (std::find(w.begin(), w.end(), it) != w.end()) return;
                if (std::find(w.begin(), w.end(), source) != w.end()) return;
            }
            if (begin) break;
            uint32_t only = NO_BLOCK;
            for (uint32_t p = 0; p < nodes_.size(); p++)
                for (uint32_t s : nodes_[p].succ)
                    if (live[p] && s == b) { if (only != NO_BLOCK) return; only = p; }
            if (only == NO_BLOCK || only == pre) return;
            b = only;
        }
        if (begin->operands.size() < 2 || reg(*begin, 1) != source) return;
        drop.push_back(begin);

        // ---- What the dropped instructions wrote is not used ----
        written.insert(iter);
        written.insert(it);
        // The header may also hold a copy unrelated to the iteration: it moves to
        // the start of the body, to the end of the loop, or both.
        std::vector<const Instruction*> atStart, atEnd;
        for (uint32_t r : written) {
            const bool s = r != iter && r != it && readsFirst(start, r, catchStart);
            const bool e = readsFirst(end, r, catchStart);
            if (!s && !e) continue;
            const Instruction* only = nullptr;
            for (const Instruction* i : head.ins) {
                const auto w = writtenRegisters(*i);
                if (std::find(w.begin(), w.end(), r) == w.end()) continue;
                if (only) return;
                only = i;
            }
            if (!only) return;
            if (only->mnemonic != "LoadConstUndefined") {
                if (!isMov(*only)) return;
                const uint32_t from = reg(*only, 1);
                if (from == iter || from == it || written.count(from) || (e && from == value)) return;
            }
            if (s) atStart.push_back(only);
            if (e) atEnd.push_back(only);
        }
        if (readsFirst(end, value, catchStart)) return;  // undefined there, a for-of leaves the last value
        for (uint32_t b = 0; b < body.size(); b++) {
            if (!body[b]) continue;
            const Node& n = nodes_[b];
            const size_t stop = closeAt.count(b) ? closeAt[b] : n.ins.size();
            for (size_t k = 0; k < stop; k++) {
                const Instruction& i = *n.ins[k];
                const auto w = writtenRegisters(i);
                for (size_t o = 0; o < i.operands.size(); o++)
                    if (isRegisterOperand(i.operands[o]) && reg(i, o) == iter && (o > 0 || w.empty())) {
                        if (!closeAt.count(b) || !isMov(i)) return;
                        drop.push_back(&i);
                    }
            }
        }

        // ---- Commit ----
        auto insert = [&](size_t side, std::vector<const Instruction*> ins) {
            if (ins.empty()) return;
            Node n;
            n.blockId = head.blockId;
            n.start = n.end = head.end;
            n.catches = head.catches;
            n.ins = std::move(ins);
            n.term = Term::Jump;
            n.succ = {head.succ[side]};
            nodes_[h].succ[side] = static_cast<uint32_t>(nodes_.size());
            nodes_.push_back(std::move(n));
            body.push_back(side == 1);
        };
        insert(0, std::move(atEnd));
        insert(1, std::move(atStart));
        // A closing node ends where it closes.
        for (const auto& [b, k] : closeAt) {
            Node rest = nodes_[b];
            rest.ins.erase(rest.ins.begin(), rest.ins.begin() + static_cast<std::ptrdiff_t>(k) + 1);
            rest.start = nodes_[b].ins[k]->offset + 1;
            drop.push_back(nodes_[b].ins[k]);
            uint32_t to = static_cast<uint32_t>(nodes_.size());
            if (rest.ins.empty() || (rest.term == Term::Jump && rest.ins.size() == 1 && endsInJmp(rest)))
                to = rest.succ[0];  // nothing left: go straight to the target
            Node& n = nodes_[b];
            n.ins.resize(k + 1);
            n.end = rest.start;
            n.term = Term::Jump;
            n.succ = {to};
            if (to == nodes_.size()) { nodes_.push_back(std::move(rest)); body.push_back(false); }
        }
        if (closer != NO_BLOCK) {
            for (Node& n : nodes_)
                n.catches.erase(std::remove(n.catches.begin(), n.catches.end(), closer), n.catches.end());
            for (uint32_t b : closerNodes) nodes_[b].suppressed = true;
        }
        dropped_.insert(drop.begin(), drop.end());
        body[h] = true;
        forOf_[h] = {regName(ctx_, value) + " of " + regName(ctx_, source), std::move(body), it};
    }

    static bool endsInJmp(const Node& n) {
        return n.ins.back()->mnemonic == "Jmp" || n.ins.back()->mnemonic == "JmpLong";
    }

    // True if some path from the start of `from` reads `r` before writing it.
    bool readsFirst(uint32_t from, uint32_t r, const std::vector<uint32_t>& catchStart) const {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{from};
        seen[from] = true;
        while (!work.empty()) {
            const Node& n = nodes_[work.back()];
            work.pop_back();
            bool written = false;
            for (const Instruction* in : n.ins) {
                const auto w = writtenRegisters(*in);
                for (size_t k = 0; k < in->operands.size(); k++)
                    if (isRegisterOperand(in->operands[k]) && in->operands[k].u32 == r &&
                        !(k == 1 && in->mnemonic == "ResumeGenerator") &&  // an output too
                        (k > 0 || w.empty() || w.front() != r)) return true;
                const FrameArgs args = frameArgs(*in);
                if (args.used && r <= ctx_.thisReg && ctx_.thisReg - r < args.count) return true;
                if (std::find(w.begin(), w.end(), r) != w.end()) { written = true; break; }
            }
            auto visit = [&](uint32_t s) { if (!seen[s]) { seen[s] = true; work.push_back(s); } };
            for (uint32_t k : n.catches) visit(catchStart[k]);
            if (!written) for (uint32_t s : n.succ) visit(s);
        }
        return false;
    }

    // Reverse postorder, immediate dominators (Cooper-Harvey-Kennedy), forward
    // predecessors. False if the CFG is irreducible.
    bool computeDominators(const std::vector<uint32_t>& catchStart) {
        const size_t n = nodes_.size();
        std::vector<std::vector<uint32_t>> all(n);  // exception edges first: catches come last in RPO
        for (size_t i = 0; i < n; i++) {
            for (uint32_t k : nodes_[i].catches) all[i].push_back(catchStart[k]);
            all[i].insert(all[i].end(), nodes_[i].succ.begin(), nodes_[i].succ.end());
        }
        std::vector<bool> seen(n, false);
        std::vector<std::pair<uint32_t, size_t>> stack{{entry_, 0}};
        seen[entry_] = true;
        while (!stack.empty()) {
            const uint32_t b = stack.back().first;
            if (stack.back().second < all[b].size()) {
                const uint32_t s = all[b][stack.back().second++];
                if (!seen[s]) { seen[s] = true; stack.push_back({s, 0}); }
            } else {
                order_.push_back(b);
                stack.pop_back();
            }
        }
        std::reverse(order_.begin(), order_.end());
        rpo_.assign(n, NO_BLOCK);
        for (uint32_t i = 0; i < order_.size(); i++) rpo_[order_[i]] = i;
        for (uint32_t b : order_)
            for (uint32_t s : all[b]) nodes_[s].preds.push_back(b);

        idom_.assign(n, NO_BLOCK);
        idom_[entry_] = entry_;
        for (bool changed = true; changed;) {
            changed = false;
            for (uint32_t b : order_) {
                if (b == entry_) continue;
                uint32_t d = NO_BLOCK;
                for (uint32_t p : nodes_[b].preds)
                    if (idom_[p] != NO_BLOCK) d = (d == NO_BLOCK) ? p : commonDominator(d, p);
                if (idom_[b] != d) { idom_[b] = d; changed = true; }
            }
        }

        // Pre/post numbering of the dominator tree, for O(1) dominance tests.
        std::vector<std::vector<uint32_t>> kids(n);
        for (uint32_t b : order_) if (b != entry_) kids[idom_[b]].push_back(b);
        domIn_.assign(n, 0);
        domOut_.assign(n, 0);
        uint32_t clock = 0;
        stack.assign(1, {entry_, 0});
        domIn_[entry_] = clock++;
        while (!stack.empty()) {
            const uint32_t b = stack.back().first;
            if (stack.back().second < kids[b].size()) {
                const uint32_t c = kids[b][stack.back().second++];
                domIn_[c] = clock++;
                stack.push_back({c, 0});
            } else {
                domOut_[b] = clock++;
                stack.pop_back();
            }
        }

        for (uint32_t b : order_) {
            for (uint32_t k : nodes_[b].catches)
                if (rpo_[catchStart[k]] <= rpo_[b]) return false;
            for (uint32_t s : nodes_[b].succ) {
                if (rpo_[s] <= rpo_[b]) {
                    if (!dominates(s, b)) return false;
                    continue;
                }
                auto& fp = nodes_[s].fwdPreds;
                if (std::find(fp.begin(), fp.end(), b) == fp.end()) fp.push_back(b);
            }
        }
        return true;
    }

    uint32_t commonDominator(uint32_t a, uint32_t b) const {
        while (a != b) {
            while (rpo_[a] > rpo_[b]) a = idom_[a];
            while (rpo_[b] > rpo_[a]) b = idom_[b];
        }
        return a;
    }

    bool dominates(uint32_t a, uint32_t b) const {
        return domIn_[a] <= domIn_[b] && domOut_[b] <= domOut_[a];
    }

    // Adds every block on a path from the entry of the region to a member.
    void close(Region& r) const {
        std::vector<uint32_t> work;
        for (uint32_t b : order_) if (r.in[b] && b != r.entry) work.push_back(b);
        r.in[r.entry] = true;
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            for (uint32_t p : nodes_[b].preds)
                if (!r.in[p]) { r.in[p] = true; work.push_back(p); }
        }
    }

    bool computeRegions(const std::vector<uint32_t>& catchStart) {
        const size_t n = nodes_.size();
        std::map<uint32_t, Region> loops;
        for (uint32_t b : order_)
            for (uint32_t s : nodes_[b].succ)
                if (rpo_[s] <= rpo_[b]) {
                    Region& r = loops[s];
                    r.entry = s;
                    r.in.resize(n, false);
                    r.in[b] = true;
                }
        // The body of a for-of includes what runs on the way out, up to where the
        // iterator is closed: outside the loop, it would run after that.
        for (const auto& [h, loop] : forOf_) {
            auto it = loops.find(h);
            if (it == loops.end()) continue;
            for (uint32_t b : order_) if (b < loop.body.size() && loop.body[b]) it->second.in[b] = true;
        }
        for (auto& kv : loops) { close(kv.second); regions_.push_back(std::move(kv.second)); }

        for (uint32_t k = 0; k < catchStart.size(); k++) {
            Region r;
            r.isTry = true;
            r.order = k;
            r.catchId = catchStart[k];
            r.in.assign(n, false);
            for (uint32_t b : order_) {
                const auto& c = nodes_[b].catches;
                if (std::find(c.begin(), c.end(), k) == c.end()) continue;
                r.in[b] = true;
                r.entry = (r.entry == NO_BLOCK) ? b : commonDominator(r.entry, b);
            }
            if (r.entry == NO_BLOCK) continue;  // the whole try is unreachable
            close(r);
            regions_.push_back(std::move(r));
        }

        // Make the regions nest. Two that overlap (a `return` inside a try leaves
        // the enclosing loop's natural set) are fixed by growing the outer one.
        std::vector<int> top;
        std::vector<size_t> bySize(regions_.size());
        for (size_t round = 0;; round++) {
            if (round > 100 + 4 * regions_.size()) return false;
            std::vector<size_t> size(regions_.size());
            for (size_t i = 0; i < regions_.size(); i++) { bySize[i] = i; size[i] = regions_[i].count(); }
            std::sort(bySize.begin(), bySize.end(), [&](size_t a, size_t b) {
                if (size[a] != size[b]) return size[a] > size[b];
                if (regions_[a].isTry != regions_[b].isTry) return regions_[a].isTry;
                return regions_[a].order > regions_[b].order;
            });
            top.assign(n, -1);
            bool grown = false;
            for (size_t i : bySize) {
                Region& r = regions_[i];
                r.parent = top[r.entry];
                for (uint32_t b : order_) {
                    if (!r.in[b] || top[b] == r.parent) continue;
                    int o = top[b];
                    if (o < 0 || regions_[static_cast<size_t>(o)].in[r.entry]) o = r.parent;
                    Region& s = regions_[static_cast<size_t>(o)];
                    Region& outer = s.in[r.entry] ? s : r;
                    Region& inner = s.in[r.entry] ? r : s;
                    if (!outer.in[inner.entry]) return false;
                    for (size_t j = 0; j < n; j++) if (inner.in[j]) outer.in[j] = true;
                    close(outer);
                    grown = true;
                    break;
                }
                if (grown) break;
                for (uint32_t b : order_) if (r.in[b]) top[b] = static_cast<int>(i);
            }
            if (!grown) break;
        }
        // A `try` with several entries is written from above them all. Nothing it takes
        // in that way may throw: its `catch` would run. Unless one further in does.
        for (size_t t = 0; t < regions_.size(); t++) {
            const Region& r = regions_[t];
            if (!r.isTry) continue;
            auto caughtWithin = [&](uint32_t b) {
                const auto& c = nodes_[b].catches;
                for (int o = top[b]; o >= 0; o = regions_[static_cast<size_t>(o)].parent) {
                    const Region& s = regions_[static_cast<size_t>(o)];
                    if (s.isTry && std::find(c.begin(), c.end(), s.order) != c.end()) return true;
                    if (static_cast<size_t>(o) == t) return false;
                }
                return false;
            };
            for (uint32_t b : order_)
                if (r.in[b] && !caughtWithin(b) &&
                    !std::all_of(nodes_[b].ins.begin(), nodes_[b].ins.end(), [](const Instruction* i) {
                        return isSafe(*i) || i->mnemonic == "Ret" || i->mnemonic == "StartGenerator" ||
                               i->mnemonic == "ResumeGenerator" || i->mnemonic == "CompleteGenerator"; }))
                    return false;
        }
        innermost_ = top;
        entries_.assign(n, {});
        catchOf_.assign(n, -1);
        for (size_t i : bySize) {  // outermost first
            Region& r = regions_[i];
            entries_[r.entry].push_back(i);
            if (!r.isTry) continue;
            if (!nodes_[r.catchId].fwdPreds.empty() || r.in[r.catchId]) return false;
            catchOf_[r.catchId] = static_cast<int>(i);
        }
        return true;
    }

    // Instructions that cannot throw: a `return` made only of these can stay
    // inside a try it is not covered by.
    static bool cannotThrow(const Node& n) {
        return std::all_of(n.ins.begin(), n.ins.end(), [](const Instruction* i) {
            const std::string& m = i->mnemonic;
            return m == "Ret" || m.rfind("Mov", 0) == 0 || m.rfind("LoadConst", 0) == 0 ||
                   m.rfind("LoadFromEnvironment", 0) == 0 || m.rfind("LoadParam", 0) == 0 ||
                   m == "CompleteGenerator";
        });
    }

    bool computePlacement() {
        // Making the regions nest may have pulled code into a for-of that runs
        // after the iterator is closed.
        for (const Region& r : regions_) {
            auto it = r.isTry ? forOf_.end() : forOf_.find(r.entry);
            if (it == forOf_.end()) continue;
            for (uint32_t b : order_)
                if (r.in[b] && !(b < it->second.body.size() && it->second.body[b]) && !isPure(nodes_[b])) {
                    badForOf_ = r.entry;
                    return false;
                }
        }
        place_.assign(nodes_.size(), Place::Inline);
        merges_.assign(nodes_.size(), {});
        for (uint32_t b : order_) {
            if (b == entry_) continue;
            if (catchOf_[b] >= 0) { place_[b] = Place::Catch; continue; }
            const Node& n = nodes_[b];
            int left = -1;            // outermost region that b is not part of
            bool leavesTry = false, leavesForOf = false;
            for (int r = innermost_[idom_[b]]; r >= 0; r = regions_[static_cast<size_t>(r)].parent)
                if (!regions_[static_cast<size_t>(r)].in[b]) {
                    left = r;
                    leavesTry |= regions_[static_cast<size_t>(r)].isTry;
                    leavesForOf |= !regions_[static_cast<size_t>(r)].isTry &&
                                   forOf_.count(regions_[static_cast<size_t>(r)].entry);
                }
            const bool single = n.fwdPreds.size() == 1;
            // A `return` that ends the loop's own test stays after the loop, so
            // that the test can close a do-while.
            const Node& p = nodes_[idom_[b]];
            const bool endsLoop = forIn_.count(idom_[b]) ||
                (forOf_.count(idom_[b]) && p.succ[0] == b) || (p.term == Term::Cond &&
                rpo_[p.succ[p.succ[0] == b ? 1 : 0]] <= rpo_[idom_[b]]);
            const bool leaf = single && n.term == Term::Exit && entries_[b].empty() && !endsLoop &&
                              (!leavesTry || cannotThrow(n)) && !leavesForOf;
            // Written inside a for-of, it runs before the iterator is closed: fine
            // for what only moves registers on the way out. Not where the loop's own
            // end arrives too.
            const bool wayOut = leavesForOf && !forOf_.count(idom_[b]) && !leavesTry &&
                                !endsLoop && entries_[b].empty() &&
                                (n.term == Term::Exit || n.term == Term::Jump) && isPure(n);
            if (left >= 0 && !leaf && !wayOut) {
                place_[b] = Place::After;
                regions_[static_cast<size_t>(left)].after.push_back(b);
            } else if (!single) {
                place_[b] = Place::Merge;
                merges_[idom_[b]].push_back(b);
            }
        }
        return true;
    }

    // ---- Emission -----------------------------------------------------------
    // `follow` is the block control reaches by falling off the end of the text
    // being emitted, NO_BLOCK where it must not. Functions returning a block id
    // hand back the block to continue with at the same indentation and follow, so
    // straight-line code does not recurse.

    void emitNode(uint32_t b, uint32_t follow, int indent, std::string& out) {
        struct Pop { int& d; ~Pop() { --d; } } pop{depth_};
        if (++depth_ > 400) { failed_ = true; return; }
        while (b != NO_BLOCK && !failed_ && !restart_) {
            if (emitted_[b]) { failed_ = true; return; }
            emitted_[b] = ++emitCount_;
            b = step(b, 0, follow, indent, out);
        }
    }

    uint32_t step(uint32_t b, size_t k, uint32_t follow, int indent, std::string& out) {
        if (k < entries_[b].size()) {
            const Region& r = regions_[entries_[b][k]];
            return emitThen(r.after, follow, indent, out, [&](uint32_t f, std::string& o) {
                if (r.isTry) emitTry(r, b, k, f, indent, o);
                else emitLoop(b, k, f, indent, o);
                return NO_BLOCK;
            });
        }
        const Node& n = nodes_[b];
        switch (n.term) {
            case Term::Exit:
                if (!(isGenerator_ && follow == FUNCTION_END && isImplicitGenEnd(n)))
                    out += statements(n, indent, 0);
                return NO_BLOCK;
            case Term::Yield: {
                out += statements(n, indent, 1);
                if (b == setupYield_) break;
                std::string sent;  // the value passed to .next(), if the resume point reads it
                const Node& resume = nodes_[n.succ[0]];
                if (!resume.ins.empty() && resume.ins[0]->mnemonic == "ResumeGenerator" &&
                    resume.ins[0]->operands.size() >= 2) {
                    sent = regName(ctx_, resume.ins[0]->operands[0].u32);
                    if (resumedWithFlag_)
                        sent = "[" + sent + ", " + regName(ctx_, resume.ins[0]->operands[1].u32) + "]";
                    sent += " = ";
                }
                out += indentStr(indent) + sent + (kind_.async ? "await " : "yield ") +
                       regName(ctx_, n.ins.back()->operands.at(0).u32) + ";\n";
                break;
            }
            case Term::Switch:
                out += statements(n, indent, 1);
                return emitSwitch(b, follow, indent, out);
            default:
                out += statements(n, indent, endsInBranch(n) ? 1 : 0);
        }
        return emitThen(merges_[b], follow, indent, out, [&](uint32_t f, std::string& o) {
            return n.term == Term::Cond ? emitCond(b, f, indent, o)
                                        : jump(n.succ[0], f, indent, o);
        });
    }

    // Emits `inner`, then the blocks of `list` in order. A jump to one of them
    // that is not a plain fall-through breaks out of a labeled block.
    template <typename Inner>
    uint32_t emitThen(const std::vector<uint32_t>& list, uint32_t follow, int indent,
                      std::string& out, Inner inner) {
        if (list.empty()) return inner(follow, out);
        for (size_t i = list.size(); i-- > 0;) {
            Scope s;
            s.brk = list[i];
            scopes_.push_back(s);
        }
        std::string text;
        const uint32_t rest = inner(list[0], text);
        emitNode(rest, list[0], indent, text);
        for (size_t i = 0; i < list.size(); i++) {
            const std::string label = scopes_.back().label;
            scopes_.pop_back();
            if (!label.empty())
                text = indentStr(indent) + label + ": {\n" + reindent(text) + indentStr(indent) + "}\n";
            if (i + 1 < list.size()) emitNode(list[i], list[i + 1], indent, text);
        }
        out += text;
        return list.back();
    }

    // Continues at `t`: nothing to write if control falls there anyway, a
    // break/continue if it is an enclosing target, else `t` itself, inline.
    uint32_t jump(uint32_t t, uint32_t follow, int indent, std::string& out) {
        if (t == follow || breakOrContinue(t, indent, out)) return NO_BLOCK;
        if (place_[t] != Place::Inline) { failed_ = true; return NO_BLOCK; }
        return t;
    }

    std::string branch(uint32_t t, uint32_t follow, int indent) {
        std::string out;
        emitNode(jump(t, follow, indent, out), follow, indent, out);
        return out;
    }

    // The innermost loop/switch that an unlabeled break or continue to `t`
    // would act on, or nullptr.
    Scope* unlabeled(uint32_t t, bool& isContinue) {
        bool inBreakable = false, inLoop = false;
        for (size_t i = scopes_.size(); i-- > 0;) {
            Scope& s = scopes_[i];
            if (s.kind != Scope::Loop && s.kind != Scope::Switch) continue;
            if (s.brk == t && !inBreakable) { isContinue = false; return &s; }
            if (s.cont == t && !inLoop) { isContinue = true; return &s; }
            inBreakable = true;
            inLoop |= s.kind == Scope::Loop;
        }
        return nullptr;
    }

    bool breakOrContinue(uint32_t t, int indent, std::string& out) {
        bool isContinue = false;
        Scope* target = unlabeled(t, isContinue);
        std::string label;
        for (size_t i = scopes_.size(); !target && i-- > 0;) {
            Scope& s = scopes_[i];
            if (s.brk != t && s.cont != t) continue;
            if (s.kind == Scope::CaseFall) {  // JS has no jump to the next case: undo the chaining
                noChain_.insert(t);
                restart_ = true;
                return true;
            }
            target = &s;
            isContinue = s.cont == t;
            if (s.label.empty()) s.label = "L" + std::to_string(++labels_);
            label = " " + s.label;
        }
        if (!target) return false;
        target->contUsed |= isContinue;
        out += indentStr(indent) + (isContinue ? "continue" : "break") + label + ";\n";
        return true;
    }

    // A branch side that is just a return/throw/break/continue.
    bool leavesAtOnce(uint32_t t) {
        bool isContinue = false;
        if (unlabeled(t, isContinue)) return true;
        return place_[t] == Place::Inline && nodes_[t].term == Term::Exit && entries_[t].empty();
    }

    uint32_t emitCond(uint32_t b, uint32_t follow, int indent, std::string& out) {
        const Node& n = nodes_[b];
        uint32_t t = n.succ[0], e = n.succ[1];
        if (t == e) return jump(t, follow, indent, out);
        std::string cond = conditionText(*n.ins.back(), ctx_);

        // Last thing in a loop body, one side repeats and the other leaves: do-while.
        if (!scopes_.empty()) {
            Scope& s = scopes_.back();
            if (s.kind == Scope::Loop && s.allowTail && !s.contUsed && indent == s.bodyIndent &&
                follow == s.cont && ((t == s.cont && e == s.brk) || (e == s.cont && t == s.brk))) {
                s.tailCond = (t == s.cont) ? cond : negateCond(cond);
                return NO_BLOCK;
            }
        }

        const bool eLeaves = e != follow && leavesAtOnce(e);
        bool tLeaves = t != follow && leavesAtOnce(t);
        const bool both = eLeaves && tLeaves;
        if (t == follow || (eLeaves && !tLeaves)) {
            std::swap(t, e);
            cond = negateCond(cond);
        }
        const std::string ind = indentStr(indent);
        const size_t before = out.size();
        out += ind + "if (" + cond + ") {\n";
        const std::string body = branch(t, follow, indent + 1);
        out += body;
        if (e == follow) { out += ind + "}\n"; return NO_BLOCK; }
        if (!both && endsWithExit(body, indent + 1)) {  // no `else` needed
            out += ind + "}\n";
            return jump(e, follow, indent, out);
        }
        const std::string other = branch(e, follow, indent + 1);
        if (body.empty()) {  // the `then` side had nothing to say
            out.resize(before);
            out += ind + "if (" + negateCond(cond) + ") {\n" + other + ind + "}\n";
            return NO_BLOCK;
        }
        out += ind + "} else {\n" + other + ind + "}\n";
        return NO_BLOCK;
    }

    void emitLoop(uint32_t b, size_t k, uint32_t follow, int indent, std::string& out) {
        const Node& n = nodes_[b];
        Scope s;
        s.kind = Scope::Loop;
        s.brk = follow;
        s.cont = b;
        s.bodyIndent = indent + 1;

        std::string body, cond, keys;
        const bool isForOf = forOf_.count(b) != 0;
        const bool isForIn = !plainForIn_ && forIn_.count(b);
        // `while (cond)` only when the header is nothing but the test: any other
        // statement in it runs on every iteration and belongs to the body.
        if (k + 1 == entries_[b].size() && n.term == Term::Cond && n.succ[0] != n.succ[1] &&
            (n.succ[0] == follow) != (n.succ[1] == follow) &&
            n.succ[0] != b && n.succ[1] != b && (isForIn || isForOf || statements(n, 0, 1).empty())) {
            if (isForOf)
                keys = forOf_.at(b).text;
            else if (isForIn)
                keys = regName(ctx_, n.ins[0]->operands[0].u32) + " in " +
                       regName(ctx_, n.ins[0]->operands[2].u32);
            cond = conditionText(*n.ins.back(), ctx_);
            if (n.succ[0] == follow) cond = negateCond(cond);
            const uint32_t in = n.succ[0] == follow ? n.succ[1] : n.succ[0];
            scopes_.push_back(s);
            const uint32_t rest = emitThen(merges_[b], b, indent + 1, body,
                [&](uint32_t f, std::string& o) { return jump(in, f, indent + 1, o); });
            emitNode(rest, b, indent + 1, body);
        } else if (isForOf) {
            badForOf_ = b;
            failed_ = true;
            return;
        } else if (isForIn) {
            plainForIn_ = restart_ = true;
            return;
        } else {
            s.allowTail = true;
            scopes_.push_back(s);
            const uint32_t rest = step(b, k + 1, b, indent + 1, body);
            emitNode(rest, b, indent + 1, body);
        }
        s = scopes_.back();
        scopes_.pop_back();

        const std::string ind = indentStr(indent);
        out += ind + (s.label.empty() ? "" : s.label + ": ");
        if (!keys.empty())
            out += "for (" + keys + ") {\n" + body + ind + "}\n";
        else if (!s.tailCond.empty())
            out += "do {\n" + body + ind + "} while (" + s.tailCond + ");\n";
        else
            out += "while (" + (cond.empty() ? "true" : cond) + ") {\n" + body + ind + "}\n";
    }

    void emitTry(const Region& r, uint32_t b, size_t k, uint32_t follow, int indent, std::string& out) {
        const std::string ind = indentStr(indent);
        out += ind + "try {\n";
        const uint32_t rest = step(b, k + 1, follow, indent + 1, out);
        emitNode(rest, follow, indent + 1, out);

        const uint32_t before = emitCount_;
        std::string body;
        emitNode(r.catchId, follow, indent + 1, body);

        // A catch parameter is local to its block. When the register is also used
        // elsewhere, bind another name and assign the register explicitly.
        std::string param = "e";
        const Node& c = nodes_[r.catchId];
        if (!c.ins.empty() && c.ins[0]->mnemonic == "Catch" && !c.ins[0]->operands.empty()) {
            const uint32_t reg = c.ins[0]->operands[0].u32;
            param = regName(ctx_, reg);
            if (usedOutside(reg, before)) {
                body = indentStr(indent + 1) + param + " = caught;\n" + body;
                param = "caught";
            }
        }
        out += ind + "} catch (" + param + ") {\n" + body + ind + "}\n";
    }

    // True if a block that is not among those emitted after the first `before`
    // ones (the catch body just written) mentions the register.
    bool usedOutside(uint32_t reg, uint32_t before) const {
        for (uint32_t b : order_) {
            if (emitted_[b] > before) continue;
            for (const Instruction* i : nodes_[b].ins)
                for (const auto& op : i->operands)
                    if ((op.type == Operand::Type::Reg8 || op.type == Operand::Type::Reg32) &&
                        op.u32 == reg) return true;
        }
        return false;
    }

    // `switch` from a jump table (see isTableSwitch). The discriminant is shown as its
    // register name; there is no value/expression reconstruction for it yet (B40).
    uint32_t emitSwitch(uint32_t b, uint32_t follow, int indent, std::string& out) {
        const Node& n = nodes_[b];
        const Instruction& sw = *n.ins.back();
        const uint32_t dflt = n.succ[0];
        // An unread table (corrupt file) has no labels to write.
        if (sw.switchTargets.empty()) { failed_ = true; return NO_BLOCK; }
        auto caseText = [&](uint32_t i) {
            return i < sw.switchStrings.size() ? jsStringLiteral(sw.switchStrings[i])
                                               : std::to_string(sw.operands[3].u32 + i);
        };

        // Distinct targets in bytecode order, with their values. Table entries that
        // point at the default are range holes: the value has no case of its own.
        std::map<uint32_t, std::vector<uint32_t>> values;
        values[dflt];
        if (n.succ.size() != sw.switchTargets.size() + 1) { failed_ = true; return NO_BLOCK; }
        for (uint32_t i = 1; i < n.succ.size(); i++)
            if (n.succ[i] != dflt) values[n.succ[i]].push_back(i - 1);

        // JS fall-through: a target also reached from the body of exactly one
        // earlier case goes right after that case instead of after the switch.
        std::map<uint32_t, uint32_t> next;
        std::set<uint32_t> chained;
        for (const auto& kv : values) {
            const uint32_t t = kv.first;
            if (!chaining_ || place_[t] != Place::Merge || idom_[t] != b || noChain_.count(t)) continue;
            uint32_t from = NO_BLOCK;
            for (const auto& other : values)
                if (other.first < t && idom_[other.first] == b && !next.count(other.first) &&
                    (place_[other.first] == Place::Inline || chained.count(other.first)) &&
                    std::all_of(nodes_[t].fwdPreds.begin(), nodes_[t].fwdPreds.end(),
                                [&](uint32_t p) { return p == b || dominates(other.first, p); }))
                    from = other.first;
            if (from == NO_BLOCK) continue;
            next[from] = t;
            chained.insert(t);
        }
        std::vector<uint32_t> merges;
        for (uint32_t m : merges_[b]) if (!chained.count(m)) merges.push_back(m);

        return emitThen(merges, follow, indent, out, [&](uint32_t f, std::string& o) {
            const std::string ind = indentStr(indent), lind = indentStr(indent + 1);
            auto labels = [&](uint32_t t) {
                std::string l;
                for (uint32_t v : values[t]) l += lind + "case " + caseText(v) + ":\n";
                if (t == dflt) l += lind + "default:\n";
                return l;
            };
            Scope s;
            s.kind = Scope::Switch;
            s.brk = f;
            scopes_.push_back(s);
            std::string text;
            // Targets that only leave the switch come first, so that no body
            // falls into them.
            std::set<uint32_t> leaving;
            for (const auto& kv : values) {
                std::string exit;
                if (chained.count(kv.first) || !breakOrContinue(kv.first, indent + 2, exit)) continue;
                leaving.insert(kv.first);
                if (kv.first == dflt && exit == indentStr(indent + 2) + "break;\n") continue;
                text += labels(kv.first) + exit;
            }
            for (const auto& kv : values) {
                if (chained.count(kv.first) || leaving.count(kv.first)) continue;
                if (place_[kv.first] != Place::Inline) { failed_ = true; break; }
                for (uint32_t t = kv.first; t != NO_BLOCK;) {
                    const uint32_t to = next.count(t) ? next[t] : NO_BLOCK;
                    Scope fall;
                    fall.kind = Scope::CaseFall;
                    fall.brk = to;
                    scopes_.push_back(fall);
                    text += labels(t);
                    emitNode(t, to, indent + 2, text);
                    scopes_.pop_back();
                    t = to;
                }
            }
            const std::string label = scopes_.back().label;
            scopes_.pop_back();
            o += ind + (label.empty() ? "" : label + ": ") + "switch (" +
                 regName(ctx_, sw.operands[0].u32) + ") {\n" + text + ind + "}\n";
            return NO_BLOCK;
        });
    }

    // ---- Text helpers -------------------------------------------------------

    static bool endsInBranch(const Node& n) {
        return !n.ins.empty() && isBranchMnemonic(n.ins.back()->mnemonic);
    }

    std::string yieldStar(const Instruction& i) const {
        const std::string value = regName(ctx_, i.operands.at(0).u32), source = regName(ctx_, i.operands.at(2).u32);
        if (!resumedWithFlag_) return value + " = yield* " + source + ";";
        return "[" + value + ", " + regName(ctx_, i.operands[1].u32) + "] = yield* " + DELEGATE_WITH_FLAG + "(" + source + ");";
    }

    // The statements of a node minus its last `skip` instructions, with a
    // "// line N" marker when the source line changes.
    std::string statements(const Node& n, int indent, size_t skip) const {
        std::string out;
        const std::string ind = indentStr(indent);
        const SourceLocation* prev = nullptr;
        for (size_t i = 0; i + skip < n.ins.size(); i++) {
            if (dropped_.count(n.ins[i]) || (!plainForIn_ && forInLists_.count(n.ins[i]))) continue;
            std::string line = n.ins[i]->mnemonic == "YieldStar" ? yieldStar(*n.ins[i])
                                                                 : emitExpression(*n.ins[i], ctx_);
            if (line.empty()) continue;
            const SourceLocation* loc = src_.lookup(n.ins[i]->offset);
            if (loc && loc->line && (!prev || loc->line != prev->line)) {
                out += ind + "// line " + std::to_string(loc->line) + "\n";
                prev = loc;
            }
            size_t from = 0;  // more than one line: a nested function
            for (size_t nl; (nl = line.find('\n', from)) != std::string::npos; from = nl + 1)
                out.append(ind).append(line, from, nl + 1 - from);
            out.append(ind).append(line, from).append("\n");
        }
        return out;
    }

    static std::string reindent(const std::string& text) {
        std::string out;
        for (size_t i = 0; i < text.size();) {
            const size_t nl = text.find('\n', i);
            const size_t end = nl == std::string::npos ? text.size() : nl + 1;
            out += "  " + text.substr(i, end - i);
            i = end;
        }
        return out;
    }

    // True when the last statement of `text`, at its top level, never completes.
    static bool endsWithExit(const std::string& text, int indent) {
        if (text.empty()) return false;
        const size_t nl = text.rfind('\n', text.size() - 2);
        const std::string last = text.substr(nl == std::string::npos ? 0 : nl + 1);
        const std::string ind = indentStr(indent);
        for (const char* kw : {"return", "throw ", "break", "continue"})
            if (last.rfind(ind + kw, 0) == 0) return true;
        return false;
    }

    // A generator's implicit end: `LoadConstUndefined u; CompleteGenerator; Ret u`
    // and nothing else. A genuine `return x` is not matched.
    static bool isImplicitGenEnd(const Node& n) {
        if (n.ins.empty() || n.ins.back()->mnemonic != "Ret" || n.ins.back()->operands.empty())
            return false;
        const uint32_t r = n.ins.back()->operands[0].u32;
        bool loadsUndef = false;
        for (size_t i = 0; i + 1 < n.ins.size(); i++) {
            const Instruction& in = *n.ins[i];
            if (in.mnemonic == "CompleteGenerator") continue;
            if (in.mnemonic != "LoadConstUndefined" || in.operands.empty() || in.operands[0].u32 != r)
                return false;
            loadsUndef = true;
        }
        return loadsUndef;
    }

    // Last resort (irreducible CFG, malformed ranges, extreme nesting): every
    // block in bytecode order with its jumps as comments. Unreadable, not wrong.
    std::string rawDump() {
        gaveUp_ = true;
        std::string out;
        for (const auto& n : nodes_) {
            if (n.ins.empty()) continue;
            out += indentStr(1) + "// unstructured region: B" + std::to_string(n.blockId) + "\n" +
                   statements(n, 1, 0);
        }
        return out;
    }

    const CFGData& cfg_;
    const DecompileContext& ctx_;
    const SrcLookup& src_;
    const bool isGenerator_;  // the body starts with StartGenerator (function*)

    std::vector<Node> nodes_;
    uint32_t entry_ = 0;
    std::vector<uint32_t> order_;             // reachable nodes in reverse postorder
    std::vector<uint32_t> rpo_, idom_;        // NO_BLOCK when unreachable
    std::vector<uint32_t> domIn_, domOut_;
    std::vector<Region> regions_;
    std::vector<int> innermost_;              // innermost region holding each node, or -1
    std::vector<int> catchOf_;                // region whose catch starts here, or -1
    std::vector<std::vector<size_t>> entries_;    // regions starting at each node, outermost first
    std::vector<Place> place_;
    std::vector<std::vector<uint32_t>> merges_;   // merge blocks emitted after each node
    bool ok_ = false;

    std::vector<uint32_t> emitted_;  // 1-based emission order, 0 = not emitted yet
    uint32_t emitCount_ = 0;
    std::vector<Scope> scopes_;
    std::set<uint32_t> noChain_;
    std::set<const Instruction*> forInLists_;    // GetPNameList of the loops in forIn_
    std::set<uint32_t> forIn_;                   // headers of loops written as for-in
    std::map<uint32_t, ForOf> forOf_;            // by header
    std::set<const Instruction*> dropped_;       // what the for-of loops do by themselves
    std::set<uint32_t>& notForOf_;               // offsets of headers not to write as for-of
    const BodyKind kind_;
    uint32_t setupYield_ = NO_BLOCK;             // node, see BodyKind
    bool& resumedWithFlag_;                      // each yield gives [value, returning]
    bool flagMissing_ = false;                   // ... and has to, but didn't in this attempt
    std::vector<std::pair<uint32_t, uint32_t>> closedOnReturn_;  // (resume node, iterator register)
    uint32_t badForOf_ = NO_BLOCK;               // the for-of that made the attempt fail
    bool gaveUp_ = false;
    bool plainForIn_ = false;                    // give up on for-in, keep the explicit key list
    bool chaining_ = true, failed_ = false, restart_ = false;
    int labels_ = 0, depth_ = 0;
};

} // namespace

std::string structureCFG(
    const CFGData& cfg,
    const std::vector<ExceptionHandlerInfo>& exceptionHandlers,
    const std::vector<SourceLocation>& srcLocs,
    const DecompileContext& ctx,
    BodyKind kind,
    bool* resumedWithFlag)
{
    if (cfg.blocks.empty()) return "";

    const SrcLookup srcLookup(srcLocs);
    std::set<uint32_t> notForOf;  // every failed attempt adds to it, or sets `flag`
    bool flag = false;
    while (true)
        if (auto out = Structurer(cfg, exceptionHandlers, ctx, srcLookup, kind, notForOf, flag).run()) {
            if (resumedWithFlag) *resumedWithFlag = flag;
            return *out;
        }
}

// =============================================================================
// HBCFile::decompile()
// =============================================================================

namespace {

// Register names: rN by default. A register loaded from a parameter takes the
// parameter's name (`this` / param_N) when the two can be treated as one variable.
std::vector<std::string> buildRegNames(const FunctionInfo& fi, const std::vector<Instruction>& instrs,
                                       bool entryIsLoop, bool readsArguments) {
    uint32_t maxReg = fi.frameSize;
    for (const auto& instr : instrs)
        for (const auto& op : instr.operands)
            if ((op.type == Operand::Type::Reg8 || op.type == Operand::Type::Reg32) &&
                op.u32 + 1 > maxReg)
                maxReg = op.u32 + 1;

    std::vector<std::string> regNames(maxReg);
    for (uint32_t i = 0; i < maxReg; i++) regNames[i] = "r" + std::to_string(i);

    // Hermes reuses registers aggressively, so the name is only safe if:
    //   - no other register already has it;
    //   - the register is never written, or (parameters only, `this = x` is a
    //     SyntaxError) only after a load in the straight-line function prologue.
    // Otherwise writing the register would clobber a parameter that is still to
    // be read. The register then stays rN and the load is an explicit copy.
    std::vector<uint32_t> writes(maxReg, 0);
    for (const auto& instr : instrs)
        for (uint32_t r : writtenRegisters(instr))
            if (r < maxReg) writes[r]++;

    // In sloppy code `arguments` follows assignments to the parameters, which it
    // never does in Hermes: with `arguments` in use no parameter is reassigned.
    const bool usesArguments = readsArguments || std::any_of(instrs.begin(), instrs.end(), [](const Instruction& i) {
        return i.mnemonic.rfind("GetArguments", 0) == 0 || i.mnemonic.rfind("ReifyArguments", 0) == 0 ||
               i.mnemonic.rfind("CreateGenerator", 0) == 0;
    });

    std::set<uint32_t> named;
    std::vector<bool> written(maxReg, false);
    bool prologue = !entryIsLoop && !usesArguments;
    for (const auto& instr : instrs) {
        if (const auto index = loadedParam(instr)) {
            const uint32_t dest = instr.operands[0].u32;
            const bool safe = dest < maxReg &&
                              (writes[dest] <= 1 || (*index > 0 && prologue && !written[dest]));
            if (safe && named.insert(*index).second)
                regNames[dest] = *index == 0 ? "this" : "param_" + std::to_string(*index - 1);
        }
        for (uint32_t r : writtenRegisters(instr))
            if (r < maxReg) written[r] = true;
        if (isBranchMnemonic(instr.mnemonic) || isTableSwitch(instr.mnemonic)) prologue = false;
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

namespace {

// decompile(nested): the function tree under one root, each closure written as a
// function expression where it is created, so that captured variables are shared
// the way they are in the original.
struct NestedScopes {
    static constexpr size_t MAX_FUNCTIONS = 20000;

    NestedScopes(const HBCFile& file, uint32_t root) : self(file) {
        const auto& funcs = self.functions();
        std::vector<uint32_t> work{root};
        if (root < funcs.size()) tree.insert(root);
        for (size_t i = 0; i < work.size() && work[i] < funcs.size(); i++) {
            for (const auto& instr : self.disasm(work[i]))
                if (createsFunction(instr.mnemonic) &&
                    instr.operands.size() > createdFunctionOperand(instr.mnemonic)) {
                    const uint32_t child = instr.operands[createdFunctionOperand(instr.mnemonic)].u32;
                    if (child < funcs.size() && tree.size() < MAX_FUNCTIONS && tree.insert(child).second)
                        work.push_back(child);
                }
            for (const auto& a : self.env_accesses(work[i]))
                if (a.resolved) slots.insert({a.env, a.slot});
        }
        for (const auto& [env, slot] : slots) uses[debugName(env, slot)]++;
    }

    EnvKey actual(EnvKey env) const {
        for (size_t i = standsFor.size(); i-- > 0;)
            if (standsFor[i].first == env) return standsFor[i].second;
        return env;
    }

    // Name of a variable accessed by the function being written.
    std::string access(const EnvKey& env, uint32_t slot) {
        const EnvKey e = actual(env);
        used.insert({e, slot});
        return name(e, slot);
    }

    // One name per variable in the whole tree: the debug name when it is unique.
    std::string name(const EnvKey& env, uint32_t slot) const {
        const std::string f = "f" + std::to_string(env.function);
        const std::string debug = debugName(env, slot);
        if (!debug.empty()) {
            auto it = uses.find(debug);
            return it != uses.end() && it->second > 1
                       ? debug + "_" + f + "_" + std::to_string(slot) : debug;
        }
        return f + (isMain(env) ? "" : "_env" + std::to_string(env.offset)) + "_slot" + std::to_string(slot);
    }

    std::string declaredBy(uint32_t function) const {
        std::string out;
        const EnvKey* last = nullptr;  // `used` is sorted by environment
        bool here = false;
        for (const auto& [env, slot] : used) {
            if (!last || !(*last == env)) here = declaringFunction(env) == function;
            last = &env;
            if (here) out += (out.empty() ? "" : ", ") + name(env, slot);
        }
        return out;
    }

    // Whether to write the closure in place. Not a function that (in a malformed
    // file) contains itself.
    bool inlined(uint32_t child) const {
        return tree.count(child) && active.size() < 100 &&
               std::find(active.begin(), active.end(), child) == active.end();
    }

    const HBCFile& self;
    std::vector<uint32_t> active;  // functions being written, outermost first
    std::vector<std::pair<EnvKey, EnvKey>> standsFor;  // assumed environment, actual one
    std::set<uint32_t> resumedWithFlag;  // generators written that way, see structureCFG
    std::set<EnvKey> unread;             // state of generators that keep it in registers now

private:
    // The function whose call the variables of `env` live as long as.
    uint32_t declaringFunction(EnvKey env) const {
        for (int i = 0; i < 8; i++) {
            const auto holder = self.environment_holder(env);
            if (!holder || !tree.count(holder->function) || unread.count(*holder)) break;
            env = actual(*holder);
        }
        return env.function;
    }

    bool isMain(const EnvKey& env) const {
        const auto envs = self.environments(env.function);
        return !envs.empty() && envs.front().env == env;
    }

    std::string debugName(const EnvKey& env, uint32_t slot) const {
        const auto& funcs = self.functions();
        if (env.function >= funcs.size() || !funcs[env.function].hasDebugInfo || !isMain(env)) return "";
        const auto vars = self.scope_variables(env.function);
        if (slot >= vars.size() || !isValidIdentifier(vars[slot].name)) return "";
        // Must not clash with the names given to registers and parameters.
        const std::string& n = vars[slot].name;
        const bool reserved = n == "arguments" || n == "caught" || n == "e" || n.rfind("param_", 0) == 0 ||
            (n.size() > 1 && n[0] == 'r' && std::all_of(n.begin() + 1, n.end(), [](unsigned char c) {
                 return std::isdigit(c); }));
        return reserved ? "" : n;
    }

    std::set<uint32_t> tree;
    std::set<std::pair<EnvKey, uint32_t>> slots;  // every slot the tree reads or writes
    std::set<std::pair<EnvKey, uint32_t>> used;   // the ones written so far
    std::map<std::string, uint32_t> uses;
};

// `var r0, r1, ...;` for the registers the body mentions.
std::string declareRegisters(const std::vector<Instruction>& instrs,
                             const std::vector<std::string>& regNames, int64_t thisReg) {
    std::set<uint32_t> regs;
    for (const auto& instr : instrs) {
        const std::string& mn = instr.mnemonic;
        if (createsEnvironment(mn) || mn == "GetEnvironment" || mn == "GetParentEnvironment") continue;
        const size_t env = isEnvStore(mn) ? 0 : isEnvLoad(mn) ? 1
                         : createsFunction(mn) ? capturedEnvOperand(mn) : SIZE_MAX;
        for (size_t i = 0; i < instr.operands.size(); i++)
            if (i != env && isRegisterOperand(instr.operands[i])) regs.insert(instr.operands[i].u32);
        const FrameArgs args = frameArgs(instr);
        for (uint32_t i = args.hasThis ? 0 : 1; args.used && i < args.count && i <= thisReg; i++)
            regs.insert(static_cast<uint32_t>(thisReg - i));
    }
    std::string out;
    for (uint32_t r : regs) {
        const std::string name = r < regNames.size() ? regNames[r] : "r" + std::to_string(r);
        if (name == "r" + std::to_string(r)) out += (out.empty() ? "" : ", ") + name;
    }
    return out.empty() ? "" : "  var " + out + ";\n";
}

// True if an environment is created in a block that can run more than once.
bool createsScopeInLoop(const CFGData& cfg) {
    return std::any_of(cfg.blocks.begin(), cfg.blocks.end(), [&](const BasicBlock& bb) {
        return std::any_of(bb.instructions.begin(), bb.instructions.end(),
                           [](const Instruction& i) { return createsEnvironment(i.mnemonic); }) &&
               canRepeat(cfg, bb.id);
    });
}

// Whether an arrow function would find another `this`, `arguments` or `new.target`.
bool usesOwnThis(const std::vector<Instruction>& instrs) {
    return std::any_of(instrs.begin(), instrs.end(), [](const Instruction& i) {
        const std::string& mn = i.mnemonic;
        return loadedParam(i) == std::optional<uint32_t>(0) || mn.rfind("LoadThis", 0) == 0 ||
               mn.find("Arguments") != std::string::npos || mn == "GetNewTarget" ||
               (isClosureOrGenerator(mn) && !isClosureCreation(mn));  // passes both on
    });
}

bool mentions(const std::string& code, const std::string& name) {
    auto inName = [&](size_t i) {
        return i < code.size() && (isAsciiLetter(code[i]) || isAsciiDigit(code[i]) || code[i] == '_' || code[i] == '$');
    };
    for (size_t i = code.find(name); i != std::string::npos; i = code.find(name, i + 1))
        if (!(i > 0 && inName(i - 1)) && !inName(i + name.size())) return true;
    return false;
}

// A closure with the `name` of the original, and which `new` refuses if it did
// there (arrows and methods). `rest`: from the parameters on.
std::string functionExpression(const FunctionInfo& fi, const std::string& params, const std::string& rest,
                               const std::string& body, bool ownThis, const std::string& keyword = "function") {
    // `new` refuses an async function by itself.
    const bool constructs = !fi.prohibitConstruct || keyword != "function";
    const std::string arrow = "(" + params + ") => " + rest.substr(params.size() + 3);
    if (fi.name.empty() || fi.name.rfind("anonymous_func_", 0) == 0) {
        // Not a plain `r1 = function...`, which would be named "r1".
        if (constructs) return "(0, " + keyword + rest + ")";
        if (!ownThis) return "(0, " + arrow + ")";
        return "({\"\"" + rest + "})[\"\"]";
    }
    // The name of a function expression is a variable of its body: only if that
    // hides nothing.
    if (constructs && isValidIdentifier(fi.name) && fi.name != "eval" && fi.name != "arguments" &&
        !mentions(body, fi.name)) return keyword + " " + fi.name + rest;
    std::string key = isIdentifierName(fi.name) ? fi.name : jsStringLiteral(fi.name);
    if ((constructs || !ownThis) && fi.name == "__proto__") key = "[\"__proto__\"]";
    const std::string value = constructs ? ": " + keyword + rest : ownThis ? rest : ": " + arrow;
    return "({" + key + value + "})" + propAccess("", fi.name);
}

// The class with this constructor. `rest`: from its parameters on.
std::string classExpression(const FunctionInfo& fi, const std::string& heritage, const std::string& rest,
                            const std::string& body) {
    std::string constructor = "\n  constructor";
    for (char c : rest) { constructor += c; if (c == '\n') constructor += "  "; }
    const std::string text = heritage + " {" + constructor + "\n}";
    if (fi.name.empty() || fi.name.rfind("anonymous_func_", 0) == 0) return "(0, class" + text + ")";
    // Class code is strict, where more names are reserved.
    static const std::unordered_set<std::string> RESERVED = {
        "eval", "arguments", "let", "static", "yield", "await", "implements", "interface", "package",
        "private", "protected", "public"};
    if (isValidIdentifier(fi.name) && !RESERVED.count(fi.name) && !mentions(body, fi.name))
        return "class " + fi.name + text;
    const std::string key = fi.name == "__proto__" ? "[\"__proto__\"]"
                          : isIdentifierName(fi.name) ? fi.name : jsStringLiteral(fi.name);
    return "({" + key + ": class" + text + "})" + propAccess("", fi.name);
}

// Marks the object a base class constructor starts by making as `this`.
void annotateThis(const CFGData& cfg, const std::vector<std::string>& strings,
                  std::unordered_map<uint32_t, InstrAnnot>& annots) {
    if (cfg.entryId >= cfg.blocks.size()) return;
    std::map<uint32_t, int> held;  // 1: new.target, 2: its prototype
    for (const auto& i : cfg.blocks[cfg.entryId].instructions) {
        const auto& ops = i.operands;
        auto of = [&](size_t k) { auto it = held.find(ops[k].u32); return it == held.end() ? 0 : it->second; };
        int now = 0;
        if (i.mnemonic == "GetNewTarget") now = 1;
        else if (i.mnemonic.rfind("Mov", 0) == 0 && ops.size() >= 2) now = of(1);
        else if (isGetById(i.mnemonic) && ops.size() >= 4 && of(1) == 1 && ops[3].u32 < strings.size() &&
                 strings[ops[3].u32] == "prototype") now = 2;
        else if (i.mnemonic == "NewObjectWithParent" && ops.size() >= 2) {
            if (of(1) == 2) annots[i.offset].isThis = true;
            return;
        }
        for (uint32_t r : writtenRegisters(i)) held[r] = 0;
        if (now) held[ops[0].u32] = now;
    }
}

// Hermes compiles a generator to two functions and an async function to three:
//     function: async only: return spawnAsync(shell, this, arguments)
//     shell:    makes the generator object; also runs it up to its first yield when
//               the parameters have default values
//     body:     what the source has, with a yield for each await
// At -O0 the first ones also fill variables, functions included, that nobody reads.
struct LoweredParts {
    uint32_t function = 0, shell = 0, body = 0;
    bool async = false, setupYield = false;
};

std::optional<LoweredParts> loweredParts(const HBCFile& self, uint32_t functionIndex) {
    const auto& funcs = self.functions();
    const FormatVersion* format = formatForVersion(self.version());
    static const char* const BOOKKEEPING[] = {
        "CreateEnvironment", "CreateFunctionEnvironment", "GetEnvironment", "GetParentEnvironment", "Mov",
        "LoadConst", "LoadParam", "LoadThisNS", "CoerceThisNS", "GetNewTarget", "ReifyArguments",
        "CreateArguments", "Store", "Ret"};
    struct Contents {
        std::optional<uint32_t> child;  // the next of the parts
        bool isBody = false;            // ... is the last
        bool spawns = false;
        size_t calls = 0, reads = 0;
    };
    // nullopt if `f` does anything else.
    auto contents = [&](uint32_t f) -> std::optional<Contents> {
        Contents c;
        if (f >= funcs.size() || !funcs[f].exceptionHandlers.empty()) return std::nullopt;
        for (const auto& i : self.disasm(f)) {
            const std::string& mn = i.mnemonic;
            if (isClosureOrGenerator(mn) && i.operands.size() >= 3) {
                const uint32_t made = i.operands[2].u32;
                const bool isBody = !isClosureCreation(mn);
                if (isBody || (made < funcs.size() && funcs[made].name.rfind("?anon_0_", 0) == 0)) {
                    if (c.child) return std::nullopt;
                    c.child = made;
                    c.isBody = isBody;
                }
            } else if (mn == "GetBuiltinClosure" && i.operands.size() >= 2) {
                const char* name = format->builtinName(i.operands[1].u32);
                if (!name || std::string(name) != "HermesBuiltin.spawnAsync") return std::nullopt;
                c.spawns = true;
            } else if (mn.rfind("CallBuiltin", 0) == 0) {
                if (!isRestArgsCopy(i, format)) return std::nullopt;
            } else if (mn.rfind("Call", 0) == 0) {
                c.calls++;
            } else if (mn.rfind("GetById", 0) == 0) {
                c.reads++;
            } else if (std::none_of(std::begin(BOOKKEEPING), std::end(BOOKKEEPING),
                                    [&](const char* p) { return mn.rfind(p, 0) == 0; })) {
                return std::nullopt;
            }
        }
        if (!c.child) return std::nullopt;
        return c;
    };
    LoweredParts parts;
    parts.function = parts.shell = functionIndex;
    auto shell = contents(functionIndex);
    if (!shell) return std::nullopt;
    if (shell->spawns) {
        if (shell->isBody || shell->calls != 1 || shell->reads) return std::nullopt;
        parts.async = true;
        parts.shell = *shell->child;
        shell = contents(parts.shell);
    }
    if (!shell || !shell->isBody || shell->spawns || shell->calls != shell->reads) return std::nullopt;
    if (shell->calls > 1) return std::nullopt;
    parts.setupYield = shell->calls == 1;
    parts.body = *shell->child;
    if (parts.body >= funcs.size()) return std::nullopt;
    const auto code = self.disasm(parts.body);
    if (code.empty() || (code.front().mnemonic != "StartGenerator" && !rebuildStepGenerator(self, parts.body)))
        return std::nullopt;
    // The body computes the default values of the parameters: in a `function*` that
    // would be at the first next(), not at the call.
    if (!parts.async && parts.setupYield) return std::nullopt;
    return parts;
}

// `creationVisible`: false for a function that no code can see, only its calls.
// `lowered`: `functionIndex` is the body of this generator or async function.
// `heritage`: it is the constructor of a class, which extends this ("" if none).
// Returns "" if it can't be written as one function.
std::string decompileFunction(const HBCFile& self, uint32_t functionIndex, NestedScopes* nest,
                              bool creationVisible = true, const LoweredParts* lowered = nullptr,
                              const std::string* heritage = nullptr);

} // namespace

std::string HBCFile::decompile(uint32_t functionIndex, bool nested) const {
    std::string code;
    if (nested) {
        NestedScopes scopes(*this, functionIndex);
        code = decompileFunction(*this, functionIndex, &scopes);
    } else {
        code = decompileFunction(*this, functionIndex, nullptr);
    }
    std::replace(code.begin(), code.end(), KEPT_NEWLINE, '\n');
    return code;
}

namespace {

std::string decompileFunction(const HBCFile& self, uint32_t functionIndex, NestedScopes* nest,
                              bool creationVisible, const LoweredParts* lowered, const std::string* heritage) {
    const bool isInner = nest && !nest->active.empty();  // written as a function expression
    const auto& funcs = self.functions();
    if (functionIndex >= funcs.size()) {
        throw std::out_of_range(
            "decompile: function index " + std::to_string(functionIndex) +
            " out of range (functionCount=" + std::to_string(funcs.size()) + ")");
    }

    if (!lowered)
        if (const auto parts = loweredParts(self, functionIndex);
            parts && !(funcs[functionIndex].hasPreservedSource && !funcs[functionIndex].sourceIsHidden && !isInner)) {
            std::string code = decompileFunction(self, parts->body, nest, creationVisible, &*parts);
            // Not if something does read a variable of the functions left out.
            if (!code.empty() &&
                (!nest || (nest->declaredBy(parts->function).empty() && nest->declaredBy(parts->shell).empty())))
                return code;
        }
    const FunctionInfo& fi = funcs[functionIndex];
    const uint32_t shownIndex = lowered ? lowered->function : functionIndex;
    const FunctionInfo& shown = funcs[shownIndex];  // the one the code outside knows

    // "show source" directive (see Function Source Table): Hermes kept the
    // function's original source, which beats any decompilation.
    if (fi.hasPreservedSource && !fi.sourceIsHidden && !isInner) {
        std::ostringstream out;
        out << "// func[" << functionIndex << "] " << commentText(fi.name)
            << " \xe2\x80\x94 ORIGINAL SOURCE, NOT decompiled\n";
        out << "// Recovered verbatim from Hermes' Function Source Table "
               "(\"show source\" directive) \xe2\x80\x94 comments and formatting are the author's.\n";
        out << fi.preservedSource << "\n";
        return out.str();
    }

    const auto original = self.disasm(functionIndex);
    // The body of a generator on v98+: from here on as on v94-96.
    auto step = rebuildStepGenerator(self, functionIndex);
    if (!step) step = foldYieldStars(self, functionIndex);
    const auto& instrs = step ? step->instrs : original;
    // Generator resume edges (SaveGenerator block -> its resume point) let the
    // structurer reconstruct `function*`/`yield` (B23); a non-generator has no
    // SaveGenerator, so this adds no edges there.
    const auto cfgData = step ? step->cfg
                              : buildCFG(instrs, fi.bytecodeSizeInBytes, self.version(),
                                         fi.exceptionHandlers, /*generatorResume=*/true);
    const auto& handlers = step ? step->handlers : fi.exceptionHandlers;
    // What the analyses below see of them: they compare instructions of one block,
    // and a rebuilt block is never cut by a `try`.
    const auto& handlersAt = step ? std::vector<ExceptionHandlerInfo>{} : fi.exceptionHandlers;

    const FormatVersion* format = formatForVersion(self.version());
    const int64_t extra = format->callerExtraRegisters();
    const int64_t thisReg = static_cast<int64_t>(fi.frameSize) - extra - 1;  // < 0: makes no calls
    const uint32_t headerParams = shown.paramCount > 0 ? shown.paramCount - 1 : 0;  // paramCount includes `this`

    std::unordered_map<uint32_t, InstrAnnot> annots;
    annotateBuiltinArgs(cfgData, thisReg, format, annots);
    const std::optional<uint32_t> rest = restParameter(cfgData, headerParams, format, annots);
    // Without a rest parameter, copyRestArgs is written on top of `arguments`,
    // as is applyArguments.
    const bool copiesArguments = std::any_of(instrs.begin(), instrs.end(), [&](const Instruction& i) {
        return (!rest && isRestArgsCopy(i, format)) ||
               calledBuiltin(i, format) == "HermesBuiltin.applyArguments";
    });

    auto regNames = buildRegNames(fi, instrs, !cfgData.blocks.empty() &&
                                              cfgData.blocks[cfgData.entryId].isLoopHeader, copiesArguments);

    // A Metro factory's parameters are (global, require, importDefault,
    // importAll, module, exports, dependencyMap).
    bool isFactory = false;
    for (const auto& mod : self.recover_modules())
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
        for (const auto& v : self.scope_variables(functionIndex)) envSlotNames.push_back(v.name);

    int64_t ownEnvReg = -1;
    for (const auto& instr : instrs) {
        if (instr.mnemonic == "CreateEnvironment" && !instr.operands.empty()) {
            ownEnvReg = instr.operands[0].u32;
            break;
        }
    }

    // ---- Analysis annotations (value_flow, env_accesses, resolved_calls) ----
    {
        std::map<uint32_t, bool> esModule;
        auto isES = [&](uint32_t m) {
            auto it = esModule.find(m);
            if (it == esModule.end()) it = esModule.emplace(m, self.module_exports(m).esModule).first;
            return it->second;
        };
        using K = AbstractValue::Kind;
        // Name of a value that is an entity worth naming; "" for constants,
        // object literals and anything unknown (the register stays rN).
        // It may have been an unpaired surrogate (see HBCFile::strings_wtf8).
        auto inexact = [](const std::string& name) { return name.find("\xEF\xBF\xBD") != std::string::npos; };
        std::function<std::string(const AbstractValue&)> render = [&](const AbstractValue& v) -> std::string {
            switch (v.kind) {
                case K::FactoryParam:  return v.index < 8 ? kFactoryParamNames[v.index] : "";
                case K::GlobalObject:  return "globalThis";
                case K::Global:        return isValidIdentifier(v.name) ? v.name : "";
                case K::Closure:       return nest ? "" : functionRefName(funcs, v.index);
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
                    return b.empty() || inexact(v.name) ? "" : propAccess(b, v.name);
                }
                default: return "";
            }
        };

        std::unordered_map<uint32_t, EnvAccess> envAt;
        for (const auto& a : self.env_accesses(functionIndex)) envAt[a.offset] = a;
        std::map<uint32_t, std::vector<std::string>> debugNames;  // owner -> scope variables
        auto slotName = [&](const EnvAccess& a) -> std::string {
            if (!a.resolved) return "";
            if (nest) return nest->access(a.env, a.slot);
            const auto envs = self.environments(a.env.function);
            if (!envs.empty() && envs.front().env.offset != a.env.offset)  // not the main scope
                return "f" + std::to_string(a.env.function) + "_env" + std::to_string(a.env.offset) +
                       "_slot" + std::to_string(a.slot);
            if (a.env.function == functionIndex) {
                if (a.slot < envSlotNames.size() && isValidIdentifier(envSlotNames[a.slot]))
                    return envSlotNames[a.slot];
                return "envSlot_" + std::to_string(a.slot);
            }
            auto it = debugNames.find(a.env.function);
            if (it == debugNames.end()) {
                std::vector<std::string> names;
                if (a.env.function < funcs.size() && funcs[a.env.function].hasDebugInfo)
                    for (const auto& sv : self.scope_variables(a.env.function)) names.push_back(sv.name);
                it = debugNames.emplace(a.env.function, std::move(names)).first;
            }
            if (a.slot < it->second.size() && isValidIdentifier(it->second[a.slot]))
                return it->second[a.slot];
            return "f" + std::to_string(a.env.function) + "_slot" + std::to_string(a.slot);
        };

        std::unordered_map<uint32_t, const Instruction*> instrAt;
        for (const auto& i : original) instrAt[i.offset] = &i;
        const auto values = self.value_flow(functionIndex);
        for (const auto& iv : values) {
            auto ii = instrAt.find(iv.offset);
            if (ii == instrAt.end()) continue;
            const Instruction& instr = *ii->second;
            InstrAnnot& an = annots[iv.offset];
            const auto written = writtenRegisters(instr);
            const bool writesOp0 = !written.empty() && !instr.operands.empty() &&
                                   isRegisterOperand(instr.operands[0]) &&
                                   written.front() == instr.operands[0].u32;
            an.operandNames.resize(iv.operands.size());
            for (size_t k = 0; k < iv.operands.size(); ++k)
                if (iv.operands[k] && !(k == 0 && writesOp0))
                    an.operandNames[k] = render(*iv.operands[k]);
            const std::string& mn = instr.mnemonic;
            if ((isAccessorDefinition(mn) || mn == "ToPropertyKey") && iv.operands.size() >= 2 &&
                iv.operands[1] && iv.operands[1]->kind == K::String &&
                !inexact(iv.operands[1]->name))
                an.operandNames[1] = jsStringLiteral(iv.operands[1]->name);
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
        }
        annotateObjectLiterals(self, cfgData, annots);
        annotateTemplates(cfgData, thisReg, format, annots);
        // The fields of a class are defined on an object made elsewhere.
        const std::string& own = fi.name;
        const bool definesFields = heritage || own.rfind("<instance_members_initializer:", 0) == 0 ||
            own.rfind("<static_elements_initializer:", 0) == 0 ||
            std::any_of(original.begin(), original.end(), [](const Instruction& i) { return isClassCreation(i.mnemonic); });
        annotateAccessors(cfgData, values, self.strings(), thisReg, format, definesFields, annots);
        annotateSpreads(self, cfgData, thisReg, handlersAt, annots);
        annotateCalls(cfgData, thisReg, handlersAt, annots);
        if (heritage) {
            if (heritage->empty()) annotateThis(cfgData, self.strings(), annots);
            annotateConstructor(cfgData, thisReg, format, annots);
        }
        // The body of a v98+ generator that could be rebuilt takes its parameters
        // from the call: nothing reads the ones copied for it.
        std::set<EnvKey> unread;
        if (step)
            if (const auto env = stepGeneratorState(self, functionIndex)) unread.insert(*env);
        for (const auto& i : original)
            if (isClosureOrGenerator(i.mnemonic) && !isClosureCreation(i.mnemonic) && i.operands.size() >= 3 &&
                rebuildStepGenerator(self, i.operands[2].u32))
                if (const auto env = stepGeneratorState(self, i.operands[2].u32)) unread.insert(*env);
        if (nest) nest->unread.insert(unread.begin(), unread.end());
        for (const auto& [off, a] : envAt) {
            if (a.resolved && unread.count(a.env)) annots[off].drop = true;
            else annots[off].slotName = slotName(a);
        }
        for (const auto& rc : self.resolved_calls(functionIndex))
            if (rc.via == ResolvedCall::Via::Export) {
                auto& an = annots[rc.offset];
                const std::string target = "-> func[" + std::to_string(rc.callee) + "] " + commentText(funcs[rc.callee].name);
                an.comment = an.comment.empty() ? target : an.comment + ", " + target;
            }
    }

    // Calls the value analysis already names as base.m(...) keep that form.
    for (auto& [off, an] : annots)
        if (an.methodCall) an.methodId.reset();

    std::vector<std::string> paramNames;
    // A function can read more parameters than its header counts (the step
    // function of a v98+ generator does).
    uint32_t jsParams = rest ? *rest + 1 : headerParams;
    for (const auto& instr : instrs)
        if (const auto index = loadedParam(instr)) jsParams = std::max(jsParams, std::min(*index, 255u));
    for (uint32_t i = 0; i < jsParams; i++) paramNames.push_back(paramName(i));

    DecompileContext ctx{regNames, funcs, self.strings_wtf8(), envSlotNames, ownEnvReg,
                         self.array_buffer(), self.obj_key_buffer(), self.obj_value_buffer(), self.bigints(), &annots,
                         &paramNames, thisReg, format, {}};
    ctx.inDerivedConstructor = heritage && !heritage->empty();
    if (nest) ctx.resumedWithFlag = [&](uint32_t f) { return nest->resumedWithFlag.count(f) != 0; };
    if (nest)
        ctx.closureText = [&](const Instruction& at, uint32_t child) -> std::string {
            if (!nest->inlined(child)) return "";
            // The analysis knows one creation site per function: at any other
            // one, the environment it assumes stands for the one captured here.
            const auto assumed = self.captured_environment(child);
            const auto actual = self.closure_environment(functionIndex, at.offset);
            const bool differs = assumed && actual && !(*assumed == *actual);
            if (differs) nest->standsFor.push_back({*assumed, nest->actual(*actual)});
            // The body of a generator is only ever called by the generator object.
            std::string heritage;
            if (at.mnemonic.rfind("CreateDerivedClass", 0) == 0) heritage = " extends " + regName(ctx, at.operands[3].u32);
            const bool isClass = isClassCreation(at.mnemonic);
            std::string text = decompileFunction(self, child, nest, isClass || isClosureCreation(at.mnemonic), nullptr,
                                                 isClass ? &heritage : nullptr);
            if (differs) nest->standsFor.pop_back();
            return text;
        };

    std::vector<SourceLocation> srcLocs;
    if (fi.hasDebugInfo) srcLocs = self.source_locations(functionIndex);
    // The instructions made by rebuildStepGenerator are past the end: no line.
    if (!srcLocs.empty()) { srcLocs.push_back({}); srcLocs.back().address = fi.bytecodeSizeInBytes; }

    // Declare the scope variables, or `count = ...;` would assign to an
    // undeclared identifier (ReferenceError in strict mode).
    std::string body;
    std::string declared;
    for (const auto& name : envSlotNames) {
        if (!isValidIdentifier(name)) continue;
        if (!declared.empty()) declared += ", ";
        declared += name;
    }
    // A generator inner function starts its body with StartGenerator; this drives
    // both the `function*` keyword and the yield/resume reconstruction.
    const bool isGenerator =
        cfgData.entryId < cfgData.blocks.size() &&
        !cfgData.blocks[cfgData.entryId].instructions.empty() &&
        cfgData.blocks[cfgData.entryId].instructions[0].mnemonic == "StartGenerator";

    if (nest) nest->active.push_back(functionIndex);
    bool resumedWithFlag = false;
    const std::string code =
        structureCFG(cfgData, handlers, srcLocs, ctx,
                     {isGenerator, lowered && lowered->async, lowered && lowered->setupYield}, &resumedWithFlag);
    if (lowered && resumedWithFlag) {
        if (nest) nest->active.pop_back();
        return "";
    }
    if (nest) nest->active.pop_back();
    if (nest && resumedWithFlag) nest->resumedWithFlag.insert(functionIndex);

    const std::string keyword = lowered && lowered->async ? "async function" : isGenerator ? "function*" : "function";
    std::string params;
    bool simpleParams = true;
    for (uint32_t i = 0; i < jsParams; i++) {
        if (i > 0) params += ", ";
        if (rest && i == *rest) {
            params += "..." + paramName(i);
            simpleParams = false;
        } else if (i >= headerParams && creationVisible && (nest || rest)) {
            // A parameter from the first default value on: not counted in `length`.
            // The body computes the actual default.
            params += paramName(i) + " = undefined";
            simpleParams = false;
        } else {
            params += paramName(i);
        }
    }

    // "use strict" is a SyntaxError in a function with such parameters: it goes
    // in one around it.
    std::string strictOpen, strictClose;
    if (nest) {
        const bool strictParent = isInner && funcs[nest->active.back()].isStrictMode;
        if (fi.isStrictMode && !strictParent && !heritage) {
            if (simpleParams) body += "  \"use strict\";\n";
            else { strictOpen = "(function() { \"use strict\"; return "; strictClose = "; })()"; }
        }
        declared = nest->declaredBy(functionIndex);
        body += declareRegisters(instrs, regNames, thisReg);
        if (createsScopeInLoop(cfgData))
            body += "  // note: a captured scope is created once per iteration, shown here as shared\n";
    }
    if (!declared.empty()) body += "  let " + declared + ";\n";
    if (resumedWithFlag)
        body += "  // each yield gives [value, returning]: returning is true on .return(value)\n";
    body += code;

    if (isInner) {
        const std::string rest = "(" + params + ") {  // func[" + std::to_string(shownIndex) + "] " +
                                 commentText(shown.name) + (lowered ? ", body in func[" + std::to_string(functionIndex) + "]" : "") +
                                 "\n" + body + "}";
        if (heritage) return classExpression(fi, *heritage, rest, body);
        if (lowered) return strictOpen + functionExpression(shown, params, rest, body, true, keyword) + strictClose;
        if (isGenerator || !creationVisible)
            return strictOpen + keyword + rest + strictClose;
        return strictOpen + functionExpression(fi, params, rest, body, usesOwnThis(instrs) || copiesArguments) +
               strictClose;
    }

    // CallDirect is rare in RN: user functions are mostly closures (CreateClosure*).
    const bool calledDirectly = self.called_directly(shownIndex);

    int32_t moduleId = -1;
    for (const auto& mod : self.recover_modules())
        if (mod.functionIndex == shownIndex) { moduleId = static_cast<int32_t>(mod.moduleId); break; }

    const std::string name = headerName(shown, shownIndex);

    std::ostringstream out;
    out << "// func[" << shownIndex << "] " << commentText(shown.name) << " \xe2\x80\x94 decompiled by hermit\n";
    if (lowered) out << (lowered->async ? "// async function" : "// generator") << ", body in func[" << functionIndex << "]\n";
    out << "// paramCount = " << shown.paramCount << " (this + " << jsParams
        << (jsParams == 1 ? " param" : " params") << "), JS params = " << jsParams << "\n";
    if (moduleId >= 0) out << "// module #" << moduleId << "\n";

    if (calledDirectly && strictOpen.empty())
        out << keyword << " " << name << "(" << params << ") {\n";
    else
        out << "const " << name << " = " << strictOpen << keyword << "(" << params << ") {\n";
    out << body;
    out << "}" << strictClose << "\n";

    return out.str();
}

} // namespace

} // namespace hbc
