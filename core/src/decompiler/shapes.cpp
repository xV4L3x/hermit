// Decompiler: the clean view, statements in the form that a person would give them.

#include "decompiler/shapes.h"
#include "decompiler/expression.h"

#include <cstddef>
#include <string>
#include <utility>

namespace hbc {

namespace {

using js::Kind;
using js::Lines;
using js::Node;
using js::NodePtr;

bool isNot(const Node& n) { return n.kind == Kind::Unary && n.text == "!"; }

// The operator that gives the opposite, or "". Not for `<`: with NaN, both `a < b` and
// `a >= b` are false.
const char* oppositeOf(const Node& n) {
    if (n.kind != Kind::Binary) return "";
    if (n.text == "===") return "!==";
    if (n.text == "!==") return "===";
    if (n.text == "==") return "!=";
    if (n.text == "!=") return "==";
    return "";
}

// The call that a builtin makes with an array of arguments, if they are known one by one.
void unpackArguments(Node& n) {
    if (n.kind != Kind::Call || n.kids.back()->kind != Kind::Array || n.kids[0]->kind != Kind::Name) return;
    const bool isNew = n.kids[0]->text == "Reflect.construct" && n.kids.size() == 3;
    if (!isNew && (n.kids[0]->text != "Reflect.apply" || n.kids.size() != 4)) return;
    NodePtr& callee = n.kids[1];
    if (!isNew) {
        const Node& self = *n.kids[2];
        const bool isProperty = callee->kind == Kind::Member || callee->kind == Kind::Index;
        const bool isMethod = isProperty && self.kind == Kind::Reg && callee->kids[0]->kind == Kind::Reg &&
                              callee->kids[0]->text == self.text;
        if (!isMethod) {
            if (self.kind != Kind::Literal || self.text != "undefined") return;
            if (isProperty || (callee->kind == Kind::Name && callee->text == "eval"))
                callee = js::paren(js::node(Kind::Sequence, "", js::list(js::literal("0"), std::move(callee))));
        }
    }
    std::vector<NodePtr> args = std::move(n.kids.back()->kids);
    n = std::move(*js::call(std::move(callee), std::move(args), 0, isNew ? Kind::New : Kind::Call));
}

constexpr size_t MAX_LITERAL = 80;  // characters, about, on one line

// `"a": 1` to `a: 1`.
void unquoteKey(Node& property) {
    std::string& key = property.kids[0]->text;
    if (property.kind != Kind::Property || !property.text.empty() || key.size() < 3 || key[0] != '"') return;
    const std::string inside = key.substr(1, key.size() - 2);
    if (inside != "__proto__" && isIdentifierName(inside)) key = inside;
}

// `!(a === b)` to `a !== b`, and `!(a)` to `!a`; the printer adds what parentheses are
// needed. Long literals go on more lines. Returns the width, more than MAX_LITERAL if
// it is not on one line.
size_t simplify(NodePtr& n) {
    if (n->kind == Kind::Function) return MAX_LITERAL + 1;  // done with its own code
    size_t width = n->text.size() + 2;
    bool nested = false;
    for (auto& k : n->kids) {
        if (n->kind == Kind::Object && k->kind == Kind::Property) unquoteKey(*k);
        const size_t w = simplify(k);
        nested |= k->kind == Kind::Array || k->kind == Kind::Object || w > MAX_LITERAL;
        width += w;
    }
    // A long array of plain values stays on one line.
    if (width > MAX_LITERAL && n->kids.size() > 1 && (n->kind == Kind::Object || (n->kind == Kind::Array && nested)))
        n->number = js::ON_LINES;
    unpackArguments(*n);
    if (!isNot(*n)) return width;
    if (n->kids[0]->kind == Kind::Paren) n->kids[0] = std::move(n->kids[0]->kids[0]);
    if (const std::string opposite = oppositeOf(*n->kids[0]); !opposite.empty()) {
        n = std::move(n->kids[0]);
        n->text = opposite;
    }
    return width;
}

// Only whether it is true matters.
void simplifyTest(NodePtr& test) {
    simplify(test);
    while (isNot(*test) && isNot(*test->kids[0])) test = std::move(test->kids[0]->kids[0]);
}

bool isNegative(const Node& test) { return isNot(test) || (test.kind == Kind::Binary && (test.text == "!==" || test.text == "!=")); }

// The `if` that is all there is in a block, after a note at most.
Node* onlyIf(Node& block) {
    Lines& lines = block.kids;
    if (lines.empty() || lines.size() > 2 || lines.back()->kind != Kind::If) return nullptr;
    return lines.size() == 1 || lines[0]->kind == Kind::Note ? lines.back().get() : nullptr;
}

void improve(Node& n);

void improveIf(Node& n) {
    simplifyTest(n.kids[0]);
    improveShapes(n.kids[1]->kids);
    if (n.kids.size() < 3) return;
    // Not improveShapes(), which would make a `switch` of the end of a longer chain.
    if (onlyIf(*n.kids[2])) improve(*n.kids[2]->kids.back());
    else improveShapes(n.kids[2]->kids);
    if (isNegative(*n.kids[0]) && !onlyIf(*n.kids[2])) {
        NodePtr opposite = js::unary("!", std::move(n.kids[0]));
        simplifyTest(opposite);
        n.kids[0] = std::move(opposite);
        std::swap(n.kids[1], n.kids[2]);
    }
    if (Node* next = onlyIf(*n.kids[2])) {
        Lines& lines = n.kids[2]->kids;
        const Lines& then = next->kids[1]->kids;
        const bool repeated = !then.empty() && then[0]->kind == Kind::Note && then[0]->text == lines[0]->text;
        if (lines.size() > 1 && !repeated) next->text = "  // " + lines[0]->text;
        NodePtr otherwise = std::move(lines.back());
        n.kids[2] = std::move(otherwise);
    }
}

// ---- `if (x === 1) {...} else if (x === 2) {...} ...` to a `switch` ------------

constexpr size_t MIN_CASES = 3;

// The constant that `test` compares with `value`, or with any variable if that is
// nullptr: it becomes `value`.
NodePtr* comparedWith(Node& test, const Node*& value) {
    if (test.kind != Kind::Binary || test.text != "===") return nullptr;
    for (size_t i = 0; i < 2; i++) {
        const Node& constant = *test.kids[i];
        const Node& other = *test.kids[1 - i];
        if (constant.kind != Kind::Literal || constant.text[0] == '/') continue;
        if (other.kind != Kind::Reg && other.kind != Kind::Captured) continue;
        if (value && (value->kind != other.kind || value->number != other.number || value->text != other.text)) continue;
        value = &other;
        return &test.kids[i];
    }
    return nullptr;
}

// Whether a `break` in it is for the loop or `switch` around it.
bool breaksOut(const Node& n) {
    switch (n.kind) {
        case Kind::Break: return n.text.empty();
        case Kind::Function: case Kind::While: case Kind::DoWhile: case Kind::For: case Kind::Switch: return false;
        default: break;
    }
    for (const auto& k : n.kids) if (breaksOut(*k)) return true;
    return false;
}

bool canBeCase(const Node& body) {
    for (const auto& n : body.kids)
        if (n->kind == Kind::Line)
            for (const auto& s : n->kids) if (s->kind == Kind::Let) return false;  // the cases are one block
    return !breaksOut(body);
}

void toSwitch(NodePtr& statement) {
    const Node* value = nullptr;
    size_t cases = 0;
    Node* n = statement.get();
    for (;; n = n->kids[2].get()) {
        if (!comparedWith(*n->kids[0], value) || !canBeCase(*n->kids[1])) return;
        cases++;
        if (n->kids.size() < 3) break;
        if (n->kids[2]->kind == Kind::If) continue;
        if (!canBeCase(*n->kids[2])) return;
        break;
    }
    if (cases < MIN_CASES) return;

    auto kids = js::list(js::clone(*value));
    value = nullptr;
    NodePtr rest = std::move(statement);
    while (rest) {
        const bool isDefault = rest->kind == Kind::Block;
        NodePtr body = isDefault ? std::move(rest) : std::move(rest->kids[1]);
        NodePtr next = !isDefault && rest->kids.size() > 2 ? std::move(rest->kids[2]) : nullptr;
        if (next && js::fallsThrough(body->kids)) body->kids.push_back(js::line(js::node(Kind::Break)));
        std::vector<NodePtr> parts;
        if (!isDefault) {
            if (!rest->text.empty()) body->kids.insert(body->kids.begin(), js::note(rest->text.substr(5)));  // after "  // "
            parts.push_back(std::move(*comparedWith(*rest->kids[0], value)));
            value = nullptr;  // it goes away with the test
        }
        parts.push_back(std::move(body));
        kids.push_back(js::node(Kind::Case, isDefault ? "default" : "", std::move(parts)));
        rest = std::move(next);
    }
    statement = js::node(Kind::Switch, "", std::move(kids));
}

void improve(Node& n) {
    switch (n.kind) {
        case Kind::Note: return;
        case Kind::Line: for (auto& s : n.kids) simplify(s); return;
        case Kind::Block: improveShapes(n.kids); return;
        case Kind::Labeled: improve(*n.kids[0]); return;
        case Kind::If: improveIf(n); return;
        case Kind::While: simplifyTest(n.kids[0]); improve(*n.kids[1]); return;
        case Kind::DoWhile: improve(*n.kids[0]); simplifyTest(n.kids[1]); return;
        case Kind::For: simplify(n.kids[1]); improve(*n.kids[2]); return;
        case Kind::Try: improve(*n.kids[0]); improve(*n.kids[1]); return;
        case Kind::Switch:
            simplify(n.kids[0]);
            for (size_t i = 1; i < n.kids.size(); i++) improve(*n.kids[i]->kids.back());
            return;
        default: return;
    }
}

} // namespace

void improveShapes(Lines& code) {
    for (auto& n : code) {
        improve(*n);
        if (n->kind == Kind::If) toSwitch(n);
    }
}

} // namespace hbc
