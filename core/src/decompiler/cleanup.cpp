// Decompiler: the clean view.

#include "decompiler/cleanup.h"
#include "decompiler/expression.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace hbc {

namespace {

using js::CAUGHT;
using js::Kind;
using js::Lines;
using js::Node;
using js::NodePtr;

constexpr uint32_t NONE = UINT32_MAX;

bool mentionsArguments(const Node& n) {
    if (n.kind == Kind::Function) return false;
    if (n.kind == Kind::Name && n.text == "arguments") return true;
    for (const auto& k : n.kids)
        if (mentionsArguments(*k)) return true;
    return false;
}

class Cleanup {
public:
    Cleanup(const Lines& code, const CleanupFacts& facts) : facts_(facts) {
        for (uint32_t r = 0; r < facts.regNames.size(); r++) ids_.emplace(facts.regNames[r], r);
        registers_ = static_cast<uint32_t>(facts.regNames.size());
        auto add = [&](const std::string& name) { ids_.emplace(name, static_cast<uint32_t>(ids_.size())); };
        for (const auto& p : facts.paramNames) add(p);
        add("this");
        add("globalThis");
        // Two registers never have the same name, so the numbers above are the indices.
        values_.resize(ids_.size());
        copies_.resize(ids_.size());
        if (!facts.isStrict)
            for (const auto& n : code) paramsAliased_ |= mentionsArguments(*n);
    }

    void run(Lines& code) {
        forwardAll(code);
        do {
            removed_ = false;
            // Each turn finds what is used one loop further away.
            do {
                changed_ = false;
                flow(code, none());
            } while (changed_);
            prune_ = true;
            flow(code, none());
            prune_ = false;
            tidy(code);
            atLoop_.clear();
        } while (removed_);
    }

private:
    // ---- Variables ----------------------------------------------------------

    // The variable that this node reads or writes, NONE for any other expression: the
    // text of a register can also be what it holds, like `module_2.App`.
    uint32_t variable(const Node& n) const {
        if (n.kind == Kind::Reg && n.number < registers_ && facts_.regNames[n.number] == n.text) return n.number;
        if (n.kind != Kind::Reg && n.kind != Kind::Name) return NONE;
        const auto it = ids_.find(n.text);
        return it == ids_.end() ? NONE : it->second;
    }
    bool isNumbered(uint32_t v) const { return v < registers_ && facts_.regNames[v] == "r" + std::to_string(v); }

    // Calls `write` on the registers that `n` assigns, and `read` on the ones it reads.
    template <typename Write, typename Read>
    static void visit(const Node& n, Write write, Read read) {
        auto target = [&](const Node& t) { t.kind == Kind::Reg ? write(t) : visit(t, write, read); };
        switch (n.kind) {
            case Kind::Function: return;
            case Kind::Reg:
            case Kind::Name:
            case Kind::Comment: read(n); return;  // a comment can name the registers of what it stands for
            case Kind::Assign:
                if (n.kids[0]->kind == Kind::Array) for (const auto& t : n.kids[0]->kids) target(*t);
                else target(*n.kids[0]);
                visit(*n.kids[1], write, read);
                return;
            case Kind::Postfix: target(*n.kids[0]); read(*n.kids[0]); return;
            case Kind::For:
                target(*n.kids[0]);
                visit(*n.kids[1], write, read);
                visit(*n.kids[2], write, read);
                return;
            default:
                for (size_t i = 0; i < n.kids.size(); i++) {
                    visit(*n.kids[i], write, read);
                    if (n.kind == Kind::Raw && i < 32 && (n.number >> i & 1)) write(*n.kids[i]);
                }
        }
    }

    // ---- Forward: write each value where it is used --------------------------

    //
    // What each variable can be read as holds on every way to the code being looked at.
    // Going into a block takes it along; after a statement with blocks, what they
    // assign is forgotten, unless the end of the block is not reached.

    using Value = std::shared_ptr<const Node>;
    using Known = std::vector<std::pair<uint32_t, Value>>;

    void forgetAll() {
        for (uint32_t v : known_) { values_[v].reset(); copies_[v].clear(); }
        known_.clear();
    }

    void remember(uint32_t v, Value value) {
        known_.push_back(v);
        if (const uint32_t source = variable(*value); source != NONE) {
            copies_[source].push_back(v);
            known_.push_back(source);
        }
        values_[v] = std::move(value);
    }

    // `v` gets another value.
    void forget(uint32_t v) {
        if (v >= values_.size()) return;
        assigned_.push_back(v);
        values_[v].reset();
        for (uint32_t c : copies_[v])
            if (values_[c] && variable(*values_[c]) == v) values_[c].reset();
        copies_[v].clear();
    }

    Known known() {
        std::sort(known_.begin(), known_.end());
        known_.erase(std::unique(known_.begin(), known_.end()), known_.end());
        Known out;
        for (uint32_t v : known_)
            if (values_[v]) out.emplace_back(v, values_[v]);
        return out;
    }
    void goBackTo(const Known& known) {
        forgetAll();
        for (const auto& [v, value] : known) remember(v, value);
    }

    // Forgets what was assigned while assigned_ went from one size to another.
    void forgetAssigned(size_t from, size_t to) {
        for (size_t i = from; i < to; i++) forget(uint32_t{assigned_[i]});
    }
    // Forgets what `n` assigns anywhere, for code that can run after some of it.
    void forgetAssignedIn(const Node& n) {
        visit(n, [&](const Node& t) { forget(variable(t)); forget(t.number); }, [](const Node&) {});
        forgetParameters(n);
    }
    void forgetParameters(const Node& n) {
        if (n.kind == Kind::Function || n.kind == Kind::Line) return;
        if (n.kind == Kind::Try) forgetNamed(n.text);
        for (const auto& k : n.kids) forgetParameters(*k);
    }
    void forgetNamed(const std::string& name) {
        if (const auto it = ids_.find(name); it != ids_.end()) forget(it->second);
    }

    bool isConstant(const Node& n) const { return n.kind == Kind::Literal && n.text[0] != '/'; }  // not a regexp: a new object

    // Whether `to`, which was just given `value`, can be read as `value` from here on.
    bool canStandFor(const Node& value, uint32_t to) const {
        if (isConstant(value)) return true;
        const uint32_t from = variable(value);
        if (from == NONE || !canMove(value)) return false;
        return !isNumbered(from) || isNumbered(to);  // the name of a parameter says more than r3
    }

    // Whether it makes no difference when, or if, this variable is read.
    bool canMove(const Node& variableNode) const {
        if (variableNode.text == "this") return !facts_.derivedConstructor;
        const uint32_t v = variable(variableNode);
        return !paramsAliased_ || isNumbered(v) || variableNode.text == "globalThis";
    }

    static size_t timesIn(const std::string& text, char placeholder) {
        size_t count = 0;
        for (size_t i = 0; i + 1 < text.size(); i++)
            if (text[i] == '%') count += text[++i] == placeholder;
        return count;
    }

    // Every register read in `n` is read before `n` writes any, except in a Raw that
    // says it writes some.
    void replace(NodePtr& n) {
        switch (n->kind) {
            case Kind::Function: return;
            case Kind::Reg: {
                const uint32_t v = variable(*n);
                if (v != NONE && values_[v]) n = js::clone(*values_[v]);
                return;
            }
            case Kind::Assign:
                if (n->kids[0]->kind == Kind::Array) { for (auto& t : n->kids[0]->kids) replaceInTarget(t); }
                else replaceInTarget(n->kids[0]);
                replace(n->kids[1]);
                return;
            case Kind::Postfix: replaceInTarget(n->kids[0]); return;
            case Kind::Raw:
                if (n->number) return;
                for (size_t i = 0; i < n->kids.size(); i++) {
                    const char digit = static_cast<char>('1' + i);
                    NodePtr& kid = n->kids[i];
                    const bool isRegister = kid->kind == Kind::Reg;
                    // A constant written several times makes long code longer.
                    if (isRegister && timesIn(n->text, digit) > 1)
                        if (const uint32_t v = variable(*kid); v != NONE && values_[v] && isConstant(*values_[v])) continue;
                    replace(kid);
                    // What follows may be a dot, which digits would take as their own.
                    if (isRegister && kid->kind == Kind::Literal && isAsciiDigit(kid->text[0])) kid = js::paren(std::move(kid));
                }
                return;
            default:
                for (auto& k : n->kids) replace(k);
        }
    }
    void replaceInTarget(NodePtr& target) {
        if (target->kind != Kind::Reg) replace(target);
    }

    static bool hasComment(const Node& line) {
        for (const auto& s : line.kids)
            if (s->kind == Kind::Comment) return true;
        return false;
    }

    // The target of a statement `register = value`, else NONE.
    uint32_t assigned(const Node& statement) const {
        if (statement.kind != Kind::Expression || statement.kids[0]->kind != Kind::Assign) return NONE;
        const Node& target = *statement.kids[0]->kids[0];
        return target.kind == Kind::Reg ? variable(target) : NONE;
    }

    void forward(Node& line) {
        if (line.kind != Kind::Line) return;
        const bool explained = hasComment(line);  // the comment is about the value: it stays there
        size_t kept = 0;
        for (auto& s : line.kids) {
            replace(s);
            const uint32_t to = assigned(*s);
            const Node* value = to == NONE ? nullptr : s->kids[0]->kids[1].get();
            if (value && variable(*value) == to) continue;  // r1 = r1
            visit(*s, [&](const Node& n) { forget(variable(n)); forget(n.number); }, [](const Node&) {});
            if (value && !explained && canStandFor(*value, to)) remember(to, js::clone(*value));
            line.kids[kept++] = std::move(s);
        }
        line.kids.resize(kept);
        if (js::endsFlow(line)) forgetAll();  // what follows is not reached
    }

    void forwardAll(Lines& lines) {
        for (auto& n : lines) {
            if (n->kind == Kind::Line) forward(*n);
            else if (n->kind != Kind::Note) enter(*n, NO_LABEL);
        }
    }

    // Whether the code after `lines` can be reached from their end.
    static bool fallsThrough(const Lines& lines) {
        for (size_t i = lines.size(); i-- > 0;) {
            const Node& n = *lines[i];
            if (n.kind == Kind::Note) continue;
            if (n.kind == Kind::If && n.kids.size() > 2) return fallsThrough(n.kids[1]->kids) || fallsThrough(n.kids[2]->kids);
            return !js::endsFlow(n);
        }
        return true;
    }

    // Whether `n`, in the body of a loop, has a `continue` of that loop.
    static bool continues(const Node& n, const std::string& label, bool inOtherLoop = false) {
        if (n.kind == Kind::Function) return false;
        if (n.kind == Kind::Continue) return n.text.empty() ? !inOtherLoop : n.text == label;
        const bool isLoop = n.kind == Kind::While || n.kind == Kind::DoWhile || n.kind == Kind::For;
        for (const auto& k : n.kids)
            if (continues(*k, label, inOtherLoop || isLoop)) return true;
        return false;
    }

    void enter(Node& n, const std::string& label) {
        const size_t start = assigned_.size();
        inside(n, label, start);
        // Each variable once, or the list would double at each level.
        const auto from = assigned_.begin() + static_cast<std::ptrdiff_t>(start);
        std::sort(from, assigned_.end());
        assigned_.erase(std::unique(from, assigned_.end()), assigned_.end());
    }

    void inside(Node& n, const std::string& label, size_t start) {
        switch (n.kind) {
            case Kind::Labeled: enter(*n.kids[0], n.text); return;
            case Kind::Block: {
                const Known before = known();
                forwardAll(n.kids);
                goBackTo(before);  // a `break` can come from anywhere in it
                forgetAssigned(start, assigned_.size());
                return;
            }
            case Kind::If: {
                replace(n.kids[0]);
                const Known before = known();
                forwardAll(n.kids[1]->kids);
                const size_t middle = assigned_.size();
                goBackTo(before);
                if (n.kids.size() > 2) forwardAll(n.kids[2]->kids);
                const size_t end = assigned_.size();
                goBackTo(before);
                if (fallsThrough(n.kids[1]->kids)) forgetAssigned(start, middle);
                if (n.kids.size() > 2 && fallsThrough(n.kids[2]->kids)) forgetAssigned(middle, end);
                return;
            }
            // What no turn of a loop assigns is known in all of it, and after it.
            case Kind::While: {
                forgetAssignedIn(n);
                replace(n.kids[0]);
                const Known always = known();
                forwardAll(n.kids[1]->kids);
                goBackTo(always);
                return;
            }
            case Kind::DoWhile: {
                forgetAssignedIn(n);
                const Known always = known();
                Lines& body = n.kids[0]->kids;
                forwardAll(body);
                if (!fallsThrough(body) || continues(*n.kids[0], label)) goBackTo(always);
                replace(n.kids[1]);
                goBackTo(always);
                return;
            }
            case Kind::For: {
                replace(n.kids[1]);  // once, before the first turn
                forgetAssignedIn(n);
                const Known always = known();
                forwardAll(n.kids[2]->kids);
                goBackTo(always);
                return;
            }
            case Kind::Try: {
                const Known before = known();
                forwardAll(n.kids[0]->kids);
                const size_t middle = assigned_.size();
                goBackTo(before);
                forgetAssigned(start, middle);  // any part of it may have run
                forgetNamed(n.text);
                forwardAll(n.kids[1]->kids);
                const size_t end = assigned_.size();
                goBackTo(before);
                const bool handled = fallsThrough(n.kids[1]->kids);
                if (handled || fallsThrough(n.kids[0]->kids)) forgetAssigned(start, middle);
                if (handled) forgetAssigned(middle, end);
                return;
            }
            case Kind::Switch: {
                replace(n.kids[0]);
                const Known before = known();
                size_t falling = start;  // from here on, assigned by the cases that lead to this one
                for (size_t i = 1; i < n.kids.size(); i++) {
                    goBackTo(before);
                    const size_t end = assigned_.size();
                    forgetAssigned(falling, end);
                    Lines& body = n.kids[i]->kids.back()->kids;
                    forwardAll(body);
                    if (!fallsThrough(body)) falling = assigned_.size();
                }
                const size_t end = assigned_.size();
                goBackTo(before);
                forgetAssigned(start, end);
                return;
            }
            default: throw std::logic_error("not a statement with blocks");
        }
    }

    // ---- Backward: remove what nothing reads ---------------------------------
    //
    // `Live` is the set of variables whose value can still be read. Each function
    // below takes the ones at the end of some code and gives the ones at its start.
    // An assignment that is going to be removed reads nothing, so a chain of them goes
    // away all at once. The code is a tree, but every way through it is followed:
    // jumps, turns of a loop, and exceptions, from any statement that can throw.

    class Live {
    public:
        explicit Live(size_t variables) : words_((variables + 63) / 64) {}
        bool has(uint32_t v) const { return words_[v / 64] >> (v % 64) & 1; }
        void add(uint32_t v) { if (v != NONE) words_[v / 64] |= uint64_t{1} << (v % 64); }
        void remove(uint32_t v) { if (v != NONE) words_[v / 64] &= ~(uint64_t{1} << (v % 64)); }
        bool add(const Live& other) {  // whether that adds any
            uint64_t added = 0;
            for (size_t i = 0; i < words_.size(); i++) {
                added |= other.words_[i] & ~words_[i];
                words_[i] |= other.words_[i];
            }
            return added != 0;
        }

    private:
        std::vector<uint64_t> words_;
    };
    Live none() const { return Live(ids_.size()); }

    // Where `break` and `continue` lead.
    struct Scope {
        const std::string& label;
        const Live* atBreak;
        const Live* atContinue;  // nullptr if not a loop
        bool        isPlain;     // a block, which only a `break` with its label leaves
    };
    const Live& atJump(const Node& jump) const {
        const bool isBreak = jump.kind == Kind::Break;
        for (size_t i = scopes_.size(); i-- > 0;) {
            const Scope& s = scopes_[i];
            if (jump.text.empty() ? !s.isPlain && (isBreak || s.atContinue) : s.label == jump.text)
                return isBreak ? *s.atBreak : *s.atContinue;
        }
        throw std::logic_error("jump out of the function");
    }

    Live inScope(Lines& body, const Live& after, Scope scope) {
        scopes_.push_back(scope);
        Live before = flow(body, after);
        scopes_.pop_back();
        return before;
    }

    void addReads(const Node& n, Live& live) const {
        visit(n, [](const Node&) {}, [&](const Node& r) { read(r, live); });
    }
    void read(const Node& n, Live& live) const {
        if (n.kind != Kind::Comment) { live.add(variable(n)); return; }
        for (size_t i = 0; i < n.text.size();) {
            size_t end = i;
            while (end < n.text.size() && n.text[end] != ' ') end++;
            const auto it = ids_.find(n.text.substr(i, end - i));
            if (it != ids_.end()) live.add(it->second);
            i = end + 1;
        }
    }
    void canThrow(Live& live) const {
        if (atCatch_) live.add(*atCatch_);
    }
    // An expression evaluated on its own: the test of an `if`, for example.
    void evaluate(const Node& n, Live& live) const {
        addReads(n, live);
        canThrow(live);
    }

    Live flow(Lines& lines, Live live) {
        for (size_t i = lines.size(); i-- > 0;) {
            Node& n = *lines[i];
            if (n.kind == Kind::Note) continue;
            if (n.kind != Kind::Line) { live = structured(n, live, NO_LABEL); continue; }
            const bool explained = hasComment(n);
            for (size_t k = n.kids.size(); k-- > 0;)
                if (!statement(*n.kids[k], live, explained)) n.kids.erase(n.kids.begin() + static_cast<std::ptrdiff_t>(k));
        }
        return live;
    }

    // Whether evaluating it does nothing but give a value. Not so for a function: it is
    // code that the reader would not see anywhere else.
    bool isPure(const Node& n) const {
        auto allPure = [&] {
            for (const auto& k : n.kids) if (!isPure(*k)) return false;
            return true;
        };
        switch (n.kind) {
            case Kind::Literal:
            case Kind::Captured: return true;
            case Kind::Reg: return variable(n) == NONE || canMove(n);
            case Kind::Name: return n.number == CAUGHT || (variable(n) != NONE && canMove(n));
            case Kind::Paren:
            case Kind::Array:
            case Kind::Object:
            case Kind::TypeIs:
            case Kind::Conditional: return allPure();
            case Kind::Call: return n.kids[0]->kind == Kind::Name && n.kids[0]->text == "Symbol.for";  // see emptyValue()
            case Kind::Property: return (n.text.empty() || n.kids[0]->kind == Kind::Literal) && isPure(*n.kids[1]);
            case Kind::Unary: return (n.text == "!" || n.text == "typeof ") && allPure();
            case Kind::Binary: return (n.text == "===" || n.text == "!==") && allPure();
            default: return false;
        }
    }

    // Whether `n;` is a statement worth writing, and is not taken for a declaration or
    // a block.
    static bool standsAlone(const Node& n) {
        if (n.kind == Kind::Yield || n.kind == Kind::New) return true;
        if (n.kind == Kind::Unary) return n.text == "await ";
        if (n.kind != Kind::Call) return false;
        const Node* first = &n;
        while (first->kind == Kind::Call || first->kind == Kind::Member || first->kind == Kind::Index) first = first->kids[0].get();
        switch (first->kind) {
            case Kind::Reg: case Kind::Name: case Kind::Literal: case Kind::Captured: case Kind::Paren: case Kind::New: return true;
            default: return false;
        }
    }

    // False if it is to be removed.
    bool statement(Node& s, Live& live, bool explained) {
        switch (s.kind) {
            case Kind::Return:
            case Kind::Throw:
                live = none();
                evaluate(s, live);
                return true;
            case Kind::Break:
            case Kind::Continue:
                live = atJump(s);
                return true;
            case Kind::If: {  // on one line
                Live then = live;
                statement(*s.kids[1], then, true);
                if (s.kids.size() > 2) statement(*s.kids[2], live, true);
                live.add(then);
                evaluate(*s.kids[0], live);
                return true;
            }
            case Kind::Expression: break;
            default: evaluate(s, live); return true;  // it may not get to write
        }
        const uint32_t target = assigned(s);
        const bool pure = target != NONE && isPure(*s.kids[0]->kids[1]);
        if (target != NONE && !explained && !live.has(target) && (isNumbered(target) || !paramsAliased_)) {
            if (pure) return !prune_;
            if (NodePtr& value = s.kids[0]->kids[1]; standsAlone(*value)) {
                evaluate(*value, live);
                if (prune_) s.kids[0] = std::exchange(value, nullptr);
                return true;
            }
        }
        visit(s, [&](const Node& n) { live.remove(variable(n)); }, [](const Node&) {});
        addReads(s, live);
        if (!pure) canThrow(live);
        return true;
    }

    // What is live where the turns of a loop start, as far as known.
    Live& atLoop(const Node& loop) { return atLoop_.try_emplace(&loop, none()).first->second; }

    static bool isForever(const Node& test) { return test.kind == Kind::Literal && test.text == "true"; }

    Live structured(Node& n, const Live& after, const std::string& label) {
        Live before = none();
        switch (n.kind) {
            case Kind::Labeled: return structured(*n.kids[0], after, n.text);
            case Kind::Block: return inScope(n.kids, after, {label, &after, nullptr, true});
            case Kind::If:
                before = flow(n.kids[1]->kids, after);
                before.add(n.kids.size() > 2 ? flow(n.kids[2]->kids, after) : after);
                evaluate(*n.kids[0], before);
                return before;
            case Kind::While: {
                const Live start = atLoop(n);
                before = inScope(n.kids[1]->kids, start, {label, &after, &start, false});
                if (!isForever(*n.kids[0])) before.add(after);
                evaluate(*n.kids[0], before);
                changed_ |= atLoop(n).add(before);
                return before;
            }
            case Kind::DoWhile: {
                Live atTest = atLoop(n);
                if (!isForever(*n.kids[1])) atTest.add(after);
                evaluate(*n.kids[1], atTest);
                before = inScope(n.kids[0]->kids, atTest, {label, &after, &atTest, false});
                changed_ |= atLoop(n).add(before);
                return before;
            }
            case Kind::For: {
                const Live start = atLoop(n);
                before = inScope(n.kids[2]->kids, start, {label, &after, &start, false});
                before.remove(variable(*n.kids[0]));
                before.add(after);
                canThrow(before);
                changed_ |= atLoop(n).add(before);
                evaluate(*n.kids[1], before);
                return before;
            }
            case Kind::Try: {
                Live handler = flow(n.kids[1]->kids, after);
                const auto caught = ids_.find(n.text);
                if (caught != ids_.end()) handler.remove(caught->second);
                const Live* outside = std::exchange(atCatch_, &handler);
                before = flow(n.kids[0]->kids, after);
                atCatch_ = outside;
                return before;
            }
            case Kind::Switch: {
                Live next = after;  // the case below, reached by falling through
                bool hasDefault = false;
                for (size_t i = n.kids.size(); i-- > 1;) {
                    next = inScope(n.kids[i]->kids.back()->kids, next, {label, &after, nullptr, false});
                    before.add(next);
                    hasDefault |= !n.kids[i]->text.empty();
                }
                if (!hasDefault) before.add(after);
                evaluate(*n.kids[0], before);
                return before;
            }
            default: throw std::logic_error("not a statement with blocks");
        }
    }

    // ---- What is left --------------------------------------------------------

    static bool isLineNote(const Node& n) { return n.kind == Kind::Note && n.text.rfind("line ", 0) == 0; }

    // Removes the lines and the blocks that have nothing in them any more.
    void tidy(Lines& lines) {
        Lines kept;
        kept.reserve(lines.size());
        for (auto& n : lines) {
            if (n->kind == Kind::Line ? n->kids.empty() : n->kind != Kind::Note && !keep(*n)) continue;
            if (isLineNote(*n) && !kept.empty() && isLineNote(*kept.back())) kept.pop_back();
            kept.push_back(std::move(n));
        }
        if (!kept.empty() && isLineNote(*kept.back())) kept.pop_back();
        lines = std::move(kept);
    }

    bool keep(Node& n) {
        for (auto& k : n.kids) {
            if (k->kind == Kind::Block) tidy(k->kids);
            else if (k->kind == Kind::Case) tidy(k->kids.back()->kids);
        }
        switch (n.kind) {
            case Kind::Labeled: return n.kids[0]->kind == Kind::Block ? !n.kids[0]->kids.empty() : keep(*n.kids[0]);
            case Kind::Try: return !n.kids[0]->kids.empty();
            case Kind::If:
                if (n.kids.size() > 2 && n.kids[2]->kids.empty()) n.kids.pop_back();
                if (!n.kids[1]->kids.empty()) return true;
                if (n.kids.size() > 2) {
                    n.kids[0] = js::negate(std::move(n.kids[0]));
                    n.kids.erase(n.kids.begin() + 1);
                    return true;
                }
                if (!isPure(*n.kids[0])) return true;
                removed_ = true;  // with what its test reads
                return false;
            default: return true;
        }
    }

    inline static const std::string NO_LABEL;

    const CleanupFacts& facts_;
    std::unordered_map<std::string, uint32_t> ids_;  // name -> variable; a register is its index
    uint32_t registers_ = 0;
    bool paramsAliased_ = false;
    std::vector<Value> values_;                      // what each variable can be read as
    std::vector<std::vector<uint32_t>> copies_;      // the variables that may be read as this one
    std::vector<uint32_t> known_;                    // the ones that the two above have something for
    std::vector<uint32_t> assigned_;                 // what forget() was called on, see enter()
    std::vector<Scope> scopes_;
    const Live* atCatch_ = nullptr;                  // for an exception, if anything here catches it
    std::unordered_map<const Node*, Live> atLoop_;
    bool changed_ = false;                           // one of these grew
    bool prune_ = false;                             // everything is known: change the code
    bool removed_ = false;                           // a test went away: other things may be unused now
};

void collectRegisters(const Node& n, std::set<uint32_t>& out) {
    if (n.kind == Kind::Function) return;
    if (n.kind == Kind::Reg && n.text == "r" + std::to_string(n.number)) out.insert(n.number);
    for (const auto& k : n.kids) collectRegisters(*k, out);
}

} // namespace

void cleanUp(Lines& code, const CleanupFacts& facts) {
    Cleanup(code, facts).run(code);
}

std::string registersIn(const Lines& code) {
    std::set<uint32_t> registers;
    for (const auto& n : code) collectRegisters(*n, registers);
    std::string out;
    for (uint32_t r : registers) out += (out.empty() ? "r" : ", r") + std::to_string(r);
    return out;
}

} // namespace hbc
