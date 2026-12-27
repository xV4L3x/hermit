// Decompiler: the clean view.

#include "decompiler/cleanup.h"
#include "decompiler/expression.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <unordered_map>
#include <utility>

namespace hbc {

namespace {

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
        state_.resize(ids_.size());
        if (!facts.isStrict)
            for (const auto& n : code) paramsAliased_ |= mentionsArguments(*n);
    }

    // `inTry`: an exception can lead to code that goes on using the registers.
    // `ends`: the function returns at the end of `lines`.
    void lines(Lines& lines, bool inTry, bool ends) {
        for (size_t i = 0; i < lines.size();) {
            const size_t from = i;
            forgetAll();
            for (; i < lines.size() && isStraight(*lines[i]); i++) forward(*lines[i]);
            const size_t to = i;
            if (i < lines.size()) structured(*lines[i++], inTry);
            backward(lines, from, to, inTry, ends && to == lines.size());
        }
        size_t kept = 0;
        for (auto& l : lines)
            if (l->kind != Kind::Line || !l->kids.empty()) lines[kept++] = std::move(l);
        lines.resize(kept);
    }

private:
    static bool isStraight(const Node& n) { return n.kind == Kind::Line || n.kind == Kind::Note; }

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
            default:
                for (size_t i = 0; i < n.kids.size(); i++) {
                    visit(*n.kids[i], write, read);
                    if (n.kind == Kind::Raw && i < 32 && (n.number >> i & 1)) write(*n.kids[i]);
                }
        }
    }

    // ---- Forward: write each value where it is used --------------------------

    void forgetAll() {
        for (uint32_t v : known_) { values_[v].reset(); copies_[v].clear(); }
        known_.clear();
    }

    void remember(uint32_t v, const Node& value) {
        values_[v] = js::clone(value);
        known_.push_back(v);
        if (const uint32_t source = variable(value); source != NONE) {
            copies_[source].push_back(v);
            known_.push_back(source);
        }
    }

    void forget(uint32_t v) {
        if (v >= values_.size()) return;
        values_[v].reset();
        for (uint32_t c : copies_[v])
            if (values_[c] && variable(*values_[c]) == v) values_[c].reset();
        copies_[v].clear();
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
            if (value && !explained && canStandFor(*value, to)) remember(to, *value);
            line.kids[kept++] = std::move(s);
        }
        line.kids.resize(kept);
        if (js::endsFlow(line)) forgetAll();
    }

    void structured(Node& n, bool inTry) {
        switch (n.kind) {
            case Kind::Labeled: structured(*n.kids[0], inTry); return;
            case Kind::If:
            case Kind::Switch: replace(n.kids[0]); break;
            case Kind::For:    replace(n.kids[1]); break;
            default: break;  // the test of a loop is evaluated at each turn
        }
        forgetAll();
        inside(n, inTry);
    }

    void inside(Node& n, bool inTry) {
        if (n.kind == Kind::Block) { lines(n.kids, inTry, false); return; }
        for (size_t i = 0; i < n.kids.size(); i++)
            if (n.kids[i]->kind == Kind::Block || n.kids[i]->kind == Kind::Case)
                inside(*n.kids[i], inTry || (n.kind == Kind::Try && i == 0));
    }

    // ---- Backward: remove what is assigned again before it is read ------------

    void reset(bool unused) { epoch_++; unused_ = unused; }
    void set(uint32_t v, bool unused) {
        if (v < state_.size()) state_[v] = {epoch_, unused};
    }
    bool isUnused(uint32_t v) const { return state_[v].epoch == epoch_ ? state_[v].unused : unused_; }

    // Whether evaluating it does nothing but give a value.
    bool isPure(const Node& n) const {
        return n.kind == Kind::Literal || (variable(n) != NONE ? canMove(n) : n.kind == Kind::Reg);
    }

    void backward(Lines& lines, size_t from, size_t to, bool inTry, bool ends) {
        if (inTry) return;
        reset(ends);
        for (size_t i = to; i-- > from;) {
            Node& line = *lines[i];
            if (line.kind != Kind::Line || line.kids.empty()) continue;
            if (js::endsFlow(line)) {
                const Kind last = line.kids.back()->kind;
                reset(last == Kind::Return || last == Kind::Throw);
            }
            const bool explained = hasComment(line);
            for (size_t k = line.kids.size(); k-- > 0;) {
                const Node& s = *line.kids[k];
                const uint32_t target = assigned(s);
                if (target != NONE && !explained && isUnused(target) && isPure(*s.kids[0]->kids[1]) &&
                    (isNumbered(target) || !paramsAliased_)) {
                    line.kids.erase(line.kids.begin() + static_cast<std::ptrdiff_t>(k));
                    continue;
                }
                // Other statements may not get to write.
                if (s.kind == Kind::Expression)
                    visit(s, [&](const Node& n) { set(variable(n), true); }, [](const Node&) {});
                visit(s, [](const Node&) {}, [&](const Node& n) { read(n); });
            }
        }
    }

    void read(const Node& n) {
        if (n.kind != Kind::Comment) { set(variable(n), false); return; }
        for (size_t i = 0; i < n.text.size();) {
            size_t end = i;
            while (end < n.text.size() && n.text[end] != ' ') end++;
            const auto it = ids_.find(n.text.substr(i, end - i));
            if (it != ids_.end()) set(it->second, false);
            i = end + 1;
        }
    }

    struct State { uint32_t epoch = 0; bool unused = false; };

    const CleanupFacts& facts_;
    std::unordered_map<std::string, uint32_t> ids_;  // name -> variable; a register is its index
    uint32_t registers_ = 0;
    bool paramsAliased_ = false;
    std::vector<NodePtr> values_;                    // what each variable can be read as
    std::vector<std::vector<uint32_t>> copies_;      // the variables that may be read as this one
    std::vector<uint32_t> known_;                    // the ones that the two above have something for
    std::vector<State> state_;                       // valid if of this epoch, else `unused_`
    uint32_t epoch_ = 0;
    bool unused_ = false;
};

void collectRegisters(const Node& n, std::set<uint32_t>& out) {
    if (n.kind == Kind::Function) return;
    if (n.kind == Kind::Reg && n.text == "r" + std::to_string(n.number)) out.insert(n.number);
    for (const auto& k : n.kids) collectRegisters(*k, out);
}

} // namespace

void cleanUp(Lines& code, const CleanupFacts& facts) {
    Cleanup(code, facts).lines(code, false, true);
}

std::string registersIn(const Lines& code) {
    std::set<uint32_t> registers;
    for (const auto& n : code) collectRegisters(*n, registers);
    std::string out;
    for (uint32_t r : registers) out += (out.empty() ? "r" : ", r") + std::to_string(r);
    return out;
}

} // namespace hbc
