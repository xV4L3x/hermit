// Decompiler: one instruction as JavaScript statements.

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
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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

using js::NodePtr;

// `yield*` in such a generator: gives [value, returning] too. Otherwise what the
// VM does for it.
const char* const DELEGATE_WITH_FLAG =
    "function*(source) { const it = source[Symbol.iterator](); "
    "const check = (r, m) => { if (Object(r) !== r) throw new TypeError(m + \" an object\"); return r; }; "
    "check(it, \"iterator is not\"); const next = it.next; let v, returning = false, r = next.call(it, v); "
    "check(r, \"iterator.next() did not return\"); for (;;) { if (r.done) return [r.value, returning]; "
    "try { [v, returning] = yield r.value; } catch (e) { const thrown = it.throw; if (thrown == null) { "
    "const ret = it.return; if (ret != null) check(ret.call(it), \"iterator.return() did not return\"); "
    "throw new TypeError(\"yield* delegate must have a .throw() method\"); } "
    "returning = false; r = check(thrown.call(it, e), \"iterator.throw() did not return\"); continue; } "
    "if (returning) { const ret = it.return; if (ret == null) return [v, true]; "
    "r = check(ret.call(it, v), \"iterator.return() did not return\"); } "
    "else r = check(next.call(it, v), \"iterator.next() did not return\"); } }";

const char* const SPREAD_INTO = "[...%2].reduce((i, v) => (%1[i] = v, i + 1), %1.length = %3)";

// Makes a generator whose yields give [value, returning] behave as usual from
// outside. Suspended at a yield, .return() resumes it, so that its `finally` runs;
// in any other state the native method does.
static const char* const DRIVE_WITH_FLAG =
    "(g) => { let paused = false, busy = false; const {next, throw: thrown, return: ret} = g; "
    "const run = (f, v) => { if (busy) return f.call(g, v); busy = true; paused = false; "
    "try { const r = f.call(g, v); paused = !r.done; return r; } finally { busy = false; } }; "
    "return Object.defineProperties(g, {next: {value: (v) => run(next, [v, false])}, "
    "throw: {value: (v) => run(thrown, v)}, "
    "return: {value: (v) => paused ? run(next, [v, true]) : run(ret, v)}}); }";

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

// SerializedLiteral (SLP) decoding of the array/object literal buffers is in util/slp.h.
namespace {

// nullopt on a truncated or malformed buffer: the caller falls back to an
// untyped placeholder instead of failing.
std::optional<std::vector<NodePtr>> decodeSLPElements(
    const std::string& buf, uint32_t start, uint32_t count, const DecompileContext& ctx)
{
    auto elems = decodeSLP(buf, start, count, ctx.format && ctx.format->literalTag6IsUndefined());
    if (!elems) return std::nullopt;

    std::vector<NodePtr> out;
    out.reserve(elems->size());
    for (const SLPElement& e : *elems) {
        switch (e.tag) {
            case SLPTag::Null:    out.push_back(js::literal("null"));  break;
            case SLPTag::Undefined: out.push_back(js::undefined()); break;
            case SLPTag::True:    out.push_back(js::literal("true"));  break;
            case SLPTag::False:   out.push_back(js::literal("false")); break;
            case SLPTag::Number:  out.push_back(js::literal(formatDouble(e.number))); break;
            case SLPTag::Integer: out.push_back(js::literal(std::to_string(e.integer))); break;
            case SLPTag::LongString: case SLPTag::ShortString: case SLPTag::ByteString:
                out.push_back(js::literal(jsStringLiteral(strAt(ctx, e.stringIndex))));
                break;
        }
    }
    return out;
}

// The elements of an array literal.
std::optional<std::vector<NodePtr>> arrayLiteral(const Instruction& instr, const DecompileContext& ctx) {
    return decodeSLPElements(ctx.arrayBuffer, instr.operands[3].u32, instr.operands[2].u32, ctx);
}

// The properties of an object literal.
std::optional<std::vector<NodePtr>> objectLiteral(const LiteralRef& at, const DecompileContext& ctx) {
    auto keys = decodeSLPElements(ctx.objKeyBuffer, at.keys, at.count, ctx);
    auto vals = decodeSLPElements(ctx.objValueBuffer, at.values, at.count, ctx);
    if (!keys || !vals || keys->size() != vals->size()) return std::nullopt;
    std::vector<NodePtr> out;
    out.reserve(keys->size());
    for (size_t i = 0; i < keys->size(); i++) {
        // Decoded keys are a quoted string or a bare integer: both valid as `key: value`.
        // Plain `"__proto__": v` would set the prototype.
        const bool computed = (*keys)[i]->text == "\"__proto__\"";
        out.push_back(js::property(std::move((*keys)[i]), std::move((*vals)[i]), computed));
    }
    return out;
}

// What one instruction does, all on one line.
struct Statements {
    std::vector<NodePtr> nodes;
    std::string          comment;  // at the end of the line, with its `//`
};

// Writes one instruction.
class Writer {
public:
    Writer(const Instruction& instr, const DecompileContext& ctx)
        : instr_(instr), op_(instr.operands), mn_(instr.mnemonic), ctx_(ctx) {
        if (!ctx.annots) return;
        auto it = ctx.annots->find(instr.offset);
        if (it != ctx.annots->end()) annot_ = &it->second;
    }

    Statements write();

private:
    // The register in an operand. A source one holding a named value is printed as
    // that name.
    NodePtr reg(size_t i) const {
        if (annot_ && i < annot_->operandNames.size() && !annot_->operandNames[i].empty())
            return js::reg(op_[i].u32, annot_->operandNames[i]);
        return plain(op_[i].u32);
    }
    NodePtr plain(uint32_t r) const { return js::reg(r, regName(ctx_, r)); }
    NodePtr string(uint32_t id) const { return js::literal(jsStringLiteral(strAt(ctx_, id))); }
    static NodePtr number(uint32_t n) { return js::literal(std::to_string(n)); }
    std::string paramText(uint32_t jsIndex) const {
        return ctx_.paramNames && jsIndex < ctx_.paramNames->size() ? (*ctx_.paramNames)[jsIndex]
                                                                    : "param_" + std::to_string(jsIndex);
    }

    template <typename... Nodes>
    static Statements statements(Nodes&&... nodes) { return {js::list(std::forward<Nodes>(nodes)...), ""}; }
    // `value;`, `target = value;` and `rD = value;`
    static Statements does(NodePtr value) { return statements(js::expression(std::move(value))); }
    static NodePtr store(NodePtr target, NodePtr value) {
        return js::expression(js::assign(std::move(target), std::move(value)));
    }
    static Statements put(NodePtr target, NodePtr value) { return statements(store(std::move(target), std::move(value))); }
    static Statements define(NodePtr target, NodePtr value) {
        Statements out = put(std::move(target), std::move(value));
        out.nodes[0]->kids[0]->number = js::DEFINES;
        return out;
    }
    Statements set(NodePtr value) const { return put(reg(0), std::move(value)); }
    Statements setRaw(const char* code, std::vector<NodePtr> kids) const { return set(js::raw(code, std::move(kids))); }
    static NodePtr error(const char* type, std::string message) {
        return js::throwStatement(js::construct(js::name(type), js::list(js::literal(jsStringLiteral(message)))));
    }
    // a = b = ... = value
    NodePtr storeInAll(const std::vector<uint32_t>& regs, NodePtr value) const {
        for (size_t i = regs.size(); i-- > 0;) value = js::assign(plain(regs[i]), std::move(value));
        return js::expression(std::move(value));
    }
    std::vector<NodePtr> list(const ListText& l) const;

    std::optional<Statements> operators() const;
    std::optional<Statements> constants() const;
    std::optional<Statements> literals() const;
    std::optional<Statements> properties() const;
    std::optional<Statements> classes() const;
    NodePtr call(NodePtr callee, std::vector<NodePtr> args) const;
    std::optional<Statements> calls() const;
    std::optional<Statements> spreadBuiltin(const std::string& builtin, std::vector<NodePtr>& args) const;
    std::optional<Statements> closures() const;
    std::optional<Statements> iteration() const;
    std::optional<Statements> variables() const;
    NodePtr unknown() const;

    const Instruction&          instr_;
    const std::vector<Operand>& op_;
    const std::string&          mn_;
    const DecompileContext&     ctx_;
    const InstrAnnot*           annot_ = nullptr;
};

// `a, b, ...c`: the elements of an array literal, or the arguments of a call.
std::vector<NodePtr> Writer::list(const ListText& l) const {
    std::vector<NodePtr> out;
    if (l.literal)
        if (auto elements = arrayLiteral(*l.literal, ctx_)) out = std::move(*elements);
    for (uint32_t r : l.regs) out.push_back(plain(r));
    out.push_back(js::spread(plain(l.spread)));
    return out;
}

// The VM helpers behind spread, object rest and `__proto__: v`, which JS can't
// reach. `args` are their arguments, from index 1 on. nullopt for any other builtin.
std::optional<Statements> Writer::spreadBuiltin(const std::string& builtin, std::vector<NodePtr>& args) const {
    // These write the destination without its name (see reg()).
    auto dest = [&] { return plain(op_[0].u32); };
    auto setDest = [&](NodePtr value) { return put(dest(), std::move(value)); };
    auto arg = [&](size_t i) { return std::move(args[i]); };

    // arraySpread(array, source, index) stores the elements of `source` from
    // `index` on and returns the index after the last one.
    if (builtin == "HermesBuiltin.arraySpread" && args.size() >= 4) {
        if (annot_ && annot_->spread) {
            const auto& targets = annot_->spread->targets;
            NodePtr array = js::array(list(*annot_->spread->list));
            if (targets.empty()) return setDest(js::lengthOf(std::move(array)));
            return statements(storeInAll(targets, std::move(array)),
                              store(dest(), js::lengthOf(plain(targets.front()))));
        }
        // Holes before the spread count in the length even if it adds nothing, as
        // the language says. The VM forgets those after another spread when
        // `source` is an empty iterable but not an array.
        return setDest(js::raw(SPREAD_INTO,
                               js::list(arg(1), arg(2), arg(3))));
    }

    // apply(callee, array[, this]): a construction without the third argument.
    if (builtin == "HermesBuiltin.apply" && args.size() >= 3) {
        const bool isConstruct = args.size() == 3;
        if (annot_ && annot_->apply) {
            auto elements = list(annot_->apply->list);
            if (isConstruct) return setDest(js::construct(arg(1), std::move(elements)));
            if (annot_->apply->methodId)
                return setDest(js::call(js::member(arg(3), strAt(ctx_, *annot_->apply->methodId)), std::move(elements)));
            if (annot_->lastIsUndefined) return setDest(js::call(arg(1), std::move(elements)));
            return setDest(js::call(js::name("Reflect.apply"), js::list(arg(1), arg(3), js::array(std::move(elements)))));
        }
        if (isConstruct) return setDest(js::call(js::name("Reflect.construct"), js::list(arg(1), arg(2))));
        return setDest(js::call(js::name("Reflect.apply"), js::list(arg(1), arg(3), arg(2))));
    }
    if (builtin == "HermesBuiltin.applyWithNewTarget" && ctx_.inDerivedConstructor && args.size() >= 5)
        return setDest(js::call(js::name("super"), js::list(js::spread(arg(2)))));
    if (builtin == "HermesBuiltin.applyWithNewTarget" && args.size() >= 5)
        return setDest(js::call(js::name("Reflect.construct"), js::list(arg(1), arg(2), arg(4))));
    // applyArguments(callee, this[, newTarget]) passes on the caller's arguments.
    if (builtin == "HermesBuiltin.applyArguments" && args.size() >= 3) {
        const bool hasNewTarget = args.size() >= 4 && !(annot_ && annot_->lastIsUndefined);
        if (ctx_.inDerivedConstructor && hasNewTarget)
            return setDest(js::call(js::name("super"), js::list(js::spread(js::name("arguments")))));
        if (hasNewTarget)
            return setDest(js::raw("%3 === undefined ? Reflect.apply(%1, %2, arguments) : "
                                   "Reflect.construct(%1, arguments, %3)", js::list(arg(1), arg(2), arg(3))));
        return setDest(js::call(js::name("Reflect.apply"), js::list(arg(1), arg(2), js::name("arguments"))));
    }

    // copyDataProperties(target, source[, excluded]) defines the own enumerable
    // properties of `source` that aren't own properties of `excluded`, and
    // returns `target`.
    if (builtin == "HermesBuiltin.copyDataProperties" && args.size() >= 3) {
        if (annot_ && annot_->spread) {
            std::vector<NodePtr> properties;
            if (annot_->spread->base) properties.push_back(js::spread(plain(*annot_->spread->base)));
            properties.push_back(js::spread(arg(2)));
            return statements(storeInAll(annot_->spread->targets, js::object(std::move(properties))));
        }
        if (args.size() == 3 || (annot_ && annot_->lastIsUndefined))
            return setDest(js::call(js::name("Object.defineProperties"), js::list(arg(1),
                js::call(js::name("Object.getOwnPropertyDescriptors"), js::list(js::object(js::list(js::spread(arg(2)))))))));
        // The getters of the excluded properties must not run.
        NodePtr target = js::clone(*args[1]);
        return statements(
            js::raw("Reflect.ownKeys(Object(%2)).forEach((k) => { if (!Object.prototype.hasOwnProperty.call(%3 ?? {}, k) && "
                    "Object.prototype.propertyIsEnumerable.call(%2, k)) Object.defineProperty(%1, k, {value: %2[k], "
                    "writable: true, enumerable: true, configurable: true}); });", js::list(arg(1), arg(2), arg(3))),
            store(dest(), std::move(target)));
    }

    // silentSetPrototypeOf(object, parent) ignores a parent that can't be one.
    if (builtin == "HermesBuiltin.silentSetPrototypeOf" && args.size() >= 3) {
        const bool known = annot_ && annot_->lastIsNull;
        return statements(js::raw(known ? "Reflect.setPrototypeOf(%1, %2);"
                                        : "if (%2 === null || Object(%2) === %2) Reflect.setPrototypeOf(%1, %2);",
                                  js::list(arg(1), arg(2))),
                          store(dest(), js::undefined()));
    }

    if (builtin == "HermesBuiltin.exponentiationOperator" && args.size() >= 3)
        return setDest(js::binary(arg(1), "**", arg(2)));

    // A regexp literal sets up the names of its groups by itself.
    if (builtin == "HermesBuiltin.initRegexNamedGroups") return setDest(js::undefined());

    // The strings of a tagged template, one object per place in the source: only
    // a tagged template makes one.
    if (builtin == "HermesBuiltin.getTemplateObject" && annot_ && !annot_->templateRaw.empty()) {
        std::string text;
        for (uint32_t id : annot_->templateRaw) text += (text.empty() ? "`" : "${0}") + strAt(ctx_, id);
        if (escapeSurrogates(text) == text) return setDest(js::code("((strings) => strings)" + text + "`"));
    }

    // Destructuring of null or undefined.
    if (builtin == "HermesBuiltin.throwTypeError" && args.size() >= 2)
        return statements(js::throwStatement(js::construct(js::name("TypeError"),
            js::list(js::binary(js::literal("\"\""), "+", arg(1))))));
    return std::nullopt;
}

// A variable whose declaration hasn't run yet, or `this` before super(), holds a
// value of the VM that no JS value is equal to.
NodePtr emptyValue() { return js::call(js::name("Symbol.for"), js::list(js::literal("\"uninitialized\""))); }

std::optional<Statements> Writer::operators() const {
    // dest = left <op> right
    static const std::unordered_map<std::string, const char*> BINARY = {
        {"Add", "+"}, {"AddN", "+"}, {"AddS", "+"}, {"Sub", "-"}, {"SubN", "-"},
        {"Mul", "*"}, {"MulN", "*"}, {"Div", "/"}, {"DivN", "/"}, {"Mod", "%"},
        {"BitAnd", "&"}, {"BitOr", "|"}, {"BitXor", "^"},
        {"LShift", "<<"}, {"RShift", ">>"}, {"URshift", ">>>"},
        {"Eq", "=="}, {"StrictEq", "==="}, {"Neq", "!="}, {"StrictNeq", "!=="},
        {"Less", "<"}, {"LessEq", "<="}, {"Greater", ">"}, {"GreaterEq", ">="},
        {"InstanceOf", "instanceof"}, {"IsIn", "in"},
    };
    if (op_.size() >= 3) {
        const auto it = BINARY.find(mn_);
        if (it != BINARY.end()) return set(js::binary(reg(1), it->second, reg(2)));
        if (mn_ == "TypeOfIs") return set(js::typeIs(reg(1), op_[2].u32));
    }

    // dest = <op> src
    if (op_.size() >= 2) {
        if (mn_ == "Negate") return set(js::unary("-", reg(1)));
        if (mn_ == "Not")    return set(js::unary("!", reg(1)));
        if (mn_ == "BitNot") return set(js::unary("~", reg(1)));
        if (mn_ == "TypeOf") return set(js::unary("typeof ", reg(1)));
        // Not `x + 1`: Inc converts to a number first ("1" becomes 2).
        if (mn_ == "Inc" || mn_ == "Dec") {
            NodePtr step = js::expression(js::postfix(reg(0), mn_ == "Inc" ? "++" : "--"));
            if (op_[0].u32 == op_[1].u32) return statements(std::move(step));
            return statements(store(reg(0), reg(1)), std::move(step));
        }
        if (mn_ == "ToNumber" || mn_ == "ToNumeric") return set(js::unary("+", reg(1)));
        if (mn_ == "ToInt32") return set(js::binary(reg(1), "|", js::literal("0")));
        if (mn_ == "CoerceThisNS" || isMove(mn_)) return set(reg(1));
        if (mn_ == "AddEmptyString") return set(js::binary(js::literal("\"\""), "+", reg(1)));
    }
    if (mn_ == "ThrowIfThisInitialized" && !op_.empty()) {
        NodePtr fail = error("ReferenceError", "Cannot call super constructor twice");
        if (annot_ && annot_->isEmpty) return statements(std::move(fail));
        return statements(js::node(js::Kind::If, "", js::list(js::binary(reg(0), "!==", emptyValue()), std::move(fail))));
    }
    if ((mn_ == "ThrowIfEmpty" || mn_ == "ThrowIfUndefined") && op_.size() >= 2) {
        NodePtr copy = op_[0].u32 == op_[1].u32 ? nullptr : store(reg(0), reg(1));
        if (annot_ && annot_->isEmpty == false) return copy ? statements(std::move(copy)) : Statements{};
        NodePtr fail = error("ReferenceError", "accessing an uninitialized variable");
        if (annot_ && annot_->isEmpty == true) return statements(std::move(fail));
        NodePtr test = js::binary(reg(1), "===", mn_ == "ThrowIfEmpty" ? emptyValue() : js::undefined());
        Statements out = statements(js::node(js::Kind::If, "", js::list(std::move(test), std::move(fail))));
        if (copy) out.nodes.push_back(std::move(copy));
        return out;
    }
    return std::nullopt;
}

std::optional<Statements> Writer::constants() const {
    if (mn_.rfind("LoadConst", 0) != 0) return std::nullopt;
    if (op_.size() >= 2) {
        if (mn_ == "LoadConstUInt8")  return set(number(op_[1].u32));
        if (mn_ == "LoadConstInt")    return set(js::literal(std::to_string(op_[1].i32)));
        if (mn_ == "LoadConstDouble") return set(js::literal(formatDouble(op_[1].f64)));
        if (mn_ == "LoadConstString" || mn_ == "LoadConstStringLongIndex") return set(string(op_[1].u32));
    }
    if (mn_ == "LoadConstBigInt" || mn_ == "LoadConstBigIntLongIndex") {
        const uint32_t id = op_.size() >= 2 ? op_[1].u32 : 0;
        if (id < ctx_.bigints.size() && ctx_.bigints[id].ok) return set(js::literal(ctx_.bigints[id].decimal + "n"));
        // An id outside the table or an unreadable entry: keep a visible placeholder.
        return statements(store(reg(0), js::literal("0n")),
                          js::comment("BigInt table #" + std::to_string(id) + ", not resolved"));
    }
    if (mn_ == "LoadConstEmpty")     return set(emptyValue());
    if (mn_ == "LoadConstUndefined") return set(js::undefined());
    if (mn_ == "LoadConstNull")      return set(js::literal("null"));
    if (mn_ == "LoadConstTrue")      return set(js::literal("true"));
    if (mn_ == "LoadConstFalse")     return set(js::literal("false"));
    if (mn_ == "LoadConstZero")      return set(js::literal("0"));
    return std::nullopt;
}

std::optional<Statements> Writer::literals() const {
    auto unresolved = [&](NodePtr value) {
        return statements(store(reg(0), std::move(value)), js::comment("buffer literal, content not resolved"));
    };
    if (mn_ == "NewObject") return set(js::object({}));
    // Like the opcode, `__proto__:` ignores a parent that is neither an object nor
    // null, where Object.create would throw.
    if (mn_ == "NewObjectWithParent" && annot_ && annot_->isThis) return set(js::name("this"));
    if ((mn_ == "NewObjectWithParent" || mn_ == "NewObjectWithBufferAndParent") && op_.size() >= 2) {
        auto properties = js::list(js::property(js::name("__proto__"), reg(1)));
        if (mn_ == "NewObjectWithParent") return set(js::object(std::move(properties)));
        if (annot_ && annot_->literal)
            if (auto own = objectLiteral(*annot_->literal, ctx_); own && !own->empty()) {
                for (auto& p : *own) properties.push_back(std::move(p));
                return set(js::object(std::move(properties)));
            }
        return unresolved(js::object(std::move(properties)));
    }
    if (mn_ == "NewObjectWithBuffer" || mn_ == "NewObjectWithBufferLong") {
        std::optional<LiteralRef> at;
        if (annot_ && annot_->literal) at = annot_->literal;
        else if (op_.size() >= 5) at = LiteralRef{op_[3].u32, op_[2].u32, op_[4].u32};
        if (at)
            if (auto own = objectLiteral(*at, ctx_)) return set(js::object(std::move(*own)));
        return unresolved(js::object({}));
    }
    if (mn_ == "NewArray") return set(js::array({}));
    if (mn_ == "NewArrayWithBuffer" || mn_ == "NewArrayWithBufferLong") {
        if (op_.size() >= 4)
            if (auto elements = arrayLiteral(instr_, ctx_)) return set(js::array(std::move(*elements)));
        return unresolved(js::array({}));
    }
    if (mn_ == "CreateRegExp" && op_.size() >= 3)
        return set(js::literal("/" + escapeSurrogates(strAt(ctx_, op_[1].u32)) + "/" + strAt(ctx_, op_[2].u32)));
    return std::nullopt;
}

std::optional<Statements> Writer::properties() const {
    // An own property store that must not run a setter.
    if (annot_ && annot_->defineOwn) {
        NodePtr key;
        bool enumerable = true;
        if (mn_ == "PutOwnByVal" || mn_ == "DefineOwnByVal") {
            key = reg(2);
            enumerable = op_.size() < 4 || op_[3].u32;
        } else if (annot_->slotKey) {
            key = string(*annot_->slotKey);
        } else if (annot_->slotIndex) {
            key = number(*annot_->slotIndex);
        } else if (mn_.find("ByIndex") != std::string::npos) {
            key = number(op_[2].u32);
        } else {
            key = string(op_[mn_.rfind("DefineOwnById", 0) == 0 ? 3 : 2].u32);
            enumerable = mn_.rfind("PutNewOwnNE", 0) != 0;
        }
        auto flag = [](const char* name, bool on) { return js::property(js::name(name), js::literal(on ? "true" : "false")); };
        return does(js::call(js::name("Object.defineProperty"), js::list(reg(0), std::move(key), js::object(js::list(
            js::property(js::name("value"), reg(1)), flag("writable", true), flag("enumerable", enumerable),
            flag("configurable", true))))));
    }
    if (mn_ == "PutOwnByIndex" || mn_ == "PutOwnByIndexL" ||
        mn_ == "DefineOwnByIndex" || mn_ == "DefineOwnByIndexL" ||
        mn_ == "DefineOwnInDenseArray" || mn_ == "DefineOwnInDenseArrayL") {
        if (op_.size() >= 3) return define(js::index(reg(0), number(op_[2].u32)), reg(1));
    }

    // Defines only the accessors that are there: the other one of an existing
    // pair stays as it is.
    if (isAccessorDefinition(mn_) && op_.size() >= 5) {
        std::vector<NodePtr> desc;
        auto accessor = [&](const char* name, size_t i, std::optional<bool> present) {
            if (present && !*present) return;
            if (present) desc.push_back(js::property(js::name(name), reg(i)));
            else desc.push_back(js::spread(js::raw("(%1 && {" + std::string(name) + ": %1})", js::list(reg(i)))));
        };
        accessor("get", 2, annot_ ? annot_->hasGetter : std::nullopt);
        accessor("set", 3, annot_ ? annot_->hasSetter : std::nullopt);
        desc.push_back(js::property(js::name("enumerable"), js::literal(op_[4].u32 ? "true" : "false")));
        desc.push_back(js::property(js::name("configurable"), js::literal("true")));
        return does(js::call(js::name("Object.defineProperty"), js::list(reg(0), reg(1), js::object(std::move(desc)))));
    }
    // Conversion to a string or symbol, done once: the key may be an object.
    if (mn_ == "ToPropertyKey" && op_.size() >= 2) {
        NodePtr key = reg(1);
        if (key->text[0] == '"') return set(std::move(key));
        return setRaw("Reflect.ownKeys({[%1]: 0})[0]", js::list(std::move(key)));
    }

    // By string (GetById*/PutById*).
    if (annot_ && !annot_->globalName.empty()) return set(js::node(js::Kind::Name, annot_->globalName, {}, js::GLOBAL));
    if (isGetById(mn_) && op_.size() >= 4) return set(js::member(reg(1), strAt(ctx_, op_[3].u32)));

    static const std::unordered_set<std::string> PUT_BY_ID = {
        "PutById", "PutByIdLong", "TryPutById", "TryPutByIdLong",
        "PutByIdLoose", "PutByIdStrict", "PutByIdLooseLong", "PutByIdStrictLong",
        "TryPutByIdLoose", "TryPutByIdStrict", "TryPutByIdLooseLong", "TryPutByIdStrictLong",
        "DefineOwnById", "DefineOwnByIdLong",
    };
    if (op_.size() >= 4 && PUT_BY_ID.count(mn_)) {
        NodePtr target = js::member(reg(0), strAt(ctx_, op_[3].u32));
        return mn_.rfind("Define", 0) == 0 ? define(std::move(target), reg(1)) : put(std::move(target), reg(1));
    }

    static const std::unordered_set<std::string> PUT_NEW_OWN_BY_ID = {
        "PutNewOwnByIdShort", "PutNewOwnById", "PutNewOwnByIdLong",
        "PutNewOwnNEById", "PutNewOwnNEByIdLong",
    };
    if (op_.size() >= 3 && PUT_NEW_OWN_BY_ID.count(mn_)) {
        NodePtr target = js::member(reg(0), strAt(ctx_, op_[2].u32));
        return mn_.rfind("PutNewOwnNE", 0) == 0 ? put(std::move(target), reg(1)) : define(std::move(target), reg(1));
    }

    if ((mn_ == "PutOwnBySlotIdx" || mn_ == "PutOwnBySlotIdxLong") && annot_ && annot_->slotKey)
        return define(js::member(reg(0), strAt(ctx_, *annot_->slotKey)), reg(1));
    if ((mn_ == "PutOwnBySlotIdx" || mn_ == "PutOwnBySlotIdxLong") && annot_ && annot_->slotIndex)
        return define(js::index(reg(0), number(*annot_->slotIndex)), reg(1));

    if (op_.size() < 3) return std::nullopt;
    if (mn_ == "DelById" || mn_ == "DelByIdLong")
        return set(js::unary("delete ", js::member(reg(1), strAt(ctx_, op_[2].u32))));

    // By value (GetByVal/PutByVal).
    if (mn_ == "GetByVal")   return set(js::index(reg(1), reg(2)));
    if (mn_ == "GetByIndex") return set(js::index(reg(1), number(op_[2].u32)));
    if (mn_ == "PutByVal" || mn_ == "PutByValLoose" || mn_ == "PutByValStrict")
        return put(js::index(reg(0), reg(1)), reg(2));
    // Unlike PutByVal, these take the value before the key.
    if (mn_ == "PutOwnByVal" || mn_ == "DefineOwnByVal") return put(js::index(reg(0), reg(2)), reg(1));
    if (mn_ == "DelByVal") return set(js::unary("delete ", js::index(reg(1), reg(2))));
    return std::nullopt;
}

std::optional<Statements> Writer::classes() const {
    if (mn_ == "LoadParentNoTraps" && op_.size() >= 2)
        return set(js::call(js::name("Object.getPrototypeOf"), js::list(reg(1))));
    if (mn_ == "GetByIdWithReceiverLong" && op_.size() >= 5)
        return set(js::call(js::name("Reflect.get"), js::list(reg(1), string(op_[4].u32), reg(3))));
    if (mn_ == "GetByValWithReceiver" && op_.size() >= 4)
        return set(js::call(js::name("Reflect.get"), js::list(reg(1), reg(2), reg(3))));
    if (mn_ == "PutByValWithReceiver" && op_.size() >= 5) {
        if (!op_[4].u32) return does(js::call(js::name("Reflect.set"), js::list(reg(0), reg(1), reg(2), reg(3))));
        // The language throws whenever the store fails. The VM doesn't if what refuses
        // it is a property the receiver already has, or a primitive receiver: it does
        // if a property can't be added, or if the parent refuses (then so does `{}`).
        return statements(js::raw(
            "if (!Reflect.set(%1, %2, %3, %4) && ((Object(%4) === %4 && !Object.prototype.hasOwnProperty.call(%4, %2)) || "
            "!Reflect.set(%1, %2, %3, {}))) throw new TypeError(\"Cannot assign to read-only property\");",
            js::list(reg(0), reg(1), reg(2), reg(3))));
    }
    if (mn_ == "CreatePrivateName" && op_.size() >= 2) return set(js::code(privateName(strAt(ctx_, op_[1].u32))));
    if (mn_ == "AddOwnPrivateBySym" && op_.size() >= 3) return does(js::construct(reg(2), js::list(reg(0), reg(1))));
    if (mn_ == "GetOwnPrivateBySym" && op_.size() >= 4)
        return set(js::call(js::member(reg(3), "get"), js::list(reg(1))));
    if (mn_ == "PutOwnPrivateBySym" && op_.size() >= 4)
        return does(js::call(js::member(reg(3), "set"), js::list(reg(0), reg(1))));
    if (mn_ == "PrivateIsIn" && op_.size() >= 3)
        return set(js::call(js::member(reg(1), "has"), js::list(reg(2))));
    if (mn_ == "CreateThisForSuper" && !op_.empty()) return set(js::undefined());  // super() makes it
    if (isClassCreation(mn_) && op_.size() > createdFunctionOperand(mn_)) {
        const uint32_t made = op_[createdFunctionOperand(mn_)].u32;
        NodePtr written = ctx_.closure ? ctx_.closure(instr_, made) : nullptr;
        Statements out = set(written ? std::move(written) : js::name(functionRefName(ctx_.functions, made)));
        // The class goes last in the VM too, when it is the same register.
        if (op_[0].u32 != op_[1].u32) out.nodes.push_back(store(plain(op_[1].u32), js::member(reg(0), "prototype")));
        return out;
    }
    return std::nullopt;
}

// `args` starts with `this`. Passing it is implicit when it is undefined or
// the object the method comes from, else it takes an explicit .call().
NodePtr Writer::call(NodePtr callee, std::vector<NodePtr> args) const {
    if (annot_ && (annot_->dropThis || annot_->methodCall)) return js::call(std::move(callee), std::move(args), 1);  // the name already reads base.m
    if (annot_ && annot_->methodId && !args.empty()) {
        NodePtr method = js::member(std::move(args[0]), strAt(ctx_, *annot_->methodId));
        return js::call(std::move(method), std::move(args), 1);
    }
    NodePtr made = js::call(js::member(std::move(callee), "call"), std::move(args));
    made->number = js::EXPLICIT_THIS;
    return made;
}

std::optional<Statements> Writer::calls() const {
    if ((mn_ == "Call1" || mn_ == "Call2" || mn_ == "Call3" || mn_ == "Call4") && op_.size() >= 3) {
        std::vector<NodePtr> args;
        for (size_t i = 2; i < op_.size(); i++) args.push_back(reg(i));
        return set(call(reg(1), std::move(args)));
    }
    if (const FrameArgs frame = frameArgs(instr_); frame.used) {
        const bool known = ctx_.thisReg >= 0 && static_cast<int64_t>(frame.count) <= ctx_.thisReg + 1;
        std::vector<NodePtr> args;  // `this` first
        for (uint32_t i = 0; known && i < frame.count; i++) args.push_back(plain(static_cast<uint32_t>(ctx_.thisReg) - i));

        // The callee must stay a valid identifier once comments are stripped:
        // "= /* comment */(...)" becomes "= (...)", a SyntaxError (seen on ridemovi.hbc).
        const std::string builtin = mn_.rfind("CallBuiltin", 0) == 0 ? builtinRef(ctx_, op_[1].u32) : "";
        if (!isRestArgsCopy(instr_, ctx_.format)) {
            if (builtin == "HermesBuiltin.setFunctionName" && args.size() >= 3) {
                static const char* const PREFIXES[] = {"", "\"get \" + ", "\"set \" + "};
                std::string prefix;
                auto kids = js::list(std::move(args[1]), std::move(args[2]));
                if (annot_ && annot_->lastArg && *annot_->lastArg < 3) prefix = PREFIXES[*annot_->lastArg];
                else if (args.size() >= 4) {
                    prefix = "[\"\", \"get \", \"set \"][%3] + ";
                    kids.push_back(std::move(args[3]));
                }
                return set(js::raw("void Object.defineProperty(%1, \"name\", {value: " + prefix +
                                   "(typeof %2 !== \"symbol\" ? %2 : %2.description === undefined ? \"\" : "
                                   "\"[\" + %2.description + \"]\"), configurable: true})", std::move(kids)));
            }
            if (auto out = spreadBuiltin(builtin, args)) return out;
        }

        // The arguments after `this`.
        auto passed = [&] {
            std::vector<NodePtr> out;
            if (!known) out.push_back(js::comment(std::to_string(frame.count) + " arg(s), not resolved"));
            for (size_t i = 1; i < args.size(); i++) out.push_back(std::move(args[i]));
            return out;
        };
        // The VM's version reads the frame of its caller: out of reach from JS.
        if (isRestArgsCopy(instr_, ctx_.format)) {
            if (annot_ && annot_->isRestParam && annot_->lastArg) return set(js::name(paramText(*annot_->lastArg)));
            auto kids = passed();
            kids.insert(kids.begin(), js::name("arguments"));
            return set(js::call(js::name("Array.prototype.slice.call"), std::move(kids)));
        }
        if (!builtin.empty()) return set(js::call(js::name(builtin), passed()));
        if (mn_.rfind("Construct", 0) == 0)
            return put(annot_ && annot_->newInto ? plain(*annot_->newInto) : reg(0), js::construct(reg(1), passed()));
        if (mn_ == "CallWithNewTarget" && ctx_.inDerivedConstructor) return set(js::call(js::name("super"), passed()));
        if (mn_ == "CallWithNewTarget")
            return set(js::call(js::name("Reflect.construct"), js::list(reg(1), js::array(passed()), reg(2))));
        NodePtr callee = mn_.rfind("CallDirect", 0) == 0 ? js::name(functionRefName(ctx_.functions, op_[2].u32)) : reg(1);
        return set(known ? call(std::move(callee), std::move(args)) : js::call(std::move(callee), passed()));
    }
    if (mn_ == "GetBuiltinClosure" && op_.size() >= 2) {
        const std::string name = builtinRef(ctx_, op_[1].u32);
        return set(name == "HermesBuiltin.spawnAsync" ? js::code(SPAWN_ASYNC) : js::name(name));
    }
    if (mn_ == "DirectEval" && op_.size() >= 2) return set(js::call(js::name("eval"), js::list(reg(1))));
    return std::nullopt;
}

std::optional<Statements> Writer::closures() const {
    if (isClosureOrGenerator(mn_) && op_.size() >= 3 && ctx_.closure) {
        NodePtr function = ctx_.closure(instr_, op_[2].u32);
        // CreateGenerator makes the generator object itself, with this call's
        // `this` and arguments.
        if (function) {
            if (isClosureCreation(mn_)) return set(std::move(function));
            // Static Hermes compiles the body to a plain step(action, value).
            if (function->kind != js::Kind::Function || !function->number)
                return setRaw("((step) => Object.create({next: (v) => step(0, v), throw: (v) => step(1, v), "
                              "return: (v) => step(2, v), [Symbol.iterator]() { return this; }}))%1",
                              js::list(std::move(function)));
            NodePtr generator = js::call(js::member(std::move(function), "apply"),
                                         js::list(js::name("this"), js::name("arguments")));
            if (ctx_.resumedWithFlag && ctx_.resumedWithFlag(op_[2].u32))
                return set(js::call(js::code(DRIVE_WITH_FLAG), js::list(std::move(generator))));
            return set(std::move(generator));
        }
    }
    if (isClosureOrGenerator(mn_) && op_.size() >= 3) return set(js::name(functionRefName(ctx_.functions, op_[2].u32)));

    if (mn_ == "CreateThis" && op_.size() >= 2) return set(js::call(js::name("Object.create"), js::list(reg(1))));
    if (mn_ == "CreateThisForNew" && op_.size() >= 2)
        return set(js::call(js::name("Object.create"), js::list(js::member(reg(1), "prototype"))));
    if (mn_ == "SelectObject" && op_.size() >= 3) {
        if (annot_ && annot_->selectsNew) return op_[0].u32 == op_[2].u32 ? Statements{} : set(reg(2));
        return set(js::conditional(js::paren(js::binary(reg(2), "instanceof", js::name("Object"))), reg(2), reg(1)));
    }
    return std::nullopt;
}

std::optional<Statements> Writer::iteration() const {
    // for-in, when the loop itself could not be rebuilt (see Structurer::findForIn).
    if (mn_ == "GetPNameList" && op_.size() >= 4)
        return statements(store(reg(0), js::conditional(js::binary(reg(1), "==", js::literal("null")), js::undefined(), js::array({}))),
                          js::node(js::Kind::Raw, "for (%1 in %2) %3.push(%1);", js::list(plain(op_[2].u32), reg(1), reg(0)), 1));
    if (mn_ == "GetNextPName" && op_.size() >= 5)
        return statements(js::node(js::Kind::Raw, "do { %1 = %2?.shift(); } while (%1 !== undefined && !(%1 in Object(%3)));",
                                   js::list(reg(0), reg(1), reg(2)), 1));
    // The iterator protocol, spelled out where no for-of was found (see
    // Structurer::findForOf), e.g. in array destructuring. `undefined` in the
    // iterator register means "done", as in the VM. The register that holds the
    // source is left alone: the VM caches `next` in it.
    if (mn_ == "IteratorBegin" && op_.size() >= 2)
        return set(js::call(js::index(reg(1), js::name("Symbol.iterator")), {}));
    if (mn_ == "IteratorNext" && op_.size() >= 3)
        return statements(store(reg(0), js::call(js::member(reg(1), "next"), {})),
                          js::node(js::Kind::If, "", js::list(js::member(reg(0), "done"),
                                                              store(reg(0), js::assign(reg(1), js::undefined())),
                                                              store(reg(0), js::member(reg(0), "value")))));
    if (mn_ == "IteratorClose" && op_.size() >= 2)
        return statements(js::raw(op_[1].u32 ? "try { %1?.return?.(); } catch (ignored) {}" : "%1?.return?.();",
                                  js::list(reg(0))));
    return std::nullopt;
}

std::optional<Statements> Writer::variables() const {
    if (mn_ == "GetGlobalObject") return set(js::name("globalThis"));
    if (mn_ == "GetNewTarget")    return set(js::name("new.target"));

    // Slots of the function's own environment (ctx.ownEnvReg) are named via
    // scope_variables(); any other environment (an outer function's, from
    // GetEnvironment) falls back to envSlot_N, see decompiler.h.
    auto changing = [](std::string text) { return js::node(js::Kind::Name, std::move(text), {}, js::CHANGES); };
    auto variable = [&](uint32_t envReg, uint32_t slot) {
        if (annot_ && !annot_->slotName.empty())
            return annot_->variable ? js::node(js::Kind::Captured, annot_->slotName, {}, *annot_->variable) : changing(annot_->slotName);
        if (static_cast<int64_t>(envReg) == ctx_.ownEnvReg &&
            slot < ctx_.envSlotNames.size() && isValidIdentifier(ctx_.envSlotNames[slot]))
            return changing(ctx_.envSlotNames[slot]);
        return changing("envSlot_" + std::to_string(slot));
    };
    if (isEnvStore(mn_) && op_.size() >= 3) return put(variable(op_[0].u32, op_[1].u32), reg(2));
    if (isEnvLoad(mn_) && op_.size() >= 3) {
        NodePtr slot = variable(op_[1].u32, op_[2].u32);
        if (!annot_ || annot_->loadValue.empty()) return set(std::move(slot));
        Statements out = set(changing(annot_->loadValue));
        out.comment = "  // " + slot->text;
        return out;
    }

    if (mn_ == "DeclareGlobalVar" && op_.size() >= 1)
        return statements(js::node(js::Kind::Var, strAt(ctx_, op_[0].u32)));
    if (mn_.rfind("ReifyArguments", 0) == 0 && !op_.empty()) return set(js::name("arguments"));
    if (mn_ == "GetArgumentsLength" && op_.size() >= 2) return set(js::member(js::name("arguments"), "length"));
    if ((mn_ == "GetArgumentsPropByVal" || mn_ == "GetArgumentsPropByValLoose" ||
         mn_ == "GetArgumentsPropByValStrict") && op_.size() >= 3)
        return set(js::index(js::name("arguments"), reg(1)));
    return std::nullopt;
}

// Unmapped mnemonic: a raw comment, never a crash.
NodePtr Writer::unknown() const {
    std::string text = mn_;
    for (const auto& o : op_) {
        text += " ";
        switch (o.type) {
            case Operand::Type::StringID: text += jsStringLiteral(strAt(ctx_, o.u32)); break;
            case Operand::Type::Double:   text += formatDouble(o.f64); break;
            case Operand::Type::Imm32:    text += std::to_string(o.i32); break;
            case Operand::Type::Reg8:
            case Operand::Type::Reg32:    text += regName(ctx_, o.u32); break;
            default:                      text += std::to_string(o.u32);
        }
    }
    return js::comment(std::move(text));
}

Statements Writer::write() {
    // VM bookkeeping with no JS equivalent.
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
    if (annot_ && annot_->newScope) return statements(js::node(js::Kind::NewScope, "", {}, *annot_->newScope));
    if (SUPPRESSED.count(mn_) || (annot_ && annot_->drop)) return {};

    // Nothing to emit when the register is itself named after the parameter
    // (see buildRegNames); otherwise it is a real copy.
    if (const auto index = loadedParam(instr_)) {
        const std::string source = *index > 0 ? paramText(*index - 1) : "this";
        NodePtr dest = plain(op_[0].u32);
        return dest->text == source ? Statements{} : put(std::move(dest), js::name(source));
    }

    if (auto out = operators())  return std::move(*out);
    if (auto out = constants())  return std::move(*out);
    if (auto out = literals())   return std::move(*out);
    if (auto out = properties()) return std::move(*out);
    if (auto out = classes())    return std::move(*out);
    if (auto out = calls())      return std::move(*out);
    if (auto out = closures())   return std::move(*out);
    if (auto out = iteration())  return std::move(*out);
    if (auto out = variables())  return std::move(*out);

    if (mn_ == "Ret" && op_.size() >= 1)   return statements(js::node(js::Kind::Return, "", js::list(reg(0))));
    if (mn_ == "Throw" && op_.size() >= 1) return statements(js::throwStatement(reg(0)));
    if (mn_ == "Unreachable")              return statements(error("Error", "unreachable"));
    return statements(unknown());
}

} // namespace

NodePtr emitInstruction(const Instruction& instr, const DecompileContext& ctx) {
    Statements out = Writer(instr, ctx).write();
    if (out.nodes.empty()) return nullptr;
    if (ctx.annots) {
        auto it = ctx.annots->find(instr.offset);
        if (it != ctx.annots->end() && !it->second.comment.empty()) out.comment += "  // " + it->second.comment;
    }
    return js::node(js::Kind::Line, std::move(out.comment), std::move(out.nodes), instr.offset);
}

NodePtr condition(const Instruction& instr, const DecompileContext& ctx) {
    const auto& op = instr.operands;
    std::string_view mn = instr.mnemonic;
    auto reg = [&](size_t i) { return js::reg(op[i].u32, regName(ctx, op[i].u32)); };
    auto unknown = [&] { return js::raw("/* " + std::string(mn) + " */true"); };

    if (op.size() < 2) return unknown();

    if (mn.rfind("JmpTrue", 0) == 0)      return reg(1);
    if (mn.rfind("JmpFalse", 0) == 0)     return js::negate(reg(1));
    if (mn.rfind("JmpUndefined", 0) == 0) return js::binary(reg(1), "===", js::undefined());

    if (op.size() < 3) return unknown();

    if (mn.rfind("JmpBuiltinIs", 0) == 0)
        return js::binary(reg(2), mn.rfind("JmpBuiltinIsNot", 0) == 0 ? "!==" : "===", js::name(builtinRef(ctx, op[1].u32)));

    if (mn == "JmpTypeOfIs") return js::typeIs(reg(1), op[2].u32);

    // The "Long" variants (Addr32 target) have the same semantics.
    std::string base(mn);
    if (base.size() > 4 && base.compare(base.size() - 4, 4, "Long") == 0)
        base = base.substr(0, base.size() - 4);

    // {symbol, negated}: "Not<cmp>" mnemonics negate the base comparison.
    static const std::unordered_map<std::string, std::pair<const char*, bool>> J_CMP = {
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
    if (it == J_CMP.end()) return unknown();
    NodePtr comparison = js::binary(reg(1), it->second.first, reg(2));
    return it->second.second ? js::negate(std::move(comparison)) : std::move(comparison);
}

} // namespace hbc
