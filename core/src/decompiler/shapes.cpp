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

void improveIf(Node& n) {
    simplifyTest(n.kids[0]);
    improveShapes(n.kids[1]->kids);
    if (n.kids.size() < 3) return;
    improveShapes(n.kids[2]->kids);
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
    for (auto& n : code) improve(*n);
}

} // namespace hbc
