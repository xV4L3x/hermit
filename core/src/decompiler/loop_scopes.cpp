// Decompiler: where to declare the variables captured in a loop.

#include "decompiler/loop_scopes.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <unordered_map>
#include <utility>

namespace hbc {

namespace {

using js::Kind;
using js::Lines;
using js::Node;
using js::NodePtr;

constexpr size_t NONE = SIZE_MAX;

bool isMark(const Node& line, uint32_t scope) {
    return line.kind == Kind::Line && line.kids[0]->kind == Kind::NewScope && line.kids[0]->number == scope;
}

// The blocks of a function, and where in them an environment is made and used.
// Positions count the statements in the order they are written.
class Usage {
public:
    enum class Runs : uint8_t { Function, Once, Loop, Labels };  // Labels: the inside of a switch

    struct Block {
        Runs   runs;
        size_t parent;       // NONE for the body of the function
        size_t first, last;  // positions; empty if last < first
        Lines* lines;        // nullptr for Labels: nothing can be declared there
    };
    struct Mark { size_t at, block; Node* line; };
    struct Use  { size_t at; Node* node; bool inClosure; };

    Usage(Lines& code, uint32_t scope, const std::vector<LoopVariable>& variables) : scope_(scope) {
        for (const auto& v : variables) wanted_.emplace(v.id, &v);
        lines(code, Runs::Function, NONE);
    }

    const LoopVariable& variable(const Use& u) const { return *wanted_.at(u.node->number); }

    std::vector<Block> blocks;
    std::vector<Mark>  marks;
    std::vector<Use>   uses;

private:
    size_t open(Runs runs, size_t parent, Lines* lines) {
        blocks.push_back({runs, parent, next_, 0, lines});
        return blocks.size() - 1;
    }
    void close(size_t block) { blocks[block].last = next_ - 1; }

    void lines(Lines& all, Runs runs, size_t parent) {
        const size_t block = open(runs, parent, &all);
        for (auto& n : all) {
            at_ = next_++;
            if (isMark(*n, scope_)) marks.push_back({at_, block, n.get()});
            else statement(*n, block);
        }
        close(block);
    }

    void statement(Node& n, size_t block) {
        switch (n.kind) {
            case Kind::Labeled: statement(*n.kids[0], block); break;
            case Kind::Block:   lines(n.kids, Runs::Once, block); break;
            case Kind::If:
                expression(*n.kids[0], false);
                for (size_t i = 1; i < n.kids.size(); i++) lines(n.kids[i]->kids, Runs::Once, block);
                break;
            case Kind::Try:
                for (auto& k : n.kids) lines(k->kids, Runs::Once, block);
                break;
            case Kind::While:
                expression(*n.kids[0], false);
                lines(n.kids[1]->kids, Runs::Loop, block);
                break;
            case Kind::DoWhile:
                lines(n.kids[0]->kids, Runs::Loop, block);
                at_ = next_++;  // the test is after the body
                expression(*n.kids[1], false);
                break;
            case Kind::For:
                expression(*n.kids[0], false);
                expression(*n.kids[1], false);
                lines(n.kids[2]->kids, Runs::Loop, block);
                break;
            case Kind::Switch: {
                expression(*n.kids[0], false);
                const size_t labels = open(Runs::Labels, block, nullptr);
                for (size_t i = 1; i < n.kids.size(); i++) {
                    at_ = next_++;
                    lines(n.kids[i]->kids.back()->kids, Runs::Labels, labels);
                }
                close(labels);
                break;
            }
            default: expression(n, false); break;
        }
    }

    // `inClosure`: in the body of a function made at this position.
    void expression(Node& n, bool inClosure) {
        if (n.kind == Kind::Captured && wanted_.count(n.number)) uses.push_back({at_, &n, inClosure});
        for (auto& k : n.kids) expression(*k, inClosure || n.kind == Kind::Function);
    }

    const uint32_t scope_;
    std::unordered_map<uint32_t, const LoopVariable*> wanted_;
    size_t next_ = 0, at_ = 0;
};

struct Placement {
    size_t      first, last;  // positions where the variables are those of this turn
    const Node* before;       // the statement to declare them before
};

// The smallest block around the mark that holds every use, up to the body of the loop.
std::optional<Placement> placeFor(const Usage& u, const Usage::Mark& mark) {
    using Runs = Usage::Runs;
    for (size_t i = mark.block;; i = u.blocks[i].parent) {
        const Usage::Block& b = u.blocks[i];
        if (b.runs == Runs::Function) return std::nullopt;  // not in a loop that was recognised
        if (b.runs == Runs::Labels) continue;  // nothing can be declared for all the cases inside the switch
        auto holdsAll = [&](size_t first) {
            return std::all_of(u.uses.begin(), u.uses.end(), [&](const auto& use) { return use.at >= first && use.at <= b.last; });
        };
        const bool alone = std::none_of(u.marks.begin(), u.marks.end(), [&](const auto& m) {
            return m.at != mark.at && m.at >= b.first && m.at <= b.last; });
        if (i == mark.block && alone && holdsAll(mark.at)) return Placement{mark.at, b.last, mark.line};
        if (holdsAll(b.first) || b.runs == Runs::Loop) return Placement{b.first, b.last, b.lines->front().get()};
    }
}

NodePtr statement(NodePtr n) { return js::line(std::move(n)); }

// Puts `declaration` (if any) before the statements in `before`, and `made` (if any)
// in place of the marks.
void rewrite(Lines& code, uint32_t scope, const std::set<const Node*>& before, const Node* declaration, const Node* made) {
    Lines out;
    out.reserve(code.size() + 1);
    for (auto& n : code) {
        if (declaration && before.count(n.get())) out.push_back(statement(js::clone(*declaration)));
        if (isMark(*n, scope)) {
            if (made) out.push_back(statement(js::clone(*made)));
            continue;
        }
        // The blocks inside; the closures of a line are not this function's.
        if (n->kind != Kind::Line) {
            std::vector<Node*> work{n.get()};
            while (!work.empty()) {
                Node* at = work.back();
                work.pop_back();
                if (at->kind == Kind::Block) rewrite(at->kids, scope, before, declaration, made);
                else for (auto& k : at->kids) work.push_back(k.get());
            }
        }
        out.push_back(std::move(n));
    }
    code = std::move(out);
}

} // namespace

std::optional<std::string> declareInLoop(Lines& code, uint32_t scope, const std::vector<LoopVariable>& variables,
                                         const std::string& object) {
    const Usage usage(code, scope, variables);
    if (usage.marks.empty()) return usage.uses.empty() ? std::optional<std::string>("") : std::nullopt;
    auto giveUp = [&]() -> std::optional<std::string> {
        rewrite(code, scope, {}, nullptr, nullptr);
        return std::nullopt;
    };

    std::vector<Placement> places;
    std::set<const Node*> before;
    for (const auto& m : usage.marks) {
        const auto place = placeFor(usage, m);
        if (!place) return giveUp();
        places.push_back(*place);
        before.insert(place->before);
    }
    auto inPlace = [&](size_t at) {
        return std::any_of(places.begin(), places.end(), [&](const Placement& p) { return at >= p.first && at <= p.last; });
    };
    bool usedAfter = false;
    for (const auto& u : usage.uses) {
        if (inPlace(u.at)) continue;
        usedAfter = true;
        // A closure made there would have to keep the object of that moment.
        if (u.inClosure) return giveUp();
    }

    if (!usedAfter) {
        std::string names;
        for (const auto& v : variables) names += (names.empty() ? "" : ", ") + v.name;
        const NodePtr declaration = js::node(Kind::Let, names);
        rewrite(code, scope, before, names.empty() ? nullptr : declaration.get(), nullptr);
        return "";
    }
    const std::string last = object + "_last";
    for (const auto& u : usage.uses) {
        const std::string property = usage.variable(u).property;
        const std::string& holder = inPlace(u.at) ? object : last;
        *u.node = std::move(*js::member(js::name(holder), property));
    }
    const NodePtr declaration = js::node(Kind::Let, object);
    const NodePtr made = js::expression(js::assign(js::name(object), js::assign(js::name(last), js::object({}))));
    rewrite(code, scope, before, declaration.get(), made.get());
    return last;
}

} // namespace hbc
