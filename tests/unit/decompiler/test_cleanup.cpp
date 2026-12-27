#include <catch2/catch_test_macros.hpp>
#include "decompiler/cleanup.h"
#include "decompiler/expression.h"
#include "decompiler/names.h"

#include <regex>

using namespace hbc;
using namespace hbc::js;

namespace {

const std::vector<std::string> NAMES = {"r0", "r1", "r2", "param_0", "r4"};
const std::vector<std::string> PARAMS = {"param_0", "param_1"};

NodePtr r(uint32_t i) { return reg(i, NAMES[i]); }
NodePtr set(uint32_t to, NodePtr value) { return line(expression(assign(r(to), std::move(value)))); }
NodePtr use(NodePtr value) { return line(expression(call(name("f"), list(std::move(value))))); }
NodePtr ret(NodePtr value) { return line(node(Kind::Return, "", list(std::move(value)))); }

std::string cleanDeclared(Lines code, bool strict = true, bool derived = false) {
    NameSet taken;
    cleanUp(code, {NAMES, PARAMS, strict, derived}, taken);
    return printLines(code, 0);
}
// Without the declarations, which have a test of their own.
std::string clean(Lines code, bool strict = true, bool derived = false) {
    static const std::regex ALONE(" *let [^=\\n]*;\\n"), WITH_VALUE("(const|let) ");
    return std::regex_replace(std::regex_replace(cleanDeclared(std::move(code), strict, derived), ALONE, ""), WITH_VALUE, "");
}

} // namespace

TEST_CASE("clean view: constants and copies go where they are used", "[decompiler]") {
    CHECK(clean(list(set(0, literal("5")), use(r(0)), ret(r(0)))) == "f(5);\nreturn 5;\n");
    CHECK(clean(list(set(0, r(1)), set(2, r(0)), ret(r(2)))) == "return r1;\n");
    CHECK(clean(list(set(0, name("param_1")), ret(member(r(0), "x")))) == "return param_1.x;\n");
    // Two reads of a regular expression are the same object.
    CHECK(clean(list(set(0, literal("/a/g")), use(r(0)), ret(r(0)))) == "r0 = /a/g;\nf(r0);\nreturn r0;\n");
    // Another value in the register of a parameter is not the parameter.
    CHECK(clean(list(set(3, r(1)), use(r(3)), ret(r(3)))) == "f(r1);\nreturn r1;\n");
}

TEST_CASE("clean view: a value is not used after its source changed", "[decompiler]") {
    CHECK(clean(list(set(0, r(1)), set(1, call(name("g"), {})), ret(array(list(r(0), r(1), r(1)))))) ==
          "r0 = r1;\nr1 = g();\nreturn [r0, r1, r1];\n");
    // Swap: r1 is not read again.
    CHECK(clean(list(set(2, r(0)), set(0, r(1)), set(1, r(2)), ret(array(list(r(0), r(1), r(0), r(1)))))) ==
          "r2 = r0;\nr0 = r1;\nreturn [r0, r2, r0, r2];\n");
    auto step = line(expression(postfix(r(0), "++")));
    CHECK(clean(list(set(0, literal("1")), std::move(step), ret(r(0)))) == "r0 = 1;\nr0++;\nreturn r0;\n");
}

TEST_CASE("clean view: what other blocks may need stays", "[decompiler]") {
    auto then = node(Kind::If, "", list(r(0), block(list(use(r(0))))));
    CHECK(clean(list(set(0, literal("1")), std::move(then), ret(r(0)))) ==
          "if (1) {\n  f(1);\n}\nreturn 1;\n");
    auto loop = node(Kind::While, "", list(r(0), block(list(set(0, literal("0")))))) ;
    CHECK(clean(list(set(0, literal("1")), std::move(loop))) == "r0 = 1;\nwhile (r0) {\n  r0 = 0;\n}\n");
    // Any call can throw: the `catch` reads what was there before it.
    auto attempt = node(Kind::Try, "e", list(block(list(set(0, literal("1")), use(r(1)), set(0, literal("2")))),
                                             block(list(use(r(0))))));
    CHECK(clean(list(std::move(attempt))) ==
          "try {\n  r0 = 1;\n  f(r1);\n} catch (e) {\n  f(r0);\n}\n");
}

TEST_CASE("clean view: arguments and this", "[decompiler]") {
    auto code = [] {
        auto change = line(expression(assign(index(name("arguments"), literal("0")), literal("1"))));
        return list(set(0, name("param_0")), std::move(change), ret(r(0)));
    };
    CHECK(clean(code(), true) == "arguments[0] = 1;\nreturn param_0;\n");
    CHECK(clean(code(), false) == "r0 = param_0;\narguments[0] = 1;\nreturn r0;\n");
    CHECK(clean(list(set(0, name("this")), ret(r(0)))) == "return this;\n");
    CHECK(clean(list(set(0, name("this")), ret(array(list(r(0), r(0))))), true, true) == "r0 = this;\nreturn [r0, r0];\n");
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
    NameSet taken;
    cleanUp(code, {NAMES, PARAMS, true, false}, taken);
    CHECK(registersIn(code).empty());
    CHECK(printLines(code, 0) == "return function() {\n  return r0;\n};\n");
}

TEST_CASE("clean view: assignments that nothing reads, across blocks", "[decompiler]") {
    auto g = [] { return call(name("g"), {}); };
    auto jump = [](Kind kind, const char* label = "") { return line(node(kind, label)); };

    // Only one branch reads it, or none.
    CHECK(clean(list(set(0, g()), node(Kind::If, "", list(r(1), block(list(ret(r(0)))))), ret(r(2)))) ==
          "r0 = g();\nif (r1) {\n  return r0;\n}\nreturn r2;\n");
    CHECK(clean(list(set(0, r(4)), node(Kind::If, "", list(r(1), block(list(set(0, g()), use(r(0)))), block(list(use(r(2)))))))) ==
          "if (r1) {\n  f(g());\n} else {\n  f(r2);\n}\n");
    // What the value does stays; reading a property can run a getter.
    CHECK(clean(list(set(0, g()), set(0, member(r(1), "x")))) == "g();\nr0 = r1.x;\n");
    // A chain, and an `if` left with nothing in it.
    CHECK(clean(list(set(0, member(r(1), "x")), set(2, unary("!", r(0))),
                     node(Kind::If, "", list(r(2), block(list(set(4, r(1))))))))
          == "r0 = r1.x;\n");
    CHECK(clean(list(node(Kind::If, "", list(r(1), block(list(set(0, r(2)))), block(list(use(r(2)))))))) ==
          "if (!r1) {\n  f(r2);\n}\n");

    // Read by the next turn: r0 through r2, two turns later.
    CHECK(clean(list(node(Kind::While, "", list(literal("true"),
                     block(list(use(r(2)), set(2, call(name("h"), list(r(0)))), set(0, g()))))))) ==
          "while (true) {\n  f(r2);\n  r2 = h(r0);\n  r0 = g();\n}\n");
    // `continue` goes to the test, `break` does not.
    CHECK(clean(list(node(Kind::DoWhile, "", list(block(list(
              node(Kind::If, "", list(r(1), block(list(set(0, g()), jump(Kind::Continue))))),
              set(0, g()), jump(Kind::Break))), r(0))))) ==
          "do {\n  if (r1) {\n    r0 = g();\n    continue;\n  }\n  g();\n  break;\n} while (r0);\n");
    // Out of a labeled block, over the code that would have overwritten it.
    CHECK(clean(list(node(Kind::Labeled, "L1", list(block(list(
              set(0, g()), node(Kind::If, "", list(r(1), block(list(jump(Kind::Break, "L1"))))), set(0, r(2)))))), ret(r(0)))) ==
          "L1: {\n  r0 = g();\n  if (r1) {\n    break L1;\n  }\n  r0 = r2;\n}\nreturn r0;\n");
    // Falling through to the next case.
    auto oneCase = [](const char* value, Lines body) { return node(Kind::Case, "", list(literal(value), block(std::move(body)))); };
    CHECK(clean(list(node(Kind::Switch, "", list(r(1), oneCase("1", list(set(0, g()), set(2, g()))),
                                                oneCase("2", list(use(r(0)), jump(Kind::Break))))))) ==
          "switch (r1) {\n  case 1:\n    r0 = g();\n    g();\n  case 2:\n    f(r0);\n    break;\n}\n");
    // The variable of a `for` is written at each turn, but not if there is none.
    CHECK(clean(list(set(0, g()), node(Kind::For, "of", list(r(0), r(1), block(list(use(r(0)))))), ret(r(0)))) ==
          "r0 = g();\nfor (r0 of r1) {\n  f(r0);\n}\nreturn r0;\n");
}

TEST_CASE("clean view: exceptions", "[decompiler]") {
    auto g = [] { return call(name("g"), {}); };
    // An exception in a `catch` goes to the `try` around it.
    auto inner = node(Kind::Try, "e", list(block(list(use(r(1)))), block(list(set(0, g()), use(r(2)), set(0, g())))));
    CHECK(clean(list(node(Kind::Try, "e", list(block(list(std::move(inner))), block(list(use(r(0)))))))) ==
          "try {\n  try {\n    f(r1);\n  } catch (e) {\n    r0 = g();\n    f(r2);\n    g();\n  }\n} catch (e) {\n  f(r0);\n}\n");
    // The parameter of the `catch` hides the register.
    CHECK(clean(list(set(0, r(1)), node(Kind::Try, "r0", list(block(list(use(r(2)))), block(list(use(r(0)))))))) ==
          "try {\n  f(r2);\n} catch (error) {\n  f(error);\n}\n");
    auto caught = node(Kind::Name, "caught", {}, CAUGHT);
    CHECK(clean(list(node(Kind::Try, "caught", list(block(list(use(r(2)))), block(list(set(0, std::move(caught)))))))) ==
          "try {\n  f(r2);\n} catch (caught) {\n}\n");
}

TEST_CASE("clean view: values go into other blocks", "[decompiler]") {
    auto g = [] { return call(name("g"), {}); };
    auto when = [](Lines then) { return node(Kind::If, "", list(r(4), block(std::move(then)))); };
    auto leave = [](Kind kind, const char* label = "") { return line(node(kind, label)); };

    // After an `if` that assigns it, unless that branch does not come back.
    CHECK(clean(list(set(0, literal("1")), when(list(set(0, g()))), ret(r(0)))) ==
          "r0 = 1;\nif (r4) {\n  r0 = g();\n}\nreturn r0;\n");
    CHECK(clean(list(set(0, literal("1")), when(list(set(0, g()), ret(r(0)))), ret(r(0)))) ==
          "if (r4) {\n  return g();\n}\nreturn 1;\n");
    // What a branch learns is not known after it; nor is a copy whose source it assigns.
    CHECK(clean(list(set(0, g()), when(list(set(0, literal("1")), use(r(0)))), ret(r(0)))) ==
          "r0 = g();\nif (r4) {\n  r0 = 1;\n  f(1);\n}\nreturn r0;\n");
    CHECK(clean(list(set(0, r(1)), when(list(set(1, g()), use(r(1)))), ret(r(0)))) ==
          "r0 = r1;\nif (r4) {\n  f(g());\n}\nreturn r0;\n");

    // In a loop: only what no turn assigns, also in the test.
    CHECK(clean(list(set(0, literal("1")), set(2, literal("2")),
                     node(Kind::While, "", list(binary(r(0), "<", r(2)), block(list(use(r(0)), set(0, g()))))), ret(r(2)))) ==
          "r0 = 1;\nwhile (r0 < 2) {\n  f(r0);\n  r0 = g();\n}\nreturn 2;\n");
    CHECK(clean(list(set(1, literal("1")), node(Kind::For, "of", list(r(1), r(1), block(list(use(r(1)))))), ret(r(1)))) ==
          "r1 = 1;\nfor (r1 of 1) {\n  f(r1);\n}\nreturn r1;\n");
    // The test of a do-while follows the end of the body, or a `continue`.
    auto repeat = [&](Lines first) {
        first.push_back(set(0, literal("1")));
        return node(Kind::DoWhile, "", list(block(std::move(first)), binary(r(2), "<", r(0))));
    };
    CHECK(clean(list(repeat(list(use(r(1)))))) == "do {\n  f(r1);\n} while (r2 < 1);\n");
    CHECK(clean(list(repeat(list(when(list(set(0, g()), leave(Kind::Continue))))))) ==
          "do {\n  if (r4) {\n    r0 = g();\n    continue;\n  }\n  r0 = 1;\n} while (r2 < r0);\n");

    // A `break` brings along what was assigned before it.
    CHECK(clean(list(set(0, literal("1")), node(Kind::Labeled, "L1", list(block(list(
              when(list(set(0, g()), leave(Kind::Break, "L1"))), use(r(0)))))), ret(r(0)))) ==
          "r0 = 1;\nL1: {\n  if (r4) {\n    r0 = g();\n    break L1;\n  }\n  f(1);\n}\nreturn r0;\n");

    // The `catch` can start after any part of the `try`, and hides its parameter.
    CHECK(clean(list(set(0, literal("1")), set(2, literal("2")), node(Kind::Try, "e", list(
              block(list(use(r(0)), set(0, g()), use(r(0)))), block(list(ret(binary(r(0), "+", r(2)))))))  )) ==
          "r0 = 1;\ntry {\n  f(1);\n  r0 = g();\n  f(r0);\n} catch (e) {\n  return r0 + 2;\n}\n");
    CHECK(clean(list(set(0, literal("1")), node(Kind::Try, "r0", list(block(list(use(r(0)))), block(list(use(r(0)))))))) ==
          "try {\n  f(1);\n} catch (error) {\n  f(error);\n}\n");

    // A case can be reached from the one above.
    auto oneCase = [](const char* value, Lines body) { return node(Kind::Case, "", list(literal(value), block(std::move(body)))); };
    CHECK(clean(list(set(0, literal("1")), node(Kind::Switch, "", list(r(1),
              oneCase("1", list(set(0, g()))), oneCase("2", list(use(r(0)), leave(Kind::Break))),
              oneCase("3", list(use(r(0)))))))) ==
          "r0 = 1;\nswitch (r1) {\n  case 1:\n    r0 = g();\n  case 2:\n    f(r0);\n    break;\n  case 3:\n    f(1);\n}\n");
}

TEST_CASE("clean view: expressions go into the statement that uses them", "[decompiler]") {
    auto g = [] { return call(name("g"), {}); };
    auto h = [] { return call(name("h"), {}); };
    auto x = [](uint32_t of) { return member(r(of), "x"); };
    auto store = [](NodePtr target, NodePtr value) { return line(expression(assign(std::move(target), std::move(value)))); };

    CHECK(clean(list(set(0, x(1)), set(2, binary(r(0), "+", literal("1"))), ret(r(2)))) == "return r1.x + 1;\n");
    CHECK(clean(list(set(0, g()), store(x(1), r(0)))) == "r1.x = g();\n");
    CHECK(clean(list(set(0, binary(r(1), "<", r(2))), node(Kind::If, "", list(r(0), block(list(use(r(1)))))))) ==
          "if (r1 < r2) {\n  f(r1);\n}\n");
    // Read twice, or by something else later.
    CHECK(clean(list(set(0, g()), ret(binary(r(0), "+", r(0))))) == "r0 = g();\nreturn r0 + r0;\n");
    CHECK(clean(list(set(0, g()), use(r(0)), ret(r(0)))) == "r0 = g();\nf(r0);\nreturn r0;\n");

    // Two calls: only if they stay in order.
    auto both = [&](uint32_t first, uint32_t second) {
        return clean(list(set(0, g()), set(2, h()), ret(call(name("f"), list(r(first), r(second))))));
    };
    CHECK(both(0, 2) == "return f(g(), h());\n");
    CHECK(both(2, 0) == "r0 = g();\nreturn f(h(), r0);\n");
    // Not past a store, nor after a register it reads changed; an object can wait.
    CHECK(clean(list(set(0, x(1)), store(x(2), literal("1")), ret(r(0)))) == "r0 = r1.x;\nr2.x = 1;\nreturn r0;\n");
    CHECK(clean(list(set(0, unary("!", r(1))), set(1, g()), ret(array(list(r(0), r(1), r(1)))))) ==
          "r0 = !r1;\nr1 = g();\nreturn [r0, r1, r1];\n");
    CHECK(clean(list(set(0, unary("!", r(1))), set(1, g()), ret(binary(r(0), "===", r(1))))) == "return !r1 === g();\n");
    CHECK(clean(list(set(0, object({})), use(r(1)), ret(r(0)))) == "f(r1);\nreturn {};\n");
    // A variable that others can assign: past a read of another one, not past a call.
    auto captured = [](uint32_t which) { return node(Kind::Captured, "c" + std::to_string(which), {}, which); };
    CHECK(clean(list(set(0, captured(1)), set(2, captured(2)), ret(array(list(r(2), r(0)))))) == "return [c2, c1];\n");
    CHECK(clean(list(set(0, captured(1)), use(r(1)), ret(r(0)))) == "r0 = c1;\nf(r1);\nreturn r0;\n");
    // Where it may not run.
    CHECK(clean(list(set(0, g()), ret(conditional(r(1), r(0), r(2))))) == "r0 = g();\nreturn r1 ? r0 : r2;\n");
    CHECK(clean(list(set(0, g()), node(Kind::While, "", list(r(0), block(list(use(r(1)))))))) ==
          "r0 = g();\nwhile (r0) {\n  f(r1);\n}\n");
}

TEST_CASE("clean view: joined expressions keep their meaning", "[decompiler]") {
    auto g = [] { return call(name("g"), {}); };
    auto x = [](uint32_t of) { return member(r(of), "x"); };

    // Not a method, nor a direct eval.
    CHECK(clean(list(set(0, x(1)), ret(call(r(0), {})))) == "return (0, r1.x)();\n");
    CHECK(clean(list(set(0, node(Kind::Name, "eval", {}, GLOBAL)), ret(call(r(0), list(r(1)))))) == "return (0, eval)(r1);\n");
    CHECK(clean(list(set(0, x(1)), ret(construct(r(0), {})))) == "return new r1.x();\n");
    // No error for a missing global.
    CHECK(clean(list(set(0, node(Kind::Name, "gone", {}, GLOBAL)), ret(unary("typeof ", r(0))))) ==
          "r0 = gone;\nreturn typeof r0;\n");

    // With an explicit `this`: a method if it comes from there. If not, `.call` would
    // fail before the argument is computed.
    auto withThis = [&](uint32_t self) {
        auto made = call(member(r(0), "call"), list(r(self), r(2)));
        made->number = EXPLICIT_THIS;
        return clean(list(set(0, x(1)), set(2, g()), ret(std::move(made))));
    };
    CHECK(withThis(1) == "return r1.x(g());\n");
    CHECK(withThis(4) == "r0 = r1.x;\nr2 = g();\nreturn r0.call(r4, r2);\n");

    // A `{` can't start a statement.
    CHECK(clean(list(set(0, object({})), line(expression(assign(x(0), r(1)))))) == "({}).x = r1;\n");
    // A function takes the name of a variable, not of a property.
    auto function = [] {
        return paren(node(Kind::Sequence, "", list(literal("0"), node(Kind::Function, "function() {", list(block())))));
    };
    CHECK(clean(list(set(0, function()), use(r(0)))) == "f(function() {\n});\n");
    CHECK(clean(list(set(0, function()), line(expression(assign(name("c"), r(0)))))) == "c = (0, function() {\n});\n");

    // What a `catch` reads is there when the exception comes.
    auto attempt = [&](Lines body) {
        return clean(list(node(Kind::Try, "e", list(block(std::move(body)), block(list(ret(r(2))))))));
    };
    CHECK(attempt(list(set(0, g()), set(2, x(1)), use(r(0)))) == "try {\n  r0 = g();\n  r2 = r1.x;\n  f(r0);\n} catch (e) {\n  return r2;\n}\n");
    CHECK(attempt(list(set(2, g()), use(r(2)))) == "try {\n  r2 = g();\n  f(r2);\n} catch (e) {\n  return r2;\n}\n");

    // The test of a do-while is outside of the block, where a `let` is not seen.
    auto repeat = [&](NodePtr value) {
        return clean(list(node(Kind::DoWhile, "", list(block(list(use(r(1)), set(0, std::move(value)))), r(0)))));
    };
    CHECK(repeat(x(1)) == "do {\n  f(r1);\n} while (r1.x);\n");
    CHECK(repeat(node(Kind::Captured, "c")) == "do {\n  f(r1);\n  r0 = c;\n} while (r0);\n");

    // Comments follow, unless the code says the same.
    auto noted = set(0, x(1));
    noted->text = "  // r1.x, here";
    CHECK(clean(list(std::move(noted), use(r(0)))) == "f(r1.x);  // here\n");
}

TEST_CASE("clean view: else if, and tests without needless negations", "[decompiler]") {
    auto when = [](NodePtr test, Lines then, Lines otherwise = {}) {
        auto kids = list(std::move(test), block(std::move(then)));
        if (!otherwise.empty()) kids.push_back(block(std::move(otherwise)));
        return node(Kind::If, "", std::move(kids));
    };
    auto equal = [](const char* op) { return binary(r(0), op, r(1)); };

    CHECK(clean(list(when(r(0), list(use(r(0))), list(when(r(1), list(use(r(1))), list(use(r(2)))))))) ==
          "if (r0) {\n  f(r0);\n} else if (r1) {\n  f(r1);\n} else {\n  f(r2);\n}\n");
    // Something else in the `else`.
    CHECK(clean(list(when(r(0), list(use(r(0))), list(when(r(1), list(use(r(1)))), use(r(2)))))) ==
          "if (r0) {\n  f(r0);\n} else {\n  if (r1) {\n    f(r1);\n  }\n  f(r2);\n}\n");
    // The line number stays.
    CHECK(clean(list(when(r(0), list(use(r(0))), list(note("line 7"), when(r(1), list(use(r(1)))))))) ==
          "if (r0) {\n  f(r0);\n} else if (r1) {  // line 7\n  f(r1);\n}\n");

    CHECK(clean(list(when(negate(equal("===")), list(use(r(2)))))) == "if (r0 !== r1) {\n  f(r2);\n}\n");
    CHECK(clean(list(ret(negate(equal("!="))))) == "return r0 == r1;\n");
    // Not the same with NaN.
    CHECK(clean(list(when(negate(equal("<")), list(use(r(2)))))) == "if (!(r0 < r1)) {\n  f(r2);\n}\n");
    // `!!x` is x in a test only.
    CHECK(clean(list(when(unary("!", unary("!", r(0))), list(use(r(2)))))) == "if (r0) {\n  f(r2);\n}\n");
    CHECK(clean(list(ret(unary("!", unary("!", r(0)))))) == "return !!r0;\n");
    // The branch of a positive test goes first, unless an `else if` would be lost.
    CHECK(clean(list(when(negate(r(0)), list(use(r(1))), list(use(r(2)))))) ==
          "if (r0) {\n  f(r2);\n} else {\n  f(r1);\n}\n");
    CHECK(clean(list(when(negate(r(0)), list(use(r(1))), list(when(r(1), list(use(r(2)))))))) ==
          "if (!r0) {\n  f(r1);\n} else if (r1) {\n  f(r2);\n}\n");
}

TEST_CASE("clean view: object and array literals", "[decompiler]") {
    auto g = [] { return call(name("g"), {}); };
    auto put = [](NodePtr target, NodePtr value, uint32_t kind = DEFINES) {
        auto store = assign(std::move(target), std::move(value));
        store->number = kind;
        return line(expression(std::move(store)));
    };
    auto a = [] { return member(r(0), "a"); };
    auto b = [] { return member(r(0), "b"); };
    auto literals = [](std::vector<NodePtr> properties) { return set(0, object(std::move(properties))); };
    auto null = [](const char* key) { return property(literal(key), literal("null")); };

    CHECK(clean(list(literals({}), put(a(), g()), put(b(), r(1)), ret(r(0)))) == "return {a: g(), b: r1};\n");
    // An assignment can find a setter, unless the object has the property.
    CHECK(clean(list(literals({}), put(a(), g(), 0), ret(r(0)))) == "r0 = {};\nr0.a = g();\nreturn r0;\n");
    CHECK(clean(list(literals(list(null("\"a\""), null("\"b\""))), put(a(), g(), 0), ret(r(0)))) == "return {a: g(), b: null};\n");
    // In the order of the assignments.
    CHECK(clean(list(literals(list(null("\"a\""), null("\"b\""))), put(b(), g()), put(a(), call(name("h"), {})), ret(r(0)))) ==
          "r0 = {a: null, b: g()};\nr0.a = h();\nreturn r0;\n");
    CHECK(clean(list(literals(list(null("\"a\""), null("\"b\""))), put(b(), g()), put(a(), r(1)), ret(r(0)))) ==
          "return {a: r1, b: g()};\n");
    // Something else could have seen it, or it is not the same object any more.
    CHECK(clean(list(literals({}), use(r(0)), put(a(), r(1)), ret(r(0)))) == "r0 = {};\nf(r0);\nr0.a = r1;\nreturn r0;\n");
    CHECK(clean(list(literals({}), put(a(), r(0)), ret(r(0)))) == "r0 = {};\nr0.a = r0;\nreturn r0;\n");
    CHECK(clean(list(literals({}), put(member(r(0), "__proto__"), r(1)), ret(r(0)))) == "r0 = {};\nr0.__proto__ = r1;\nreturn r0;\n");
    CHECK(clean(list(literals({}), use(r(1)), put(a(), r(2)), ret(r(0)))) == "f(r1);\nreturn {a: r2};\n");
    // A `catch` would see the object without the last property.
    CHECK(clean(list(node(Kind::Try, "e", list(block(list(literals({}), put(a(), g()))), block(list(ret(r(0)))))))) ==
          "try {\n  r0 = {};\n  r0.a = g();\n} catch (e) {\n  return r0;\n}\n");

    auto at = [](const char* i) { return index(r(0), literal(i)); };
    CHECK(clean(list(set(0, array({})), put(at("0"), g()), put(at("1"), r(1)), ret(r(0)))) == "return [g(), r1];\n");
    CHECK(clean(list(set(0, array({})), put(at("1"), r(1)), ret(r(0)))) == "r0 = [];\nr0[1] = r1;\nreturn r0;\n");
    CHECK(clean(list(set(0, array(list(spread(r(1))))), put(at("0"), r(2)), ret(r(0)))) == "r0 = [...r1];\nr0[0] = r2;\nreturn r0;\n");

    // The name of the property is not the one of the function, or is.
    auto function = [] { return node(Kind::Function, "function() {", list(block())); };
    auto nameless = paren(node(Kind::Sequence, "", list(literal("0"), function())));
    CHECK(clean(list(literals({}), put(a(), std::move(nameless)), ret(r(0)))) == "return {a: (0, function() {\n})};\n");
    auto named = member(paren(object(list(property(name("a"), function())))), "a");
    CHECK(clean(list(literals({}), put(a(), std::move(named)), ret(r(0)))) == "return {a: function() {\n}};\n");
    // Long ones take more lines.
    const std::string text = "\"" + std::string(50, 'x') + "\"";
    CHECK(clean(list(literals({}), put(a(), literal(text)), put(b(), literal(text)), ret(r(0)))) ==
          "return {\n  a: " + text + ",\n  b: " + text + "\n};\n");
}

TEST_CASE("clean view: a chain of tests as a switch", "[decompiler]") {
    // if (r1 === 1) {bodies[0]} else if (r1 === 2) {bodies[1]} ... else {otherwise}
    auto chain = [](std::vector<Lines> bodies, Lines otherwise = {}, uint32_t lastValue = 1) {
        for (size_t i = bodies.size(); i-- > 0;) {
            const uint32_t value = i + 1 == bodies.size() ? lastValue : 1;
            auto kids = list(binary(literal(std::to_string(i + 1)), "===", r(value)), block(std::move(bodies[i])));
            if (!otherwise.empty()) kids.push_back(block(std::move(otherwise)));
            otherwise = list(node(Kind::If, "", std::move(kids)));
        }
        return otherwise;
    };
    auto bodies = [](Lines a, Lines b, Lines c) {
        std::vector<Lines> all;
        all.push_back(std::move(a)); all.push_back(std::move(b)); all.push_back(std::move(c));
        return all;
    };
    auto leave = [](const char* label = "") { return line(node(Kind::Break, label)); };

    CHECK(clean(chain(bodies(list(use(r(0))), list(ret(r(1))), list(use(r(2)))), list(use(r(4))))) ==
          "switch (r1) {\n  case 1:\n    f(r0);\n    break;\n  case 2:\n    return r1;\n  case 3:\n    f(r2);\n    break;\n"
          "  default:\n    f(r4);\n}\n");
    CHECK(clean(chain(bodies(list(use(r(0))), list(use(r(1))), list(use(r(2)))))) ==
          "switch (r1) {\n  case 1:\n    f(r0);\n    break;\n  case 2:\n    f(r1);\n    break;\n  case 3:\n    f(r2);\n}\n");
    // Another variable, or too few.
    const auto isSwitch = [](const std::string& code) { return code.find("switch") != std::string::npos; };
    CHECK_FALSE(isSwitch(clean(chain(bodies(list(use(r(0))), list(use(r(1))), list(use(r(2)))), {}, 2))));
    std::vector<Lines> two;
    two.push_back(list(use(r(0)))); two.push_back(list(use(r(2))));
    CHECK_FALSE(isSwitch(clean(chain(std::move(two)))));
    // A `break` of the loop around would end the `switch` instead.
    auto inLoop = [&](Lines body) {
        return clean(list(node(Kind::While, "", list(literal("true"), block(chain(bodies(std::move(body), list(use(r(1))), list(use(r(2))))))))));
    };
    CHECK_FALSE(isSwitch(inLoop(list(leave()))));
    CHECK_FALSE(isSwitch(inLoop(list(node(Kind::If, "", list(r(0), block(list(leave()))))))));
    CHECK(isSwitch(inLoop(list(node(Kind::While, "", list(r(0), block(list(leave()))))))));
    CHECK(isSwitch(inLoop(list(line(node(Kind::Continue))))));
}

TEST_CASE("clean view: destructuring", "[decompiler]") {
    // r0 = r4.next(), with r4 the iterator.
    auto next = [](uint32_t to = 0) {
        return node(Kind::Line, "", list(
            expression(assign(r(to), call(member(r(4), "next"), {}))),
            node(Kind::If, "", list(member(r(to), "done"), expression(assign(r(to), assign(r(4), undefined()))),
                                    expression(assign(r(to), member(r(to), "value")))))));
    };
    auto start = [] { return set(4, call(index(r(1), name("Symbol.iterator")), {})); };
    auto close = [] { return line(raw("%1?.return?.();", list(r(4)))); };
    auto unlessDone = [](Lines then) { return node(Kind::If, "", list(binary(r(4), "!==", undefined()), block(std::move(then)))); };
    auto captured = [](const char* n) { return node(Kind::Captured, n); };
    auto store = [&](const char* n) { return line(expression(assign(captured(n), r(0)))); };

    CHECK(clean(list(start(), next(), close(), ret(r(0)))) == "[r0] = r1;\nreturn r0;\n");
    CHECK(clean(list(start(), next(), set(2, undefined()), unlessDone(list(next(2))), unlessDone(list(close())), ret(array(list(r(2), r(0)))))) ==
          "[r0, r2] = r1;\nreturn [r2, r0];\n");
    // Nobody reads the first; the last can't be left out.
    CHECK(clean(list(start(), next(), unlessDone(list(next())), close(), ret(r(0)))) == "[, r0] = r1;\nreturn r0;\n");
    CHECK(clean(list(start(), next(), set(0, undefined()), unlessDone(list(next())), close(), ret(r(0)))) == "[, r0] = r1;\nreturn r0;\n");
    CHECK(clean(list(start(), next(), close(), ret(r(1)))) == "[,] = r1;\nreturn r1;\n");
    // next() can see what a store did, so the order counts.
    CHECK(clean(list(start(), next(), store("a"), set(0, undefined()), unlessDone(list(next())), store("b"), unlessDone(list(close())))) ==
          "[a, b] = r1;\n");
    CHECK(clean(list(start(), next(), set(2, undefined()), unlessDone(list(next(2))), store("a"), unlessDone(list(close())), ret(r(2)))).rfind("r4 =", 0) == 0);
    // Not closed, closed too early, used after.
    CHECK(clean(list(start(), next(), ret(r(0)))).find("[r0]") == std::string::npos);
    CHECK(clean(list(start(), close(), next(), close(), ret(r(0)))).rfind("r4 =", 0) == 0);
    CHECK(clean(list(start(), next(), close(), ret(r(4)))).rfind("r4 =", 0) == 0);
    // The `catch` could see r0.
    CHECK(clean(list(node(Kind::Try, "e", list(block(list(start(), next(), close())), block(list(ret(r(0)))))))).find("[r0]") == std::string::npos);
}

TEST_CASE("clean view: spread", "[decompiler]") {
    auto from = [](NodePtr at) { return raw(SPREAD_INTO, list(r(0), r(1), std::move(at))); };
    auto one = [] { return array(list(literal("1"))); };
    CHECK(clean(list(set(0, one()), set(2, from(literal("1"))), ret(r(0)))) == "return [1, ...r1];\n");
    CHECK(clean(list(set(0, one()), set(2, from(literal("1"))), ret(array(list(r(0), r(2)))))) ==
          "r0 = [1, ...r1];\nreturn [r0, r0.length];\n");
    CHECK(clean(list(set(0, array(list(spread(r(4))))), set(2, lengthOf(r(0))), set(2, from(r(2))), ret(r(0)))) == "return [...r4, ...r1];\n");
    // All on one line.
    auto same = set(0, one());
    same->kids.push_back(expression(assign(r(4), from(literal("1")))));
    CHECK(clean(list(set(1, call(name("g"), {})), std::move(same), ret(array(list(r(0), r(4), r(4)))))) ==
          "r0 = [1, ...g()]; length = r0.length;\nreturn [r0, length, length];\n");
    // Not at the end of the array.
    CHECK(clean(list(set(0, one()), set(2, from(literal("0"))), ret(r(0)))).find("reduce") != std::string::npos);
    CHECK(clean(list(set(0, array(list(spread(r(4))))), set(2, from(literal("1"))), ret(r(0)))).find("reduce") != std::string::npos);

    auto apply = [](NodePtr callee, NodePtr self) {
        return ret(call(name("Reflect.apply"), list(std::move(callee), std::move(self), array(list(spread(r(2)))))));
    };
    CHECK(clean(list(apply(r(0), undefined()))) == "return r0(...r2);\n");
    CHECK(clean(list(apply(member(r(0), "x"), undefined()))) == "return (0, r0.x)(...r2);\n");
    CHECK(clean(list(apply(member(r(0), "x"), r(0)))) == "return r0.x(...r2);\n");
    CHECK(clean(list(apply(member(r(0), "x"), r(1)))) == "return Reflect.apply(r0.x, r1, [...r2]);\n");
    CHECK(clean(list(ret(call(name("Reflect.construct"), list(r(0), array(list(r(1)))))))) == "return new r0(r1);\n");
}

TEST_CASE("clean view: a variable for each use of a register", "[decompiler]") {
    auto get = [](const char* what) { return call(name(what), {}); };
    auto twice = [](uint32_t i) { return use(array(list(r(i), r(i)))); };
    CHECK(clean(list(set(0, get("a")), twice(0), set(0, get("b")), twice(0))) ==
          "r0 = a();\nf([r0, r0]);\nr0_2 = b();\nf([r0_2, r0_2]);\n");
    // Both ways give the value that is read after.
    auto choose = node(Kind::If, "", list(r(1), block(list(set(0, get("a")))), block(list(set(0, get("b"))))));
    CHECK(clean(list(std::move(choose), twice(0), set(0, get("c")), twice(0))) ==
          "if (r1) {\n  r0 = a();\n} else {\n  r0 = b();\n}\nf([r0, r0]);\nr0_2 = c();\nf([r0_2, r0_2]);\n");
    // Nothing reads it after the `if`.
    auto apart = node(Kind::If, "", list(r(1), block(list(set(0, get("a")), twice(0))), block(list(set(0, get("b")), twice(0)))));
    CHECK(clean(list(std::move(apart))).find("r0_2 = b()") != std::string::npos);
    // The next turn reads what this one leaves.
    auto loop = node(Kind::While, "", list(r(1), block(list(twice(0), set(0, get("b"))))));
    CHECK(clean(list(set(0, get("a")), std::move(loop))) ==
          "r0 = a();\nwhile (r1) {\n  f([r0, r0]);\n  r0 = b();\n}\n");
    // `continue` goes to the test, `break` after the loop.
    auto jumps = node(Kind::While, "", list(r(0), block(list(
        set(0, get("b")), node(Kind::If, "", list(r(1), block(list(line(node(Kind::Continue)))))),
        twice(0), set(0, get("c")), line(node(Kind::Break))))));
    CHECK(clean(list(set(0, get("a")), std::move(jumps), twice(0))).find("r0_2") == std::string::npos);
    // The `catch` can see each of them.
    auto attempt = node(Kind::Try, "e", list(block(list(set(0, get("a")), twice(0), set(0, get("b")), twice(0))), block(list(use(r(0))))));
    CHECK(clean(list(std::move(attempt))).find("r0_2") == std::string::npos);
    // The parameter of a `catch` is a variable of its own.
    auto caught = node(Kind::Try, "r0", list(block(list(set(0, get("a")), twice(0))), block(list(use(r(0))))));
    CHECK(clean(list(std::move(caught))) ==
          "try {\n  r0 = a();\n  f([r0, r0]);\n} catch (error) {\n  f(error);\n}\n");
    // What the caller passed, unless something else gets there.
    CHECK(clean(list(use(r(3)), set(3, get("a")), twice(3))) == "f(param_0);\nr3 = a();\nf([r3, r3]);\n");
    auto byDefault = node(Kind::If, "", list(r(1), block(list(set(3, get("a"))))));
    CHECK(clean(list(std::move(byDefault), twice(3))) == "if (r1) {\n  param_0 = a();\n}\nf([param_0, param_0]);\n");
}

TEST_CASE("clean view: declarations", "[decompiler]") {
    auto get = [](const char* what) { return call(name(what), {}); };
    auto twice = [](uint32_t i) { return use(array(list(r(i), r(i)))); };
    auto test = [] { return name("param_1"); };
    auto when = [&](Lines then, Lines otherwise = {}) {
        auto n = node(Kind::If, "", list(test(), block(std::move(then))));
        if (!otherwise.empty()) n->kids.push_back(block(std::move(otherwise)));
        return n;
    };
    auto forever = [](Lines body) { return node(Kind::While, "", list(literal("true"), block(std::move(body)))); };

    CHECK(cleanDeclared(list(set(0, get("a")), twice(0))) == "const r0 = a();\nf([r0, r0]);\n");
    CHECK(cleanDeclared(list(set(0, get("a")), when(list(set(0, get("b")))), twice(0))) ==
          "let r0 = a();\nif (param_1) {\n  r0 = b();\n}\nf([r0, r0]);\n");
    // In the block with all the uses, before the first.
    CHECK(cleanDeclared(list(use(literal("1")), note("line 2"), when(list(set(0, get("a"))), list(set(0, get("b")))), twice(0))) ==
          "f(1);\nlet r0;\n// line 2\nif (param_1) {\n  r0 = a();\n} else {\n  r0 = b();\n}\nf([r0, r0]);\n");
    CHECK(cleanDeclared(list(when(list(set(0, get("a")), twice(0))))) == "if (param_1) {\n  const r0 = a();\n  f([r0, r0]);\n}\n");
    // The value is read before: it can't be in its own declaration.
    CHECK(cleanDeclared(list(set(0, call(name("a"), list(r(0)))), twice(0))) .rfind("let r0;\n", 0) == 0);

    // In a loop, a variable that is new at each turn is declared inside.
    CHECK(cleanDeclared(list(forever(list(when(list(set(0, get("a"))), list(set(0, get("b")))), twice(0))))) ==
          "while (true) {\n  let r0;\n  if (param_1) {\n    r0 = a();\n  } else {\n    r0 = b();\n  }\n  f([r0, r0]);\n}\n");
    // It can have the value of the turn before.
    CHECK(cleanDeclared(list(forever(list(when(list(set(0, get("a")))), twice(0))))) ==
          "let r0;\nwhile (true) {\n  if (param_1) {\n    r0 = a();\n  }\n  f([r0, r0]);\n}\n");
    // Out of the loop that keeps it, and no further.
    CHECK(cleanDeclared(list(forever(list(use(literal("1")), forever(list(when(list(line(node(Kind::Break)))), when(list(set(0, get("a")))), twice(0))))))) ==
          "let r0;\nwhile (true) {\n  f(1);\n  while (true) {\n    if (param_1) {\n      break;\n    }\n    if (param_1) {\n"
          "      r0 = a();\n    }\n    f([r0, r0]);\n  }\n}\n");
    CHECK(cleanDeclared(list(forever(list(set(0, get("b")), forever(list(when(list(line(node(Kind::Break)))), twice(0), set(0, get("a")))))))) ==
          "while (true) {\n  let r0 = b();\n  while (true) {\n    if (param_1) {\n      break;\n    }\n    f([r0, r0]);\n"
          "    r0 = a();\n  }\n}\n");
    // The test of a do-while is not in the block.
    CHECK(cleanDeclared(list(node(Kind::DoWhile, "", list(block(list(set(0, get("a")), twice(0))), r(0))))) ==
          "let r0;\ndo {\n  r0 = a();\n  f([r0, r0]);\n} while (r0);\n");

    auto each = [&](Lines body) { return node(Kind::For, "of", list(r(0), r(3), block(std::move(body)))); };
    CHECK(cleanDeclared(list(each(list(twice(0))))) == "for (const r0 of param_0) {\n  f([r0, r0]);\n}\n");
    CHECK(cleanDeclared(list(each(list(when(list(set(0, get("a")))), twice(0))))).rfind("for (let r0 of param_0)", 0) == 0);
    CHECK(cleanDeclared(list(each(list(use(literal("1")))), twice(0))).rfind("let r0;\nfor (r0 of param_0)", 0) == 0);

    // The parameter of a `catch` is declared by it.
    CHECK(cleanDeclared(list(node(Kind::Try, "r0", list(block(list(use(literal("1")))), block(list(twice(0))))))) ==
          "try {\n  f(1);\n} catch (error) {\n  f([error, error]);\n}\n");
    auto both = line(expression(assign(array(list(r(0), r(2))), get("a"))));
    CHECK(cleanDeclared(list(std::move(both), twice(0), twice(2))) == "const [r0, r2] = a();\nf([r0, r0]);\nf([r2, r2]);\n");
}

TEST_CASE("clean view: names from the values", "[decompiler]") {
    auto named = [](NodePtr value, std::vector<const char*> others = {}) {
        NameSet taken;
        for (const char* n : others) taken.add(n);
        auto code = list(set(0, std::move(value)), use(array(list(r(0), r(0)))));
        cleanUp(code, {NAMES, PARAMS, true, false}, taken);
        const std::string text = printLines(code, 0);
        return text.substr(6, text.find(" =") - 6);  // after "const "
    };
    auto of = [](const char* property) { return member(r(3), property); };
    CHECK(named(of("queue")) == "queue");
    CHECK(named(of("__owner")) == "owner");
    CHECK(named(call(of("getUser"), {})) == "user");
    CHECK(named(call(of("isOpen"), {})) == "isOpen");
    CHECK(named(call(of("getURL"), {})) == "url");
    CHECK(named(construct(name("Map"), {})) == "map");
    CHECK(named(construct(name("XMLHttpRequest"), {})) == "xmlHttpRequest");
    CHECK(named(unary("await ", call(of("fetchItems"), {}))) == "items");
    CHECK(named(binary(of("list"), "||", array({}))) == "list");
    // Nothing says what it is, or the name can't be a variable or looks like another one.
    for (const char* bad : {"default", "a", "a-b", "r5", "param_1", "f1_slot2", "arguments", "undefined", "module_7"}) CHECK(named(of(bad)) == "r0");
    CHECK(named(call(of("push"), {})) == "r0");
    CHECK(named(call(of("getter"), {})) == "r0");
    CHECK(named(call(of("useState"), {})) == "r0");
    CHECK(named(member(name("globalThis"), "Object")) == "r0");
    // A name with a meaning here.
    CHECK(named(of("queue"), {"queue"}) == "queue_2");
    CHECK(named(of("queue"), {"queue", "queue_2"}) == "queue_3");
    CHECK(clean(list(set(0, of("print")), use(array(list(r(0), r(0), name("print")))))) == "print_2 = param_0.print;\nf([print_2, print_2, print]);\n");
    CHECK(clean(list(set(0, of("f")), use(array(list(r(0), r(0)))))).rfind("r0 =", 0) == 0);
    CHECK(clean(list(set(0, of("x1")), use(array(list(r(0), r(0), object(list(property(name("x1"), literal("1"))))))))).rfind("x1 =", 0) == 0);

    auto when = [&](NodePtr value) { return node(Kind::If, "", list(name("param_1"), block(list(set(0, std::move(value)))))); };
    auto twice = [] { return use(array(list(r(0), r(0)))); };
    CHECK(clean(list(set(0, of("size")), when(literal("0")), twice())).rfind("size =", 0) == 0);
    CHECK(clean(list(set(0, of("size")), when(of("width")), twice())).rfind("r0 =", 0) == 0);
    CHECK(clean(list(set(0, of("size")), twice(), set(0, member(r(1), "size")), twice())) ==
          "size = param_0.size;\nf([size, size]);\nsize_2 = r1.size;\nf([size_2, size_2]);\n");
}
