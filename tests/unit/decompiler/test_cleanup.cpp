#include <catch2/catch_test_macros.hpp>
#include "decompiler/cleanup.h"

using namespace hbc;
using namespace hbc::js;

namespace {

const std::vector<std::string> NAMES = {"r0", "r1", "r2", "param_0", "r4"};
const std::vector<std::string> PARAMS = {"param_0", "param_1"};

NodePtr r(uint32_t i) { return reg(i, NAMES[i]); }
NodePtr set(uint32_t to, NodePtr value) { return line(expression(assign(r(to), std::move(value)))); }
NodePtr use(NodePtr value) { return line(expression(call(name("f"), list(std::move(value))))); }
NodePtr ret(NodePtr value) { return line(node(Kind::Return, "", list(std::move(value)))); }

std::string clean(Lines code, bool strict = true, bool derived = false) {
    cleanUp(code, {NAMES, PARAMS, strict, derived});
    return printLines(code, 0);
}

} // namespace

TEST_CASE("clean view: constants and copies go where they are used", "[decompiler]") {
    CHECK(clean(list(set(0, literal("5")), use(r(0)), ret(r(0)))) == "f(5);\nreturn 5;\n");
    CHECK(clean(list(set(0, r(1)), set(2, r(0)), ret(r(2)))) == "return r1;\n");
    CHECK(clean(list(set(0, name("param_1")), ret(member(r(0), "x")))) == "return param_1.x;\n");
    // Two reads of a regular expression are the same object.
    CHECK(clean(list(set(0, literal("/a/g")), use(r(0)), ret(r(0)))) == "r0 = /a/g;\nf(r0);\nreturn r0;\n");
    // The name of a parameter is kept.
    CHECK(clean(list(set(3, r(1)), use(r(3)), ret(r(3)))) == "param_0 = r1;\nf(param_0);\nreturn param_0;\n");
}

TEST_CASE("clean view: a value is not used after its source changed", "[decompiler]") {
    CHECK(clean(list(set(0, r(1)), set(1, call(name("g"), {})), ret(binary(r(0), "+", r(1))))) ==
          "r0 = r1;\nr1 = g();\nreturn r0 + r1;\n");
    // Swap: r1 is not read again.
    CHECK(clean(list(set(2, r(0)), set(0, r(1)), set(1, r(2)), ret(binary(r(0), "-", r(1))))) ==
          "r2 = r0;\nr0 = r1;\nreturn r0 - r2;\n");
    auto step = line(expression(postfix(r(0), "++")));
    CHECK(clean(list(set(0, literal("1")), std::move(step), ret(r(0)))) == "r0 = 1;\nr0++;\nreturn r0;\n");
}

TEST_CASE("clean view: what other blocks may need stays", "[decompiler]") {
    auto then = node(Kind::If, "", list(r(0), block(list(use(r(0))))));
    CHECK(clean(list(set(0, literal("1")), std::move(then), ret(r(0)))) ==
          "r0 = 1;\nif (1) {\n  f(r0);\n}\nreturn r0;\n");
    auto loop = node(Kind::While, "", list(r(0), block(list(set(0, literal("0")))))) ;
    CHECK(clean(list(set(0, literal("1")), std::move(loop))) == "r0 = 1;\nwhile (r0) {\n  r0 = 0;\n}\n");
    auto attempt = node(Kind::Try, "e", list(block(list(set(0, literal("1")), use(r(1)), set(0, literal("2")))),
                                             block(list(use(r(0))))));
    CHECK(clean(list(std::move(attempt))) ==
          "try {\n  r0 = 1;\n  f(r1);\n  r0 = 2;\n} catch (e) {\n  f(r0);\n}\n");
}

TEST_CASE("clean view: arguments and this", "[decompiler]") {
    auto code = [] {
        auto change = line(expression(assign(index(name("arguments"), literal("0")), literal("1"))));
        return list(set(0, name("param_0")), std::move(change), ret(r(0)));
    };
    CHECK(clean(code(), true) == "arguments[0] = 1;\nreturn param_0;\n");
    CHECK(clean(code(), false) == "r0 = param_0;\narguments[0] = 1;\nreturn r0;\n");
    CHECK(clean(list(set(0, name("this")), ret(r(0)))) == "return this;\n");
    CHECK(clean(list(set(0, name("this")), ret(r(0))), true, true) == "r0 = this;\nreturn r0;\n");
}

TEST_CASE("clean view: code with registers in its text", "[decompiler]") {
    CHECK(clean(list(set(0, literal("5")), ret(raw("%1?.x", list(r(0)))))) == "return (5)?.x;\n");
    CHECK(clean(list(set(0, literal("5")), ret(raw("[%1, %1]", list(r(0)))))) == "r0 = 5;\nreturn [r0, r0];\n");
    auto next = line(node(Kind::Raw, "for (%1 in %2) g(%1);", list(r(0), r(1)), 1));
    CHECK(clean(list(set(0, literal("5")), set(1, r(2)), std::move(next), ret(r(0)))) ==
          "r0 = 5;\nr1 = r2;\nfor (r0 in r1) g(r0);\nreturn r0;\n");
    // The registers of another function.
    auto inner = node(Kind::Function, "function() {", list(block(list(ret(r(0))))));
    auto code = list(set(0, literal("5")), ret(std::move(inner)));
    cleanUp(code, {NAMES, PARAMS, true, false});
    CHECK(registersIn(code).empty());
    CHECK(printLines(code, 0) == "return function() {\n  return r0;\n};\n");
}
