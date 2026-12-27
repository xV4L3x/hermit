// The printer of the decompiler's tree: parentheses go exactly where the grammar
// of the language needs them.

#include <catch2/catch_test_macros.hpp>

#include "decompiler/ast.h"

using namespace hbc::js;

static NodePtr r(uint32_t i) { return reg(i, "r" + std::to_string(i)); }

TEST_CASE("printer: operands looser than their operator go in parentheses", "[decompiler]") {
    CHECK(print(*binary(binary(r(1), "+", r(2)), "*", r(3))) == "(r1 + r2) * r3");
    CHECK(print(*binary(binary(r(1), "*", r(2)), "+", r(3))) == "r1 * r2 + r3");
    CHECK(print(*binary(binary(r(1), "-", r(2)), "-", r(3))) == "r1 - r2 - r3");
    CHECK(print(*binary(r(1), "-", binary(r(2), "-", r(3)))) == "r1 - (r2 - r3)");
    CHECK(print(*binary(binary(r(1), "**", r(2)), "**", r(3))) == "(r1 ** r2) ** r3");
    CHECK(print(*binary(r(1), "**", binary(r(2), "**", r(3)))) == "r1 ** r2 ** r3");
    CHECK(print(*binary(unary("-", r(1)), "**", r(2))) == "(-r1) ** r2");
    CHECK(print(*binary(literal("-2"), "**", r(2))) == "(-2) ** r2");
    CHECK(print(*unary("typeof ", binary(r(1), "+", r(2)))) == "typeof (r1 + r2)");
    CHECK(print(*unary("-", unary("-", r(1)))) == "- -r1");
    CHECK(print(*unary("-", literal("-1"))) == "- -1");
    CHECK(print(*conditional(assign(r(1), r(2)), r(3), assign(r(4), r(5)))) == "(r1 = r2) ? r3 : r4 = r5");
}

TEST_CASE("printer: callees and objects", "[decompiler]") {
    CHECK(print(*member(literal("5"), "x")) == "(5).x");
    CHECK(print(*member(binary(r(1), "+", r(2)), "length")) == "(r1 + r2).length");
    CHECK(print(*member(r(1), "not a name")) == "r1[\"not a name\"]");
    CHECK(print(*call(code("() => 1"), {})) == "(() => 1)()");
    CHECK(print(*call(member(r(1), "f"), list(r(2), spread(r(3))))) == "r1.f(r2, ...r3)");
    // The parentheses decide what is constructed.
    CHECK(print(*construct(member(r(1), "C"), list(r(2)))) == "new r1.C(r2)");
    CHECK(print(*construct(call(r(1), {}), {})) == "new (r1())()");
    CHECK(print(*construct(member(call(r(1), {}), "C"), {})) == "new (r1().C)()");
    CHECK(print(*member(construct(r(1), {}), "x")) == "new r1().x");
}

TEST_CASE("printer: code with places for its parts", "[decompiler]") {
    CHECK(print(*raw("[%1, %2, %1.x]", list(r(1), r(2)))) == "[r1, r2, r1.x]");
    CHECK(print(*raw("%1.x", list(binary(r(1), "+", r(2))))) == "(r1 + r2).x");
    CHECK(print(*binary(raw("%1 ?? %2", list(r(1), r(2))), "+", r(3))) == "(r1 ?? r2) + r3");
    // Only the text of the code itself is looked at.
    CHECK(print(*raw("f(%1)", list(literal("\"%1\"")))) == "f(\"%1\")");
}

TEST_CASE("printer: statements", "[decompiler]") {
    auto s = node(Kind::If, "", list(r(1), expression(assign(r(2), r(3))), throwStatement(r(4))));
    CHECK(print(*s) == "if (r1) r2 = r3; else throw r4;");
}

TEST_CASE("negating twice gives the same test", "[decompiler]") {
    CHECK(print(*negate(r(1))) == "!(r1)");
    CHECK(print(*negate(negate(r(1)))) == "r1");
    CHECK(print(*negate(binary(r(1), "<", r(2)))) == "!(r1 < r2)");
    for (uint32_t mask = 0; mask < 512; mask++) {
        const std::string text = print(*typeIs(r(1), mask));
        CHECK(print(*negate(negate(typeIs(r(1), mask)))) == text);
    }
    // undefined, or anything but undefined
    CHECK(print(*typeIs(r(1), 1)) == "typeof r1 === \"undefined\"");
    CHECK(print(*negate(typeIs(r(1), 510))) == "typeof r1 === \"undefined\"");
}

TEST_CASE("a copy shares nothing with the original", "[decompiler]") {
    auto original = binary(r(1), "+", r(2));
    auto copy = clone(*original);
    original->kids[0]->text = "changed";
    CHECK(print(*copy) == "r1 + r2");
}

static std::vector<NodePtr> does(uint32_t i) { return list(line(expression(assign(r(i), literal("1"))))); }

TEST_CASE("printer: statements with blocks", "[decompiler]") {
    auto otherwise = node(Kind::If, "", list(r(1), block(does(2)), block(does(3))));
    CHECK(printLines(list(std::move(otherwise)), 1) ==
          "  if (r1) {\n    r2 = 1;\n  } else {\n    r3 = 1;\n  }\n");

    auto loop = node(Kind::DoWhile, "", list(block(list(line(node(Kind::Continue, "L1")))), r(1)));
    CHECK(printLines(list(node(Kind::Labeled, "L1", list(std::move(loop)))), 0) ==
          "L1: do {\n  continue L1;\n} while (r1);\n");

    CHECK(printLines(list(node(Kind::For, "of", list(r(1), r(2), block()))), 0) == "for (r1 of r2) {\n}\n");
    CHECK(printLines(list(node(Kind::Try, "e", list(block(does(1)), block(does(2))))), 0) ==
          "try {\n  r1 = 1;\n} catch (e) {\n  r2 = 1;\n}\n");

    auto one = node(Kind::Case, "", list(literal("1"), literal("2"), block(does(2))));
    auto rest = node(Kind::Case, "default", list(block(list(note("nothing")))));
    CHECK(printLines(list(node(Kind::Switch, "", list(r(1), std::move(one), std::move(rest)))), 0) ==
          "switch (r1) {\n  case 1:\n  case 2:\n    r2 = 1;\n  default:\n    // nothing\n}\n");
}

TEST_CASE("printer: every line of a nested function is indented", "[decompiler]") {
    auto s = line(expression(assign(r(1), node(Kind::Function, "function() {", list(block(list(line(node(Kind::Return, "", list(literal("1")))))))))));
    s->text = "  // f";
    CHECK(printLines(list(std::move(s)), 1) == "  r1 = function() {\n    return 1;\n  };  // f\n");
}

TEST_CASE("printer: yield", "[decompiler]") {
    CHECK(print(*assign(r(1), yield("yield ", r(2)))) == "r1 = yield r2");
    CHECK(print(*binary(yield("yield ", r(1)), "+", r(2))) == "(yield r1) + r2");
}

TEST_CASE("only a jump leaves, whatever a variable is called", "[decompiler]") {
    CHECK(leaves(list(line(node(Kind::Return, "", list(r(1)))))));
    CHECK(leaves(list(line(node(Kind::Break)))));
    CHECK_FALSE(leaves({}));
    CHECK_FALSE(leaves(list(line(expression(assign(name("returnCode"), r(1)))))));
    // The jump is inside: the code after the block can run.
    CHECK_FALSE(leaves(list(node(Kind::If, "", list(r(1), block(list(line(node(Kind::Return)))))))));
}

static NodePtr returning(const char* head, NodePtr value) {
    return node(Kind::Function, head, list(block(list(line(node(Kind::Return, "", list(std::move(value))))))));
}

TEST_CASE("printer: functions and classes inside other code", "[decompiler]") {
    // The line break inside a template literal is part of its value: no indentation.
    auto inner = line(expression(assign(r(1), returning("function() {", code("`a\nb`")))));
    CHECK(printLines(list(node(Kind::If, "", list(r(2), block(list(std::move(inner)))))), 0) ==
          "if (r2) {\n  r1 = function() {\n    return `a\nb`;\n  };\n}\n");

    auto made = node(Kind::Class, "class A", list(returning("constructor() {", r(1)), r(2)));
    CHECK(printLines(list(line(expression(assign(r(3), std::move(made))))), 1) ==
          "  r3 = class A extends r2 {\n    constructor() {\n      return r1;\n    }\n  };\n");

    auto method = object(list(node(Kind::Method, "", list(literal("\"a b\""), returning("() {", r(1))))));
    CHECK(print(*member(paren(std::move(method)), "a b")) == "({\"a b\"() {\n  return r1;\n}})[\"a b\"]");

    CHECK(print(*call(returning("function() {", r(1)), {})) == "(function() {\n  return r1;\n})()");
    CHECK(print(*raw("x = %a", list(returning("() => {", r(1))))) == "x = () => {\n  return r1;\n}");
}

TEST_CASE("a word is found in any text, but only whole", "[decompiler]") {
    auto s = assign(r(12), member(name("module"), "value"));
    CHECK(mentions(*s, "value"));
    CHECK(mentions(*s, "r12"));
    CHECK_FALSE(mentions(*s, "r1"));
    CHECK_FALSE(mentions(*s, "val"));
}
