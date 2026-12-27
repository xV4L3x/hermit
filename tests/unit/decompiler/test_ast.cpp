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
    CHECK(print(*call(function("() => 1"), {})) == "(() => 1)()");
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
