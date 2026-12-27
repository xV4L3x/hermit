// Private header: the JavaScript that the decompiler writes, as a tree.
//
// The nodes are made from the bytecode, so a register that is read or written is a
// node of its own (Kind::Reg): what a piece of code uses can be found without
// parsing any text.
#pragma once

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace hbc::js {

enum class Kind : uint8_t {
    // Expressions. `text` and `kids` hold:
    Reg,          // register `number`; text: how it is written (r1, param_0, module_2.App)
    Name,         // text: a variable, or a path that has no side effects (Reflect.apply); `number`:
                  // CAUGHT, GLOBAL or CHANGES if it is one of those
    Literal,      // text: a constant, or a regular expression
    Captured,     // `number`: which captured variable; text: its name
    Code,         // text: the source of a function or class, on one line
    Function,     // Block; text: up to the `{` and the comment after it; `number`: 1 for a function*
    Class,        // Function (the constructor), and optionally the class it extends; text: "class" and its name
    Member,       // object; text: the property, any string; `number`: maybe HARMLESS
    Index,        // object, key
    Call,         // callee, arguments...; `number`: maybe EXPLICIT_THIS
    New,          // callee, arguments...
    Unary,        // operand; text: the operator, before it
    Postfix,      // operand; text: the operator, after it
    Binary,       // left, right; text: the operator
    TypeIs,       // operand; `number`: mask of TypeOfIs, see typeIsText()
    Conditional,  // test, then, else
    Assign,       // target, value; `number`: maybe DEFINES
    Array,        // elements...; `number`: maybe ON_LINES
    Object,       // Property, Method or Spread...; `number`: maybe ON_LINES
    Property,     // key, value; text: "[" if the key is computed
    Method,       // key, Function: `key(...) {...}`
    Spread,       // operand
    Sequence,     // expressions...
    Paren,        // operand: parentheses kept where the printer would not need them
    Yield,        // operand; text: "yield " or "yield* "
    Raw,          // text: code with %1..%9 where the kids go, for what has no kind; %a..%i
                  // where a kid is the whole of an expression, and needs no parentheses;
                  // `number`: mask of the kids that are assigned
    // Statements. Raw is also one, printed without a semicolon.
    Expression,   // the expression
    Return,       // value, or nothing
    Throw,        // value
    If,           // test, then, and optionally else: a Block or one statement each, or an If for
                  // `else if`; text: a comment after the first `{`, with its `//`
    Var,          // text: the names
    Let,          // text: the names
    Declaration,  // Assign or Reg...; text: "const" or "let"; also the left of a For
    NewScope,     // `number`: which environment; marks where it is made, see declareInLoop()
    Comment,      // text: without its delimiters
    Break,        // text: the label, or ""
    Continue,     // text: the label, or ""
    // Statements that take lines of their own.
    Line,         // statements that go on one line; text: a comment at its end, with its
                  // `//`; `number`: offset of the instruction it comes from
    Note,         // text: a `//` comment
    Block,        // lines
    Labeled,      // a loop, a Switch or a Block; text: the label
    While,        // test, Block
    DoWhile,      // Block, test
    For,          // left, right, Block; text: "in" or "of"
    Try,          // Block, Block of the catch; text: the parameter of the catch
    Switch,       // value, Case...
    Case,         // labels..., Block; text: "default" if it is that one too
};

// `number` of a Name:
inline constexpr uint32_t CAUGHT = 1;   // the parameter of the `catch` around it
inline constexpr uint32_t GLOBAL = 2;   // a global variable: it may not exist, or have a getter
inline constexpr uint32_t CHANGES = 3;  // a variable that other functions can assign
// `number` of a Call written `f.call(o, ...)` because its `this` is not where f comes from.
inline constexpr uint32_t EXPLICIT_THIS = 1;

// `number` of a Member that runs no other code: the length of an array.
inline constexpr uint32_t HARMLESS = 1;
// `number` of an Assign to a property that makes one of the object itself: no setter runs.
inline constexpr uint32_t DEFINES = 1;
// `number` of an Array or Object with each element on a line of its own.
inline constexpr uint32_t ON_LINES = 1;

// `mark` of a Reg, set by cleanUp():
inline constexpr uint8_t LAST_READ = 1;    // nothing reads this value after here, a `catch` included
inline constexpr uint8_t CATCH_READS = 2;  // assigned here, and a `catch` around may read it
inline constexpr uint8_t UNUSED = 4;       // assigned here, and nothing reads it

struct Node;
using NodePtr = std::unique_ptr<Node>;
using Lines = std::vector<NodePtr>;  // the statements of a block

struct Node {
    Kind                 kind;
    uint8_t              mark = 0;
    uint32_t             number = 0;
    std::string          text;
    std::vector<NodePtr> kids;
};

inline NodePtr node(Kind kind, std::string text = {}, std::vector<NodePtr> kids = {}, uint32_t number = 0) {
    return std::make_unique<Node>(Node{kind, 0, number, std::move(text), std::move(kids)});
}

// A vector of nodes: an initializer_list can't be moved from.
template <typename... Nodes>
std::vector<NodePtr> list(Nodes&&... nodes) {
    std::vector<NodePtr> out;
    out.reserve(sizeof...(nodes));
    (out.push_back(std::forward<Nodes>(nodes)), ...);
    return out;
}

inline NodePtr reg(uint32_t index, std::string shown) { return node(Kind::Reg, std::move(shown), {}, index); }
inline NodePtr name(std::string text) { return node(Kind::Name, std::move(text)); }
inline NodePtr literal(std::string text) { return node(Kind::Literal, std::move(text)); }
inline NodePtr code(std::string text) { return node(Kind::Code, std::move(text)); }
inline NodePtr undefined() { return literal("undefined"); }

inline NodePtr member(NodePtr object, std::string property) {
    return node(Kind::Member, std::move(property), list(std::move(object)));
}
inline NodePtr lengthOf(NodePtr array) {
    return node(Kind::Member, "length", list(std::move(array)), HARMLESS);
}
inline NodePtr index(NodePtr object, NodePtr key) {
    return node(Kind::Index, {}, list(std::move(object), std::move(key)));
}
// `args` without the first `skip`.
inline NodePtr call(NodePtr callee, std::vector<NodePtr> args, size_t skip = 0, Kind kind = Kind::Call) {
    std::vector<NodePtr> kids;
    kids.reserve(args.size() + 1);
    kids.push_back(std::move(callee));
    for (size_t i = skip; i < args.size(); i++) kids.push_back(std::move(args[i]));
    return node(kind, {}, std::move(kids));
}
inline NodePtr construct(NodePtr callee, std::vector<NodePtr> args, size_t skip = 0) {
    return call(std::move(callee), std::move(args), skip, Kind::New);
}
inline NodePtr unary(std::string op, NodePtr operand) {
    return node(Kind::Unary, std::move(op), list(std::move(operand)));
}
inline NodePtr postfix(NodePtr operand, std::string op) {
    return node(Kind::Postfix, std::move(op), list(std::move(operand)));
}
inline NodePtr binary(NodePtr left, std::string op, NodePtr right) {
    return node(Kind::Binary, std::move(op), list(std::move(left), std::move(right)));
}
inline NodePtr typeIs(NodePtr operand, uint32_t mask) {
    return node(Kind::TypeIs, {}, list(std::move(operand)), mask);
}
inline NodePtr conditional(NodePtr test, NodePtr then, NodePtr otherwise) {
    return node(Kind::Conditional, {}, list(std::move(test), std::move(then), std::move(otherwise)));
}
inline NodePtr assign(NodePtr target, NodePtr value) {
    return node(Kind::Assign, {}, list(std::move(target), std::move(value)));
}
inline NodePtr array(std::vector<NodePtr> elements) { return node(Kind::Array, {}, std::move(elements)); }
inline NodePtr object(std::vector<NodePtr> properties) { return node(Kind::Object, {}, std::move(properties)); }
inline NodePtr property(NodePtr key, NodePtr value, bool computed = false) {
    return node(Kind::Property, computed ? "[" : "", list(std::move(key), std::move(value)));
}
inline NodePtr spread(NodePtr operand) { return node(Kind::Spread, {}, list(std::move(operand))); }
inline NodePtr paren(NodePtr operand) { return node(Kind::Paren, {}, list(std::move(operand))); }
inline NodePtr raw(std::string code, std::vector<NodePtr> kids = {}) {
    return node(Kind::Raw, std::move(code), std::move(kids));
}

inline NodePtr yield(std::string op, NodePtr operand) {
    return node(Kind::Yield, std::move(op), list(std::move(operand)));
}

inline NodePtr expression(NodePtr e) { return node(Kind::Expression, {}, list(std::move(e))); }
inline NodePtr declaration(bool isConst, std::vector<NodePtr> all) {
    return node(Kind::Declaration, isConst ? "const" : "let", std::move(all));
}
inline NodePtr comment(std::string text) { return node(Kind::Comment, std::move(text)); }
inline NodePtr throwStatement(NodePtr value) { return node(Kind::Throw, {}, list(std::move(value))); }
inline NodePtr line(NodePtr statement) { return node(Kind::Line, {}, list(std::move(statement))); }
inline NodePtr note(std::string text) { return node(Kind::Note, std::move(text)); }
inline NodePtr block(Lines lines = {}) { return node(Kind::Block, {}, std::move(lines)); }

NodePtr clone(const Node& n);

// `!(c)`, or c for a `c` that is already `!(...)`.
NodePtr negate(NodePtr c);

// Whether the code after `lines` is not reached from their end: the last one is a
// `return`, `throw`, `break` or `continue`.
bool leaves(const Lines& lines);
bool endsFlow(const Node& line);  // the same, of one line

bool fallsThrough(const Lines& lines);   // not `leaves`: looks into an `if` with an `else` too

// Whether `n`, in the body of a loop with this label or "", has a `continue` of that loop.
bool continues(const Node& n, const std::string& label, bool inOtherLoop = false);

// Whether `word` is anywhere in the code, comments and strings included.
bool mentions(const Node& n, const std::string& word);

// The code of an expression, or of a statement that goes on one line.
std::string print(const Node& n);
// The code of `lines`, indented by `level`.
std::string printLines(const Lines& lines, int level);

// Test of a TypeOfIs / JmpTypeOfIs mask (TypeOfIsTypes in the Hermes source).
std::string typeIsText(const std::string& value, uint32_t mask);

} // namespace hbc::js
