// Decompiler: the clean view, one variable for each use that Hermes makes of a register.
//
// Every assignment gets a number, and so does every place where the assignments that
// come from different ways meet, for each variable they disagree on. The code is
// walked in order with the number that each variable has. A read then joins its number
// with all the ones that reach it: what is left apart is another variable. Places
// where nothing reads the variable any more join nothing.

#include "decompiler/split.h"

#include "decompiler/variables.h"
#include "decompiler/walk.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <utility>

namespace hbc {

namespace {

using js::Kind;
using js::Lines;
using js::Node;

constexpr uint32_t NONE = Variables::NONE;

// Replaces the words of a comment that `rename` has something for.
template <typename Rename>
void renameInComment(std::string& text, Rename rename) {
    std::string out;
    for (size_t i = 0; i <= text.size();) {
        const size_t end = std::min(text.find(' ', i), text.size());
        const std::string word = text.substr(i, end - i);
        if (i) out += ' ';
        out += rename(word);
        i = end + 1;
    }
    text = std::move(out);
}

class Splitter : private Walk<Splitter> {
    friend class Walk<Splitter>;

public:
    explicit Splitter(const CleanupFacts& facts) : facts_(facts), variables_(facts) {}

    SplitRegisters run(Lines& code) {
        SplitRegisters out{facts_.regNames, {}};
        for (uint32_t r = 0; r < out.names.size(); r++) out.from.push_back(r);
        if (!choose(code)) return out;
        now_ = start_;
        lines(code);
        solve();
        rename(out);
        return out;
    }

private:
    // ---- The variables that may be more than one -----------------------------

    // The ones with two assignments, or one and the value that the caller passed.
    bool choose(Lines& code) {
        std::vector<uint32_t> assignments(facts_.regNames.size());
        for (auto& n : code) count(*n, assignments);
        slot_.assign(assignments.size(), NONE);
        for (uint32_t r = 0; r < assignments.size(); r++) {
            const std::string& name = facts_.regNames[r];
            const bool isParameter = std::find(facts_.paramNames.begin(), facts_.paramNames.end(), name) != facts_.paramNames.end();
            if (!variables_.isPlain(r) || (!variables_.isNumbered(r) && !isParameter)) continue;
            if (assignments[r] + isParameter < 2) continue;
            slot_[r] = static_cast<uint32_t>(register_.size());
            start_.push_back(slot_[r]);  // the value at the start
            register_.push_back(r);
            created(NONE);
        }
        return !register_.empty();
    }
    void count(Node& n, std::vector<uint32_t>& assignments) const {
        auto add = [&](uint32_t v) { if (v < assignments.size()) assignments[v]++; };
        visitRegisters(n, [&](const Node& t) { add(registerOf(t)); }, [](const Node&) {});
        addCatches(n, add);
    }
    template <typename Add>
    void addCatches(const Node& n, Add add) const {
        if (n.kind == Kind::Function || n.kind == Kind::Line) return;
        if (n.kind == Kind::Try) add(variables_.named(n.text));
        for (const auto& k : n.kids) addCatches(*k, add);
    }

    // The register that a node is about, also if it is written as what the register holds.
    uint32_t registerOf(const Node& n) const {
        if (n.kind == Kind::Reg) return n.number;
        return n.kind == Kind::Name ? variables_.of(n) : NONE;
    }
    uint32_t slotOf(uint32_t v) const { return v < slot_.size() ? slot_[v] : NONE; }

    // ---- Values --------------------------------------------------------------

    // A new number; `slot`: of the variable, NONE for a meeting of others.
    uint32_t created(uint32_t slot) {
        parent_.push_back(static_cast<uint32_t>(parent_.size()));
        assigned_.push_back(slot);
        first_.push_back(NONE);
        return parent_.back();
    }
    void comesFrom(uint32_t meeting, uint32_t value) {
        if (meeting == value) return;
        edges_.push_back({value, first_[meeting]});
        first_[meeting] = static_cast<uint32_t>(edges_.size() - 1);
    }
    uint32_t find(uint32_t a) {
        while (parent_[a] != a) a = parent_[a] = parent_[parent_[a]];
        return a;
    }
    void same(uint32_t a, uint32_t b) {
        a = find(a);
        b = find(b);
        if (a != b) parent_[std::max(a, b)] = std::min(a, b);
    }

    State meet(State a, const State& b) {
        if (a.empty()) return b;
        if (b.empty()) return a;
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i] == b[i]) continue;
            const uint32_t m = created(NONE);
            comesFrom(m, a[i]);
            comesFrom(m, b[i]);
            a[i] = m;
        }
        return a;
    }

    struct Use {
        Node*    node;
        uint32_t value;
        uint32_t reg;  // what it was
    };

    void read(Node& n) {
        if (n.kind == Kind::Comment) {
            renameInComment(n.text, [&](const std::string& word) {
                const uint32_t s = slotOf(variables_.named(word));
                if (s != NONE) commentUses_.insert({&n, {}}).first->second[word] = now_[s];
                return word;
            });
            return;
        }
        const uint32_t r = registerOf(n);
        if (const uint32_t s = slotOf(r); s != NONE) uses_.push_back({&n, now_[s], r});
    }
    void assign(Node& n) {
        const uint32_t r = registerOf(n);
        const uint32_t s = slotOf(r);
        if (s == NONE) return;
        now_[s] = created(s);
        uses_.push_back({&n, now_[s], r});
    }

    // Reads come before writes. `always`: false if it may stop before it writes.
    void evaluate(Node& n, bool always) {
        targets_.clear();
        bool both = false;  // something is read and written by the same node
        const size_t first = uses_.size();
        visitRegisters(n, [&](Node& t) { targets_.push_back(&t); }, [&](Node& r) { read(r); });
        if (targets_.empty()) return;
        for (const Node* t : targets_)
            for (size_t i = first; i < uses_.size() && !both; i++) both = uses_[i].node == t;
        const size_t reads = uses_.size();
        for (Node* t : targets_) {
            const uint32_t s = slotOf(registerOf(*t));
            if (s == NONE) continue;
            const uint32_t before = now_[s];
            assign(*t);
            if (!always) {
                const uint32_t after = now_[s];
                now_[s] = created(NONE);
                comesFrom(now_[s], before);
                comesFrom(now_[s], after);
            }
        }
        if (!both) return;
        // The code reads and writes these in an order that only its text tells.
        for (size_t i = first; i < reads; i++)
            for (size_t k = reads; k < uses_.size(); k++)
                if (uses_[i].reg == uses_[k].reg) same(uses_[i].value, uses_[k].value);
    }

    // ---- The ways through the code: see Walk ----------------------------------

    void line(Node& n) {
        const size_t first = parent_.size();
        Walk::line(n);
        // The steps of one instruction: a variable for each would only make it longer.
        if (std::count_if(assigned_.begin() + static_cast<std::ptrdiff_t>(first), assigned_.end(),
                          [](uint32_t s) { return s != NONE; }) < 2) return;
        perSlot_.clear();
        for (size_t d = first; d < parent_.size(); d++) {
            if (assigned_[d] == NONE) continue;
            const auto [it, isNew] = perSlot_.try_emplace(assigned_[d], static_cast<uint32_t>(d));
            if (!isNew) same(it->second, static_cast<uint32_t>(d));
        }
    }

    // The variables that a loop assigns can have at each turn what the turn before left.
    void enterLoop(Node& n) {
        std::vector<uint32_t> slots;
        auto add = [&](uint32_t v) { if (const uint32_t s = slotOf(v); s != NONE) slots.push_back(s); };
        visitRegisters(n, [&](const Node& t) { add(registerOf(t)); }, [](const Node&) {});
        addCatches(n, add);
        std::sort(slots.begin(), slots.end());
        slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
        turns_.emplace_back();
        for (uint32_t s : slots) {
            const uint32_t m = created(NONE);
            comesFrom(m, now_[s]);
            now_[s] = m;
            turns_.back().emplace_back(s, m);
        }
    }
    void turn() {
        for (const auto& [s, m] : turns_.back()) comesFrom(m, now_[s]);
    }
    void leaveLoop() { turns_.pop_back(); }
    void leave(State&) {}

    State startTry() {
        tries_.push_back(parent_.size());
        return now_;
    }
    // Any of the assignments in it may be the last one before the exception.
    void endTry(State& handler) {
        const size_t first = tries_.back();
        tries_.pop_back();
        std::map<uint32_t, uint32_t> meetings;
        for (size_t d = first, end = parent_.size(); d < end; d++) {
            const uint32_t s = assigned_[d];
            if (s == NONE) continue;
            const auto [it, isNew] = meetings.try_emplace(s, 0);
            if (isNew) {
                it->second = created(NONE);
                comesFrom(it->second, handler[s]);
                handler[s] = it->second;
            }
            comesFrom(it->second, static_cast<uint32_t>(d));
        }
    }
    // The parameter is a variable only in the handler.
    void startCatch(Node& n) {
        const uint32_t caught = variables_.named(n.text);
        const uint32_t s = slotOf(caught);
        catches_.emplace_back(s, s == NONE ? NONE : now_[s]);
        if (s == NONE) return;
        now_[s] = created(s);
        uses_.push_back({&n, now_[s], caught});
    }
    void endCatch() {
        const auto [s, outside] = catches_.back();
        catches_.pop_back();
        if (s != NONE && !now_.empty()) now_[s] = outside;
    }

    // ---- The new variables -----------------------------------------------------

    void solve() {
        std::vector<uint32_t> work;
        std::vector<bool> isRead(parent_.size());
        auto reach = [&](uint32_t v) {
            if (first_[v] == NONE || isRead[v]) return;
            isRead[v] = true;
            work.push_back(v);
        };
        for (const Use& u : uses_) reach(u.value);
        for (const auto& [node, words] : commentUses_)
            for (const auto& [word, value] : words) reach(value);
        while (!work.empty()) {
            const uint32_t m = work.back();
            work.pop_back();
            for (uint32_t e = first_[m]; e != NONE; e = edges_[e].next) {
                same(m, edges_[e].value);
                reach(edges_[e].value);
            }
        }
    }

    void rename(SplitRegisters& out) {
        std::vector<uint32_t> numbers(parent_.size(), NONE);
        std::vector<bool> isTaken(register_.size());
        // What has the value at the start keeps the name.
        for (const Use& u : uses_)
            if (const uint32_t root = find(u.value); root < register_.size()) {
                numbers[root] = u.reg;
                isTaken[root] = true;
            }
        auto numberOf = [&](uint32_t value, uint32_t reg) {
            uint32_t& number = numbers[find(value)];
            if (number != NONE) return number;
            if (variables_.isNumbered(reg) && !isTaken[slot_[reg]]) {
                isTaken[slot_[reg]] = true;
                return number = reg;
            }
            number = static_cast<uint32_t>(out.names.size());
            out.names.push_back("r" + std::to_string(number));
            out.from.push_back(reg);
            return number;
        };
        for (const Use& u : uses_) {
            const uint32_t number = numberOf(u.value, u.reg);
            if (number == u.reg) continue;
            if (u.node->kind == Kind::Try) { u.node->text = out.names[number]; continue; }
            if (variables_.of(*u.node) != NONE) u.node->text = out.names[number];
            u.node->kind = Kind::Reg;
            u.node->number = number;
        }
        for (auto& [node, words] : commentUses_)
            renameInComment(node->text, [&](const std::string& word) {
                const auto it = words.find(word);
                return it == words.end() ? word : out.names[numberOf(it->second, variables_.named(word))];
            });
    }

    struct Edge { uint32_t value, next; };

    const CleanupFacts& facts_;
    const Variables variables_;
    std::vector<uint32_t> slot_;      // by register: its index in the states, or NONE
    std::vector<uint32_t> register_;  // the opposite
    std::vector<uint32_t> parent_;    // the values joined so far
    std::vector<uint32_t> assigned_;  // by value: the slot that an assignment writes
    std::vector<uint32_t> first_;     // by value: of a meeting, its first edge
    std::vector<Edge> edges_;
    std::vector<Use> uses_;
    std::map<Node*, std::map<std::string, uint32_t>> commentUses_;
    std::vector<Node*> targets_;
    std::map<uint32_t, uint32_t> perSlot_;
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> turns_;  // of each loop around: slot, meeting
    std::vector<size_t> tries_;                                      // the first value made in each `try` around
    std::vector<std::pair<uint32_t, uint32_t>> catches_;             // slot, what it is outside
};

} // namespace

SplitRegisters splitRegisters(Lines& code, const CleanupFacts& facts) { return Splitter(facts).run(code); }

void nameRegisters(Lines& code, const CleanupFacts& facts, const SplitRegisters& registers) {
    const Variables variables(facts);
    std::vector<std::string> names(registers.names.size());  // the ones seen
    std::vector<uint32_t> last(registers.names.size());
    auto nameOf = [&](uint32_t v) -> const std::string& {
        if (!names[v].empty()) return names[v];
        const uint32_t r = registers.from[v];
        names[v] = "r" + std::to_string(r);
        if (++last[r] > 1) names[v] += "_" + std::to_string(last[r]);
        return names[v];
    };
    auto visit = [&](auto&& self, Node& n) -> void {
        if (n.kind == Kind::Function) return;
        if (n.kind == Kind::Reg) {
            if (const uint32_t v = variables.of(n); variables.isNumbered(v)) n.text = nameOf(v);
        } else if (n.kind == Kind::Comment) {
            renameInComment(n.text, [&](const std::string& word) {
                const uint32_t v = variables.named(word);
                return variables.isNumbered(v) ? nameOf(v) : word;
            });
        }
        if (n.kind == Kind::Try) {
            self(self, *n.kids[0]);
            if (const uint32_t v = variables.named(n.text); variables.isNumbered(v)) n.text = nameOf(v);
            self(self, *n.kids[1]);
            return;
        }
        for (auto& k : n.kids) self(self, *k);
    };
    for (auto& n : code) visit(visit, *n);
}

} // namespace hbc
