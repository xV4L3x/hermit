// Decompiler: the clean view, expressions written inside the statement that uses them.
//
// Statements are taken in order, so what comes before one is already joined. Each looks
// back over its block for the values of the registers it reads. A value can go to the
// place of the register if it does not matter whether it is computed before or after
// everything in between: the statements that stay there, and the part of this
// statement that is evaluated first.

#include "decompiler/join.h"
#include "decompiler/expression.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace hbc {

namespace {

using js::Kind;
using js::Lines;
using js::Node;
using js::NodePtr;

constexpr uint32_t NONE = Variables::NONE;
constexpr size_t MAX_KEPT = 16;    // how many statements to look past
constexpr size_t MAX_WIDTH = 100;  // characters, about: a longer line is hard to read
constexpr size_t MAX_LITERAL = 80;
constexpr size_t MAX_ELEMENTS = 1000;  // looked through for each one that is added
constexpr size_t SHORT = 24;       // this much can always be added

// What a step of an evaluation has to do with the ones around it. Two can change places
// if one is NOTHING, or if both are READS.
enum Effect : uint8_t {
    NOTHING,  // depends on variables of this function only, which are followed one by one
    READS,    // reads what other code can change
    ACTS,     // can run any code, or throw
};
bool inOrder(Effect a, Effect b) { return a + b > READS + READS; }

struct Step {
    enum Type : uint8_t { DOES, READ, WRITE, STANDS_FOR } type;
    Effect   effect = NOTHING;    // DOES
    uint32_t variable = NONE;     // STANDS_FOR: the register whose value is written as something else
    NodePtr* place = nullptr;     // READ: where the value can go
    const Node* user = nullptr;   // READ: the expression that it is an operand of
    bool     catchReads = false;  // WRITE
};

struct Evaluation {
    std::vector<Step> steps;      // in order
    size_t width = 0;
    bool   suspends = false;      // yield, await
    bool   scoped = false;        // names variables that may be declared in this block
    bool   opaque = false;        // not known: nothing can move into it or past it
    Node*  explicitThis = nullptr;
};

// `(0, value)`
NodePtr detached(NodePtr value) {
    return js::paren(js::node(Kind::Sequence, "", js::list(js::literal("0"), std::move(value))));
}
bool isDetached(const Node& n) {
    return n.kind == Kind::Paren && n.kids[0]->kind == Kind::Sequence && n.kids[0]->kids.size() == 2 &&
           n.kids[0]->kids[0]->kind == Kind::Literal;
}

class Evaluator {
public:
    explicit Evaluator(const Variables& variables) : variables_(variables) {}

    // `method`: a call with an explicit `this` to read as the call of a method.
    void of(NodePtr& root, Evaluation& out, const Node* method = nullptr) {
        start(out, method);
        operand(root, nullptr);
    }

    void ofStatement(Node& s, Evaluation& out, const Node* method = nullptr) {
        start(out, method);
        switch (s.kind) {
            case Kind::Expression:
            case Kind::Return:
            case Kind::Throw:
                for (auto& k : s.kids) operand(k, &s);
                break;
            default: out.opaque = true;
        }
    }

private:
    void start(Evaluation& out, const Node* method) {
        std::vector<Step> steps = std::move(out.steps);  // keeps its memory
        steps.clear();
        out = {};
        out.steps = std::move(steps);
        out_ = &out;
        method_ = method;
    }

    void does(Effect effect) { out_->steps.push_back({Step::DOES, effect}); }

    // An operand that is evaluated once, right here.
    void operand(NodePtr& n, const Node* user) {
        if (n->kind == Kind::Reg) reg(*n, &n, user);
        else visit(*n);
    }

    void reg(const Node& n, NodePtr* place, const Node* user) {
        out_->width += n.text.size();
        const uint32_t v = variables_.of(n);
        if (v == NONE) { out_->steps.push_back({Step::STANDS_FOR, NOTHING, n.number}); return; }
        if (!variables_.canMove(n)) does(READS);
        out_->steps.push_back({Step::READ, NOTHING, v, n.mark & js::LAST_READ ? place : nullptr, user});
    }

    // Reads the registers in code that may not run, or not once.
    void fixed(Node& n) {
        if (n.kind == Kind::Reg) reg(n, nullptr, nullptr);
        else {
            const size_t first = out_->steps.size();
            visit(n);
            for (size_t i = first; i < out_->steps.size(); i++) out_->steps[i].place = nullptr;
        }
    }

    void write(Node& target) {
        if (target.kind == Kind::Reg) {
            out_->width += target.text.size();
            out_->steps.push_back({Step::WRITE, NOTHING, variables_.of(target), nullptr, nullptr,
                                  (target.mark & js::CATCH_READS) != 0});
            // What was read as something else no longer holds it.
            out_->steps.push_back({Step::WRITE, NOTHING, target.number});
        } else {
            out_->width += target.text.size() + 2;
            does(ACTS);  // a setter, or a variable of others
        }
    }

    void assign(Node& n) {
        Node& target = *n.kids[0];
        const bool several = target.kind == Kind::Array;
        // `a[b] = c` evaluates a, b, c, and then stores.
        if (target.kind == Kind::Member || target.kind == Kind::Index)
            for (auto& k : target.kids) operand(k, &target);
        operand(n.kids[1], &n);
        if (several) {
            does(ACTS);  // takes the value apart
            for (auto& t : target.kids) {
                if (t->kind != Kind::Reg && t->kind != Kind::Captured && t->kind != Kind::Name) out_->opaque = true;
                write(*t);
            }
        } else {
            write(target);
        }
    }

public:
    // `({name: function() {...}}).name`: see functionExpression().
    static Node* namedFunction(Node& n) {
        if (n.kind != Kind::Member || n.kids[0]->kind != Kind::Paren) return nullptr;
        Node& object = *n.kids[0]->kids[0];
        if (object.kind != Kind::Object || object.kids.size() != 1) return nullptr;
        Node& p = *object.kids[0];
        if (p.kind != Kind::Method && p.kind != Kind::Property) return nullptr;
        Node& made = *p.kids[1];
        return made.kind == Kind::Function || made.kind == Kind::Class ? &made : nullptr;
    }

private:
    static bool isIdentifier(const Node& n, uint32_t number) { return n.kind == Kind::Name && n.number == number; }

    void visit(Node& n) {
        if (Node* made = namedFunction(n)) { visit(*made); return; }
        if (n.kind != Kind::Function && n.kind != Kind::Class) out_->width += n.text.size() + 2;
        switch (n.kind) {
            case Kind::Literal:
            case Kind::Code: return;
            case Kind::Reg: reg(n, nullptr, nullptr); return;
            case Kind::Name:
                if (const uint32_t v = variables_.of(n); v != NONE) {
                    // `this` before super() throws.
                    if (!variables_.canMove(n)) does(n.text == "this" ? ACTS : READS);
                    out_->steps.push_back({Step::READ, NOTHING, v});
                } else if (isIdentifier(n, js::GLOBAL)) {
                    does(ACTS);
                } else if (isIdentifier(n, js::CHANGES)) {
                    does(READS);
                }
                return;
            case Kind::Captured: out_->scoped = true; does(READS); return;
            case Kind::Function: out_->scoped = true; out_->width += SHORT; return;
            case Kind::Class:
                out_->scoped = true;
                out_->width += SHORT;
                if (n.kids.size() > 1) { operand(n.kids[1], &n); does(ACTS); }
                return;
            case Kind::Member:
            case Kind::Index:
                for (auto& k : n.kids) operand(k, &n);
                does(n.kind == Kind::Member && n.number == js::HARMLESS ? READS : ACTS);
                return;
            case Kind::Call: call(n); return;
            case Kind::New:
                for (auto& k : n.kids) operand(k, &n);
                does(ACTS);
                return;
            case Kind::Unary:
                operand(n.kids[0], &n);
                if (n.text == "await ") out_->suspends = true;
                if (n.text != "!" && n.text != "typeof ") does(ACTS);  // a conversion can call valueOf()
                return;
            case Kind::Binary:
                if (n.text == "&&" || n.text == "||" || n.text == "??") {
                    operand(n.kids[0], &n);
                    fixed(*n.kids[1]);
                    return;
                }
                for (auto& k : n.kids) operand(k, &n);
                if (n.text != "===" && n.text != "!==") does(ACTS);
                return;
            case Kind::TypeIs: {
                // The value can be written more than once.
                const std::string text = js::typeIsText("%", n.number);
                if (std::count(text.begin(), text.end(), '%') == 1) operand(n.kids[0], &n);
                else fixed(*n.kids[0]);
                return;
            }
            case Kind::Conditional:
                operand(n.kids[0], &n);
                fixed(*n.kids[1]);
                fixed(*n.kids[2]);
                return;
            case Kind::Postfix:
                if (n.kids[0]->kind != Kind::Reg) { out_->opaque = true; return; }
                reg(*n.kids[0], nullptr, nullptr);
                does(ACTS);
                write(*n.kids[0]);
                return;
            case Kind::Assign: assign(n); return;
            case Kind::Array:
            case Kind::Object: {
                const size_t before = out_->width;
                for (auto& k : n.kids) operand(k, &n);
                if (out_->width - before > MAX_LITERAL) out_->width = before + SHORT;  // goes on more lines
                return;
            }
            case Kind::Sequence:
            case Kind::Paren:
                for (auto& k : n.kids) operand(k, &n);
                return;
            case Kind::Spread:
                operand(n.kids[0], &n);
                does(ACTS);
                return;
            case Kind::Property:
                if (!n.text.empty()) { operand(n.kids[0], &n); does(ACTS); }  // the key becomes a string
                else out_->width += n.kids[0]->text.size();
                operand(n.kids[1], &n);
                return;
            case Kind::Method: visit(*n.kids[1]); return;
            case Kind::Yield:
                operand(n.kids[0], &n);
                out_->suspends = true;
                does(ACTS);
                return;
            case Kind::Raw:
                // Whatever the order: its operands can't be replaced.
                if (n.number) { out_->opaque = true; return; }
                for (auto& k : n.kids) fixed(*k);
                does(ACTS);
                return;
            default: out_->opaque = true; return;  // a comment, for example
        }
    }

    void call(Node& n) {
        Node& callee = *n.kids[0];
        if (callee.kind == Kind::Name && callee.text == "Symbol.for") return;  // see emptyValue()
        size_t args = 1;
        if (n.number == js::EXPLICIT_THIS) {
            if (!out_->explicitThis) out_->explicitThis = &n;
            if (&n == method_) {
                // To be `o.f(...)`: o, its f, the arguments.
                operand(callee.kids[0], &callee);
                fixed(*n.kids[args++]);
            } else {
                operand(n.kids[0], &n);
            }
        } else {
            operand(n.kids[0], &n);
        }
        for (; args < n.kids.size(); args++) operand(n.kids[args], &n);
        does(ACTS);
    }

    const Variables& variables_;
    const Node* method_ = nullptr;
    Evaluation* out_ = nullptr;
};

class Joiner {
public:
    explicit Joiner(const Variables& variables)
        : variables_(variables), evaluator_(variables), read_(variables.size()), written_(variables.size()) {}

    void joinAll(Lines& lines) {
        for (size_t i = 0; i < lines.size(); i++) {
            Node& n = *lines[i];
            if (n.kind == Kind::Note) continue;
            if (n.kind != Kind::Line) { structured(n, "", {lines, i, 0}); continue; }
            for (size_t k = 0; k < n.kids.size(); k++) {
                Node& s = *n.kids[k];
                if (s.kind != Kind::Expression && s.kind != Kind::Return && s.kind != Kind::Throw) continue;
                Target target{&s, nullptr, &n};
                // The ones before it on the line may go into it.
                auto here = [&] {
                    while (n.kids[k].get() != &s) k--;
                    return Position{lines, i, k};
                };
                join(target, here());
                intoLiteral(target, here());
                if (spreadIntoLiteral(target, here())) join(target, here());
                here();
            }
        }
    }

private:
    // The statements before number `statement` of `lines[line]`.
    struct Position {
        Lines& lines;
        size_t line, statement;
    };

    // Where the values go: a statement, or an expression of a statement with blocks.
    struct Target {
        Node*    statement;
        NodePtr* expression;
        Node*    line;               // nullptr: has no place for a comment
        bool     outside = false;    // of the block that the values are in
    };

    void joinExpression(NodePtr& e, Position at, bool outside = false) {
        Target target{nullptr, &e, nullptr, outside};
        join(target, at);
    }

    void structured(Node& n, const std::string& label, Position at) {
        switch (n.kind) {
            case Kind::Labeled: structured(*n.kids[0], n.text, at); return;
            case Kind::Block: joinAll(n.kids); return;
            case Kind::If:
                joinExpression(n.kids[0], at);
                joinAll(n.kids[1]->kids);
                if (n.kids.size() > 2) joinAll(n.kids[2]->kids);
                return;
            case Kind::While: joinAll(n.kids[1]->kids); return;  // the test runs at each turn
            case Kind::DoWhile: {
                Lines& body = n.kids[0]->kids;
                joinAll(body);
                if (js::fallsThrough(body) && !js::continues(*n.kids[0], label))
                    joinExpression(n.kids[1], {body, body.size(), 0}, true);
                return;
            }
            case Kind::For:
                joinExpression(n.kids[1], at);
                joinAll(n.kids[2]->kids);
                return;
            case Kind::Try:
                joinAll(n.kids[0]->kids);
                joinAll(n.kids[1]->kids);
                return;
            case Kind::Switch:
                joinExpression(n.kids[0], at);
                for (size_t i = 1; i < n.kids.size(); i++) joinAll(n.kids[i]->kids.back()->kids);
                return;
            default: return;
        }
    }

    void evaluate(const Target& t, const Node* method = nullptr) {
        if (t.expression) evaluator_.of(*t.expression, now_, method);
        else evaluator_.ofStatement(*t.statement, now_, method);
    }

    void join(Target& target, Position at) {
        if (at.line == 0 && at.statement == 0) return;
        evaluate(target);
        if (now_.opaque || std::none_of(now_.steps.begin(), now_.steps.end(), [](const Step& s) { return s.place; })) return;
        // `r2 = o.f; r3 = g(); r2.call(o, r3)`: the argument can only move if f does too.
        if (Node* method = now_.explicitThis) {
            evaluate(target, method);
            if (lookBack(target, at, method)) return;
            evaluate(target);
        }
        lookBack(target, at, nullptr);
    }

    // One value moved: from `from` to `to`, which had `reg`.
    struct Move {
        NodePtr* from;
        NodePtr* to;
        NodePtr  reg;
        bool     detached;     // written as `(0, value)`
        bool     isAnonymous;  // a function that was
        size_t   line, statement;
    };

    // Needs evaluate(target, method). With `method`, a call with an explicit `this`: false, and nothing changed, if it
    // can't become the call of a method.
    bool lookBack(Target& target, Position at, Node* method) {
        startLooking();
        std::vector<Move> moves;

        auto undo = [&] {
            for (size_t i = moves.size(); i-- > 0;) {
                Move& m = moves[i];
                NodePtr value = std::exchange(*m.to, std::move(m.reg));
                *m.from = m.detached ? std::move(value->kids[0]->kids[1]) : std::move(value);
            }
            return false;
        };

        for (size_t i = at.line + 1; i-- > 0;) {
            if (i == at.lines.size()) continue;
            Node& line = *at.lines[i];
            if (line.kind == Kind::Note) continue;
            if (i == at.line) {
                if (at.statement == 0) continue;
            } else if (line.kind != Kind::Line) {
                break;
            }
            if (hasComment(line)) break;
            bool stop = false;
            for (size_t k = i == at.line ? at.statement : line.kids.size(); k-- > 0 && !stop;) {
                Node& s = *line.kids[k];
                const uint32_t v = variables_.assigned(s);
                if (v != NONE && variables_.isPlain(v) && read_[v] != turn_ && written_[v] != turn_) {
                    const size_t place = placeOf( v);
                    if (place != NONE_FOUND) {
                        NodePtr& value = s.kids[0]->kids[1];
                        const bool isMethod = method && now_.steps[place].place == &method->kids[0]->kids[0];
                        if (isMethod && !isMethodOf(*value, *method->kids[1])) return undo();
                        evaluator_.of(value, moved_);
                        if (canMove(place, target.outside)) {
                            NodePtr* to = now_.steps[place].place;
                            const bool detach = !isMethod && losesMeaning(*value, now_.steps[place].user, *to);
                            moves.push_back({&value, to, std::move(*to), detach, isDetached(*value), i, k});
                            *to = detach ? detached(std::move(value)) : std::move(value);
                            if (isMethod) {
                                becomeMethod(*method);
                                method = nullptr;
                            }
                            evaluate(target, method);
                            continue;
                        }
                        if (isMethod) return undo();
                    }
                }
                stop = !lookPast(s) || std::none_of(now_.steps.begin(), now_.steps.end(), [&](const Step& step) {
                    return step.place && read_[step.variable] != turn_ && written_[step.variable] != turn_;
                });
            }
            if (stop) break;
        }
        if (method) return undo();
        finish(target, at, moves);
        return true;
    }

    void startLooking() {
        turn_++;
        between_ = NOTHING;
        catchReads_ = false;
        kept_statements_ = 0;
    }

    // `s` stays where it is. False if nothing can move past it.
    bool lookPast(Node& s) {
        evaluator_.ofStatement(s, kept_);
        if (kept_.opaque || kept_.suspends || ++kept_statements_ > MAX_KEPT) return false;
        for (const Step& step : kept_.steps) {
            if (step.type == Step::DOES) between_ = std::max(between_, step.effect);
            else if (step.type == Step::READ) read_[step.variable] = turn_;
            else if (step.type == Step::WRITE && step.variable < written_.size()) written_[step.variable] = turn_;
            catchReads_ |= step.catchReads;
        }
        return true;
    }

    // ---- `r1 = {a: 1}; r1.b = f();` to `r1 = {a: 1, b: f()};` ------------------

    void intoLiteral(Target& target, Position at) {
        Node& s = *target.statement;
        if (s.kind != Kind::Expression || s.kids[0]->kind != Kind::Assign || hasComment(*target.line)) return;
        Node& store = *s.kids[0];
        Node& place = *store.kids[0];
        if ((place.kind != Kind::Member && place.kind != Kind::Index) || place.kids[0]->kind != Kind::Reg) return;
        const uint32_t v = variables_.of(*place.kids[0]);
        if (v == NONE || !variables_.isPlain(v)) return;
        startLooking();
        for (size_t i = at.line + 1; i-- > 0;) {
            Node& line = *at.lines[i];
            if (line.kind == Kind::Note) continue;
            if (line.kind != Kind::Line || hasComment(line)) return;
            for (size_t k = i == at.line ? at.statement : line.kids.size(); k-- > 0;) {
                Node& made = *line.kids[k];
                if (variables_.assigned(made) != v) {
                    if (!lookPast(made) || read_[v] == turn_ || written_[v] == turn_) return;
                    continue;
                }
                Node& creation = *made.kids[0];
                if (creation.kids[0]->mark & js::CATCH_READS) return;  // it could see part of the object
                evaluator_.of(store.kids[1], moved_);
                if (moved_.opaque || moved_.suspends) return;
                for (const Step& step : moved_.steps)
                    if (step.type == Step::WRITE || (step.type == Step::READ && step.variable == v)) return;
                const Effect effect = effectOf(moved_);
                if (kept_statements_ && !canWait(creation.kids[1])) return;
                if (!addElement(*creation.kids[1], place, store.kids[1], store.number == js::DEFINES, effect)) return;
                s.kids[0] = std::move(made.kids[0]);
                std::vector<Move> moves;
                moves.push_back({nullptr, nullptr, nullptr, false, false, i, k});
                finish(target, at, moves);
                return;
            }
        }
    }

    // ---- `r1 = [1]; r2 = <SPREAD_INTO r1, r3, 1>;` to `r1 = [1, ...r3];` ---------

    bool spreadIntoLiteral(Target& target, Position at) {
        Node& s = *target.statement;
        if (variables_.assigned(s) == NONE || s.kids[0]->kids[1]->kind != Kind::Raw || hasComment(*target.line)) return false;
        Node& spread = *s.kids[0]->kids[1];
        if (spread.text != SPREAD_INTO) return false;
        const uint32_t v = variables_.of(*spread.kids[0]);
        if (v == NONE || !variables_.isPlain(v)) return false;
        evaluator_.of(spread.kids[1], moved_);
        if (moved_.opaque || moved_.suspends || variables_.assigned(s) == v) return false;
        for (const Step& step : moved_.steps)
            if (step.type == Step::WRITE || (step.type == Step::READ && step.variable == v)) return false;

        const Node* from = spread.kids[2].get();
        while (from->kind == Kind::Paren) from = from->kids[0].get();
        const uint32_t length = from->mark & js::LAST_READ ? variables_.of(*from) : NONE;
        bool isLength = false;  // `length` was seen to be that of the array
        std::vector<Move> removed;
        startLooking();
        for (size_t i = at.line + 1; i-- > 0;) {
            Node& line = *at.lines[i];
            if (line.kind == Kind::Note) continue;
            if (line.kind != Kind::Line || hasComment(line)) return false;
            for (size_t k = i == at.line ? at.statement : line.kids.size(); k-- > 0;) {
                Node& made = *line.kids[k];
                const uint32_t to = variables_.assigned(made);
                if (to != NONE && to == length && !isLength) {
                    const Node& value = *made.kids[0]->kids[1];
                    if (value.kind != Kind::Member || value.text != "length" || variables_.of(*value.kids[0]) != v) return false;
                    if (made.kids[0]->kids[0]->mark & js::CATCH_READS) return false;
                    isLength = true;
                    removed.push_back({nullptr, nullptr, nullptr, false, false, i, k});
                    continue;
                }
                if (to != v) {
                    if (!lookPast(made) || read_[v] == turn_ || written_[v] == turn_) return false;
                    continue;
                }
                Node& creation = *made.kids[0];
                Node& literal = *creation.kids[1];
                if (literal.kind != Kind::Array || (creation.kids[0]->mark & js::CATCH_READS)) return false;
                const bool isWhole = isLength || (isIndex(*from) && from->text == std::to_string(literal.kids.size()) &&
                    std::none_of(literal.kids.begin(), literal.kids.end(), [](const NodePtr& e) { return e->kind == Kind::Spread; }));
                if (!isWhole || (kept_statements_ && !canWait(creation.kids[1]))) return false;
                literal.kids.push_back(js::spread(std::move(spread.kids[1])));
                removed.push_back({nullptr, nullptr, nullptr, false, false, i, k});
                NodePtr next = std::move(s.kids[0]->kids[0]);
                s.kids[0] = std::move(made.kids[0]);
                if (!(next->mark & js::UNUSED)) {
                    NodePtr array = variables_.node(v);
                    auto& all = target.line->kids;
                    all.insert(all.begin() + static_cast<std::ptrdiff_t>(at.statement) + 1,
                               js::expression(js::assign(std::move(next), js::lengthOf(std::move(array)))));
                }
                finish(target, at, removed);
                return true;
            }
        }
        return false;
    }

    static Effect effectOf(const Evaluation& e) {
        Effect all = NOTHING;
        for (const Step& s : e.steps) all = std::max(all, s.type == Step::STANDS_FOR ? READS : s.effect);
        return all;
    }

    // Whether `value` can be computed after the statements looked past.
    bool canWait(NodePtr& value) {
        evaluator_.of(value, moved_);
        const Effect effect = effectOf(moved_);
        return !moved_.opaque && !moved_.suspends && !inOrder(effect, between_) && !(effect == ACTS && catchReads_) &&
               std::none_of(moved_.steps.begin(), moved_.steps.end(), [&](const Step& s) {
                   return s.type == Step::WRITE || (s.type == Step::READ && isWritten(s.variable));
               });
    }

    // Puts `value`, with this effect, where `place` says. False if it can't be.
    bool addElement(Node& literal, const Node& place, NodePtr& value, bool defines, Effect effect) {
        const bool isArray = literal.kind == Kind::Array;
        if ((!isArray && literal.kind != Kind::Object) || literal.kids.size() > MAX_ELEMENTS) return false;
        auto& all = literal.kids;
        size_t at = all.size();
        std::string key;
        if (isArray) {
            if (!defines || place.kind != Kind::Index || !isIndex(*place.kids[1])) return false;
            at = std::stoul(place.kids[1]->text);
            if (at > all.size()) return false;
            for (const auto& k : all) if (k->kind == Kind::Spread) return false;
        } else {
            key = place.kind == Kind::Member ? place.text : isIndex(*place.kids[1]) ? place.kids[1]->text : "";
            if (key.empty() || key == "__proto__") return false;
            for (size_t i = 0; i < all.size(); i++)
                if (all[i]->kind != Kind::Spread && all[i]->text.empty() && isKey(*all[i]->kids[0], key)) at = i;
            if (at == all.size() && !defines) return false;
        }
        // In the place of one that is there: before the ones after it.
        for (size_t i = at; i < all.size(); i++) {
            if (all[i]->kind == Kind::Spread) return false;
            evaluator_.of(all[i], kept_);
            if (inOrder(effect, effectOf(kept_)) || (i == at && effectOf(kept_) != NOTHING)) return false;
        }
        NodePtr element = isArray ? std::move(value) : propertyWith(key, std::move(value));
        if (at == all.size()) all.push_back(std::move(element));
        else all[at] = std::move(element);
        return true;
    }

    static bool isIndex(const Node& n) {
        return n.kind == Kind::Literal && !n.text.empty() && n.text.size() < 7 &&
               std::all_of(n.text.begin(), n.text.end(), isAsciiDigit);
    }
    static bool isKey(const Node& n, const std::string& key) { 
        return n.text == key || (n.kind == Kind::Literal && n.text.size() > key.size() && n.text == jsStringLiteral(key));
    }

    // A function without a name must not take the one of the property.
    static NodePtr propertyWith(const std::string& key, NodePtr value) {
        if (value->kind == Kind::Member && value->text == key && Evaluator::namedFunction(*value))
            return std::move(value->kids[0]->kids[0]->kids[0]);
        if (isNameless(*value)) value = detached(std::move(value));
        const bool isNumber = std::all_of(key.begin(), key.end(), isAsciiDigit) && (key == "0" || key[0] != '0') && key.size() < 7;
        return js::property(isNumber ? js::literal(key) : isIdentifierName(key) ? js::name(key) : js::literal(jsStringLiteral(key)),
                            std::move(value));
    }
    static bool isNameless(const Node& n) {
        if (n.kind == Kind::Class) return n.text == "class";
        if (n.kind != Kind::Function) return false;
        const std::string head = n.text.substr(0, n.text.find('('));
        return head.empty() || head == "function" || head == "function*" || head == "async function";
    }

    static constexpr size_t NONE_FOUND = SIZE_MAX;

    // The step that reads `v`, if there is one only and the value can go there.
    size_t placeOf(uint32_t v) const {
        size_t found = NONE_FOUND;
        for (size_t i = 0; i < now_.steps.size(); i++) {
            const Step& s = now_.steps[i];
            if (s.type != Step::READ || s.variable != v) continue;
            if (found != NONE_FOUND || !s.place) return NONE_FOUND;
            found = i;
        }
        return found;
    }

    // Whether moved_ can go there.
    bool canMove(size_t place, bool outside) const {
        if (moved_.opaque || (outside && moved_.scoped)) return false;
        if (moved_.width > SHORT && moved_.width + now_.width > MAX_WIDTH) return false;
        Effect passed = between_;
        for (size_t i = 0; i < place; i++) {
            const Step& s = now_.steps[i];
            if (s.type == Step::WRITE) return false;
            if (s.type == Step::DOES) passed = std::max(passed, s.effect);
            // Was read where the register got it: before the value, if that is further up.
            if (s.type == Step::STANDS_FOR && isWritten(s.variable)) passed = ACTS;
        }
        const Step& at = now_.steps[place];
        for (const Step& s : moved_.steps) {
            if (s.type == Step::WRITE) return false;
            if (s.type == Step::READ && isWritten(s.variable)) return false;
            const Effect effect = s.type == Step::STANDS_FOR ? READS : s.effect;
            if (inOrder(effect, passed)) return false;
            if (effect == ACTS && catchReads_) return false;
        }
        // `typeof x` does not throw if there is no x.
        const bool isTypeof = at.user && (at.user->kind == Kind::TypeIs || (at.user->kind == Kind::Unary && at.user->text == "typeof "));
        return !isTypeof || moved_.steps.size() != 1 || moved_.steps[0].effect != ACTS;
    }
    bool isWritten(uint32_t v) const { return v < written_.size() && written_[v] == turn_; }

    // Whether `value` is `o.f` or `o[f]`, and `self` the same variable o.
    bool isMethodOf(const Node& value, const Node& self) const {
        if (value.kind != Kind::Member && value.kind != Kind::Index) return false;
        const uint32_t v = variables_.of(self);
        return v != NONE && variables_.of(*value.kids[0]) == v && !isWritten(v);
    }

    // `o.f.call(o, ...)` to `o.f(...)`.
    static void becomeMethod(Node& call) {
        NodePtr method = std::move(call.kids[0]->kids[0]);
        method->kids[0]->mark |= call.kids[1]->mark;  // the last read of o was this one
        call.kids[0] = std::move(method);
        call.kids.erase(call.kids.begin() + 1);
        call.number = 0;
    }

    // As the callee, `o.f` would pass o as `this`, and `eval` see the variables here.
    static bool losesMeaning(const Node& value, const Node* user, const NodePtr& place) {
        if (!user || user->kind != Kind::Call || user->kids[0].get() != place.get()) return false;
        return value.kind == Kind::Member || value.kind == Kind::Index || (value.kind == Kind::Name && value.text == "eval");
    }

    static bool hasComment(const Node& line) {
        return std::any_of(line.kids.begin(), line.kids.end(), [](const NodePtr& s) { return s->kind == Kind::Comment; });
    }

    // Removes the statements whose value was moved. Their comments go to the end of the
    // line of the target, or stay on a line of their own.
    void finish(Target& target, Position at, const std::vector<Move>& moves) {
        if (moves.empty()) return;
        for (const Move& m : moves) {  // from the last to the first
            Node& line = *at.lines[m.line];
            line.kids.erase(line.kids.begin() + static_cast<std::ptrdiff_t>(m.statement));
            if (!line.kids.empty() || line.text.empty() || &line == target.line) continue;
            if (target.line) {
                target.line->text = line.text + (target.line->text.empty() ? "" : "," + target.line->text.substr(4));
            } else {
                line.kind = Kind::Note;
                line.text.erase(0, 5);  // "  // "
            }
        }
        for (const Move& m : moves)
            if (m.isAnonymous) { attach(target); break; }
        if (target.line && !target.line->text.empty() && !hasFunction(*target.line)) dropRepeated(*target.line);
    }

    // Leaves out of the comment what the code now says by itself.
    static void dropRepeated(Node& line) {
        const std::string comment = std::exchange(line.text, "");
        const std::string code = js::print(line);
        for (size_t i = 5; i <= comment.size();) {  // after "  // "
            const size_t end = std::min(comment.find(", ", i), comment.size());
            const std::string part = comment.substr(i, end - i);
            if (code.find(part) == std::string::npos) line.text += (line.text.empty() ? "  // " : ", ") + part;
            i = end + 2;
        }
    }
    static bool hasFunction(const Node& n) {
        return n.kind == Kind::Function || std::any_of(n.kids.begin(), n.kids.end(), [](const NodePtr& k) { return hasFunction(*k); });
    }

    // Functions without a name are written `(0, function...)` not to take the one of
    // the variable they are assigned to: not needed for an argument, for example.
    static void attach(Target& target) {
        if (target.statement) attach(*target.statement);
        else attach(**target.expression);
    }
    static void attach(Node& n) {
        if (n.kind == Kind::Function) return;
        const bool toProperty = n.kind == Kind::Assign && (n.kids[0]->kind == Kind::Member || n.kids[0]->kind == Kind::Index);
        const bool all = n.kind == Kind::Array || n.kind == Kind::Return;
        const bool args = n.kind == Kind::Call || n.kind == Kind::New;
        for (size_t i = 0; i < n.kids.size(); i++) {
            NodePtr& k = n.kids[i];
            if ((all || (args && i > 0) || (toProperty && i == 1)) && isDetached(*k)) {
                NodePtr& made = k->kids[0]->kids[1];
                if (made->kind == Kind::Function || made->kind == Kind::Class) k = std::move(made);
            }
            attach(*k);
        }
    }

    const Variables& variables_;
    Evaluator evaluator_;
    Evaluation now_;          // of the target
    Evaluation moved_, kept_;  // of a value that may move, and of a statement that stays
    std::vector<uint32_t> read_, written_;  // the last turn in which a statement that stays did it
    uint32_t turn_ = 0;
    // Of the statements looked past in this turn:
    Effect between_ = NOTHING;
    bool   catchReads_ = false;   // whether they assign what a `catch` reads
    size_t kept_statements_ = 0;  // how many
};

} // namespace

void joinExpressions(Lines& code, const Variables& variables) { Joiner(variables).joinAll(code); }

} // namespace hbc
