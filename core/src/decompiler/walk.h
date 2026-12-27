// Private header: every way through the code of a function, in the order it runs.
#pragma once

#include "decompiler/ast.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace hbc {

// Goes through the statements with a State: a number for each variable that `Derived`
// follows, at least one. It gives these, all called in the order things run:
//   evaluate(node, always)     an expression, or a statement without others inside; `always`:
//                              false if it may stop before it assigns
//   assign(target)             the variable of a `for`, at each turn
//   State meet(State, State)   where two ways meet; each may be empty, if that one is not taken
//   enterLoop(node), turn(), leaveLoop()   before the first test; where the next turn starts,
//                              if it is reached; when all of the loop is done
//   leave(State&)              a state that comes out of a loop, a block or a `switch`
//   State startTry()           before a `try`: gives the state that the handler starts from,
//   endTry(State&)             completed after it
//   startCatch(node), endCatch()   around the handler
template <typename Derived>
class Walk {
protected:
    using Kind = js::Kind;
    using Node = js::Node;
    using State = std::vector<uint32_t>;  // empty: this place is not reached

    State start_, now_;

    void lines(js::Lines& all) {
        for (auto& n : all) {
            if (n->kind == js::Kind::Note) continue;
            if (now_.empty()) now_ = start_;  // not reached: any state will do
            if (n->kind == js::Kind::Line) self().line(*n);
            else structured(*n, NO_LABEL);
        }
    }

    void line(js::Node& n) {
        for (auto& s : n.kids) {
            if (now_.empty()) now_ = start_;
            statement(*s);
        }
    }

private:
    Derived& self() { return static_cast<Derived&>(*this); }

    struct Scope {
        const std::string& label;
        bool               isLoop, isPlain;  // plain: a block, which only a `break` with its label leaves
        State              atBreak, atContinue;
    };

    void join(const State& other) { now_ = self().meet(std::move(now_), other); }

    void jump(const Node& n) {
        const bool isBreak = n.kind == Kind::Break;
        for (size_t i = scopes_.size(); i-- > 0;) {
            Scope& s = scopes_[i];
            if (n.text.empty() ? s.isPlain || !(isBreak || s.isLoop) : s.label != n.text) continue;
            State& to = isBreak ? s.atBreak : s.atContinue;
            to = self().meet(std::move(to), now_);
            now_.clear();
            return;
        }
        throw std::logic_error("jump out of the function");
    }

    void statement(Node& s) {
        switch (s.kind) {
            case Kind::Return:
            case Kind::Throw: self().evaluate(s, true); now_.clear(); return;
            case Kind::Break:
            case Kind::Continue: jump(s); return;
            case Kind::If: {  // on one line
                self().evaluate(*s.kids[0], true);
                const State before = now_;
                statement(*s.kids[1]);
                const State then = std::exchange(now_, before);
                if (s.kids.size() > 2) statement(*s.kids[2]);
                join(then);
                return;
            }
            case Kind::Expression:
            case Kind::Declaration: self().evaluate(s, true); return;
            default: self().evaluate(s, false);
        }
    }

    Scope inScope(js::Lines& body, const std::string& label, bool isLoop, bool isPlain = false) {
        scopes_.push_back({label, isLoop, isPlain, {}, {}});
        lines(body);
        Scope s = std::move(scopes_.back());
        scopes_.pop_back();
        return s;
    }
    // After a loop, a block or a `switch`: at its end, or from a `break`.
    void leave(State& end, State& atBreak) {
        self().leave(end);
        self().leave(atBreak);
        now_ = self().meet(std::move(end), atBreak);
    }

    static bool isForever(const Node& test) { return test.kind == Kind::Literal && test.text == "true"; }

    void structured(Node& n, const std::string& label) {
        switch (n.kind) {
            case Kind::Labeled: structured(*n.kids[0], n.text); return;
            case Kind::Block: {
                Scope s = inScope(n.kids, label, false, true);
                State end = std::move(now_);
                leave(end, s.atBreak);
                return;
            }
            case Kind::If: {
                self().evaluate(*n.kids[0], true);
                const State before = now_;
                lines(n.kids[1]->kids);
                const State then = std::exchange(now_, before);
                if (n.kids.size() > 2) n.kids[2]->kind == Kind::If ? structured(*n.kids[2], NO_LABEL) : lines(n.kids[2]->kids);
                join(then);
                return;
            }
            case Kind::While: {
                self().enterLoop(n);
                self().evaluate(*n.kids[0], true);
                State after = isForever(*n.kids[0]) ? State{} : now_;
                Scope s = inScope(n.kids[1]->kids, label, true);
                join(s.atContinue);
                endLoop(after, s.atBreak);
                return;
            }
            case Kind::DoWhile: {
                self().enterLoop(n);
                Scope s = inScope(n.kids[0]->kids, label, true);
                join(s.atContinue);
                const bool isReached = !now_.empty();
                if (!isReached) now_ = start_;
                self().evaluate(*n.kids[1], true);
                if (!isReached) now_.clear();
                State after = isForever(*n.kids[1]) ? State{} : now_;
                endLoop(after, s.atBreak);
                return;
            }
            case Kind::For: {
                self().evaluate(*n.kids[1], true);
                self().enterLoop(n);
                State after = now_;
                self().assign(*n.kids[0]);
                Scope s = inScope(n.kids[2]->kids, label, true);
                join(s.atContinue);
                endLoop(after, s.atBreak);
                return;
            }
            case Kind::Try: {
                State handler = self().startTry();
                lines(n.kids[0]->kids);
                const State end = std::move(now_);
                self().endTry(handler);
                now_ = std::move(handler);
                self().startCatch(n);
                lines(n.kids[1]->kids);
                self().endCatch();
                join(end);
                return;
            }
            case Kind::Switch: {
                self().evaluate(*n.kids[0], true);
                const State before = now_;
                now_.clear();
                bool hasDefault = false;
                scopes_.push_back({label, false, false, {}, {}});
                for (size_t i = 1; i < n.kids.size(); i++) {
                    join(before);
                    lines(n.kids[i]->kids.back()->kids);
                    hasDefault |= !n.kids[i]->text.empty();
                }
                if (!hasDefault) join(before);
                State end = std::move(now_), atBreak = std::move(scopes_.back().atBreak);
                scopes_.pop_back();
                leave(end, atBreak);
                return;
            }
            default: throw std::logic_error("not a statement with blocks");
        }
    }
    void endLoop(State& after, State& atBreak) {
        if (!now_.empty()) self().turn();
        self().leaveLoop();
        leave(after, atBreak);
    }

    inline static const std::string NO_LABEL;

    std::vector<Scope> scopes_;
};

} // namespace hbc
