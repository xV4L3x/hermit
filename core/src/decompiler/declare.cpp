// Decompiler: the clean view, where each variable is declared.

#include "decompiler/declare.h"

#include "decompiler/variables.h"
#include "decompiler/walk.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace hbc {

namespace {

using js::Kind;
using js::Lines;
using js::Node;
using js::NodePtr;

constexpr uint32_t NONE = Variables::NONE;
constexpr size_t HEADER = SIZE_MAX;  // in the header of a `for`, or as the parameter of a `catch`

struct Block {
    Lines*   lines;
    uint32_t parent;    // NONE for the body of the function
    size_t   at;        // the statement of the parent that it is in
    uint32_t loops;     // how many are around it
    Node*    header;    // the `for` or `try` that has a variable for this block only
    bool     isOpen = true;
};

struct Variable {
    uint32_t block = NONE;       // the smallest one with all the uses so far
    size_t   at = 0;             // the first statement of it with one
    Node*    first = nullptr;    // the statement on that line, if this is one of the block itself
    uint32_t assignments = 0;
};

// The blocks, and in which of them each variable is used.
class Uses {
public:
    Uses(Lines& code, const Variables& variables) : variables_(variables) {
        for (uint32_t v = 0; variables.isRegister(v); v++) list.emplace_back();
        lines(code, NONE, 0, nullptr);
    }

    std::vector<Block> blocks;
    std::vector<Variable> list;

    // Moves the declaration of `v` to the block around the one where it is.
    void goOut(Variable& v) const {
        const Block& b = blocks[v.block];
        v.at = b.at;
        v.block = b.parent;
        v.first = nullptr;
    }

private:
    void lines(Lines& all, uint32_t parent, uint32_t loops, Node* header) {
        const uint32_t block = static_cast<uint32_t>(blocks.size());
        blocks.push_back({&all, parent, at_, loops, header});
        const size_t outside = std::exchange(at_, HEADER);
        const uint32_t around = std::exchange(block_, block);
        if (header && header->kind == Kind::For) assigned(*header->kids[0]);
        if (header && header->kind == Kind::Try) use(variables_.named(header->text));
        for (at_ = 0; at_ < all.size(); at_++) statement(*all[at_], loops);
        block_ = around;
        at_ = outside;
        blocks[block].isOpen = false;
    }
    void lines(Lines& all, uint32_t loops, Node* header = nullptr) { lines(all, block_, loops, header); }

    void statement(Node& n, uint32_t loops) {
        switch (n.kind) {
            case Kind::Note: return;
            case Kind::Line:
                for (auto& s : n.kids) { statement_ = s.get(); expression(*s); }
                statement_ = nullptr;
                return;
            case Kind::Labeled: statement(*n.kids[0], loops); return;
            case Kind::Block: lines(n.kids, loops); return;
            case Kind::If:
                expression(*n.kids[0]);
                lines(n.kids[1]->kids, loops);
                if (n.kids.size() > 2) n.kids[2]->kind == Kind::If ? statement(*n.kids[2], loops) : lines(n.kids[2]->kids, loops);
                return;
            case Kind::While: expression(*n.kids[0]); lines(n.kids[1]->kids, loops + 1); return;
            case Kind::DoWhile: lines(n.kids[0]->kids, loops + 1); expression(*n.kids[1]); return;
            case Kind::For: expression(*n.kids[1]); lines(n.kids[2]->kids, loops + 1, &n); return;
            case Kind::Try: lines(n.kids[0]->kids, loops); lines(n.kids[1]->kids, loops, &n); return;
            case Kind::Switch:
                expression(*n.kids[0]);
                for (size_t i = 1; i < n.kids.size(); i++) lines(n.kids[i]->kids.back()->kids, loops);
                return;
            default: throw std::logic_error("not a statement with blocks");
        }
    }

    void expression(Node& n) {
        visitRegisters(n, [&](Node& t) { assigned(t); }, [&](Node& r) {
            if (r.kind == Kind::Comment) forEachWord(r.text, [&](const std::string& word) { use(variables_.named(word)); });
            else use(variables_.of(r));
        });
    }
    void assigned(Node& target) {
        const uint32_t v = variables_.of(target);
        use(v);
        if (v < list.size()) list[v].assignments++;
    }
    void use(uint32_t number) {
        if (!variables_.isNumbered(number)) return;
        Variable& v = list[number];
        if (v.block == NONE) { v = {block_, at_, statement_, v.assignments}; return; }
        while (!blocks[v.block].isOpen) goOut(v);
    }

    const Variables& variables_;
    uint32_t block_ = NONE;
    size_t at_ = 0;
    Node* statement_ = nullptr;
};

// Finds the variables that can be read in a turn of a loop before that turn assigns them.
//
// The state of each is 0 if it may have no value yet, else 1 more than the number of
// loops around the place where it surely got one, as long as their turn is the same.
class Carried : private Walk<Carried> {
    friend class Walk<Carried>;

public:
    // `slots`: by variable, its place in the states, or NONE.
    Carried(const Variables& variables, const std::vector<uint32_t>& slots, size_t count)
        : outside(count, NONE), variables_(variables), slots_(slots) {
        start_.assign(count, 0);
    }
    void run(Lines& code) {
        now_ = start_;
        lines(code);
    }

    // By slot: the declaration must have fewer loops around than this. NONE: it can be anywhere.
    std::vector<uint32_t> outside;

private:
    uint32_t slotOf(uint32_t v) const { return v < slots_.size() ? slots_[v] : NONE; }

    void read(uint32_t v) {
        const uint32_t s = slotOf(v);
        if (s != NONE && now_[s] <= loops_) outside[s] = std::min(outside[s], std::max(now_[s], 1u));
    }
    void assign(const Node& target) {
        if (const uint32_t s = slotOf(variables_.of(target)); s != NONE) now_[s] = loops_ + 1;
    }
    void evaluate(Node& n, bool always) {
        visitRegisters(n, [](const Node&) {}, [&](Node& r) {
            if (r.kind == Kind::Comment) forEachWord(r.text, [&](const std::string& word) { read(variables_.named(word)); });
            else read(variables_.of(r));
        });
        if (always) visitRegisters(n, [&](const Node& t) { assign(t); }, [](const Node&) {});
    }

    static State meet(State a, const State& b) {
        if (a.empty()) return b;
        if (b.empty()) return a;
        for (size_t i = 0; i < a.size(); i++) a[i] = std::min(a[i], b[i]);
        return a;
    }

    // Each turn finds at least what was there before the first.
    void enterLoop(const Node&) { loops_++; }
    void turn() {}
    void leaveLoop() { loops_--; }
    void leave(State& s) const {
        for (uint32_t& value : s) value = std::min(value, loops_ + 1);
    }
    State startTry() const { return now_; }
    void endTry(const State&) {}
    void startCatch(const Node&) {}
    void endCatch() {}

    const Variables& variables_;
    const std::vector<uint32_t>& slots_;
    uint32_t loops_ = 0;
};

// The variables that `statement` is the first to give a value to, all of them new
// there; empty if there are others, or if it does anything else with them.
std::vector<uint32_t> declaredBy(const Node& statement, const Uses& uses, const Variables& variables) {
    std::vector<uint32_t> out;
    if (statement.kind != Kind::Expression || statement.kids[0]->kind != Kind::Assign) return out;
    const Node& target = *statement.kids[0]->kids[0];
    auto add = [&](const Node& t) {
        const uint32_t v = variables.of(t);
        if (t.kind != Kind::Reg || !variables.isNumbered(v) || uses.list[v].first != &statement) return false;
        if (std::find(out.begin(), out.end(), v) != out.end()) return false;
        out.push_back(v);
        return true;
    };
    if (target.kind == Kind::Array) {
        for (const auto& t : target.kids)
            if (!(t->kind == Kind::Name && (t->text.empty() || t->text == ",")) && !add(*t)) return {};
    } else if (!add(target)) {
        return {};
    }
    // The value can't mention them.
    bool isAlone = true;
    auto check = [&](uint32_t v) { isAlone &= std::find(out.begin(), out.end(), v) == out.end(); };
    visitRegisters(*statement.kids[0]->kids[1], [&](const Node& t) { check(variables.of(t)); }, [&](const Node& r) {
        if (r.kind != Kind::Comment) check(variables.of(r));
    });
    return isAlone ? out : std::vector<uint32_t>{};
}

} // namespace

void declareRegisters(Lines& code, const CleanupFacts& facts) {
    const Variables variables(facts);
    Uses uses(code, variables);

    std::vector<bool> isDone(uses.list.size());
    auto needsPlace = [&](uint32_t v) { return uses.list[v].block != NONE && !isDone[v]; };
    for (uint32_t v = 0; v < uses.list.size(); v++) {
        const Variable& variable = uses.list[v];
        if (!needsPlace(v)) continue;
        if (variable.at == HEADER) {
            Node& header = *uses.blocks[variable.block].header;
            // The one of a `catch` is declared already.
            if (header.kind == Kind::For) header.kids[0] = js::declaration(variable.assignments == 1, js::list(std::move(header.kids[0])));
            isDone[v] = true;
        } else if (variable.first) {
            const std::vector<uint32_t> all = declaredBy(*variable.first, uses, variables);
            if (all.empty()) continue;
            bool isConst = true;
            for (uint32_t d : all) {
                isDone[d] = true;
                isConst &= uses.list[d].assignments == 1;
            }
            Node& s = *variable.first;
            s = std::move(*js::declaration(isConst, std::move(s.kids)));
        }
    }

    // The others need a line of their own.
    std::vector<uint32_t> slots(uses.list.size(), NONE), inLoops;
    for (uint32_t v = 0; v < uses.list.size(); v++)
        if (needsPlace(v) && uses.blocks[uses.list[v].block].loops) {
            slots[v] = static_cast<uint32_t>(inLoops.size());
            inLoops.push_back(v);
        }
    if (!inLoops.empty()) {
        Carried carried(variables, slots, inLoops.size());
        carried.run(code);
        for (size_t i = 0; i < inLoops.size(); i++) {
            Variable& v = uses.list[inLoops[i]];
            while (uses.blocks[v.block].loops >= carried.outside[i]) uses.goOut(v);
        }
    }
    struct Place { uint32_t block; size_t at; uint32_t variable; };
    std::vector<Place> places;
    for (uint32_t v = 0; v < uses.list.size(); v++)
        if (needsPlace(v)) places.push_back({uses.list[v].block, uses.list[v].at, v});
    // From the last one of each block, so that the others stay where they are.
    std::stable_sort(places.begin(), places.end(), [](const Place& a, const Place& b) {
        return a.block != b.block ? a.block < b.block : a.at > b.at;
    });
    for (size_t i = 0, end; i < places.size(); i = end) {
        std::vector<NodePtr> names;
        for (end = i; end < places.size() && places[end].block == places[i].block && places[end].at == places[i].at; end++)
            names.push_back(variables.node(places[end].variable));
        Lines& lines = *uses.blocks[places[i].block].lines;
        size_t at = places[i].at;
        if (at > 0 && lines[at - 1]->kind == Kind::Note) at--;  // which source line it is
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at), js::line(js::declaration(false, std::move(names))));
    }
}

} // namespace hbc
