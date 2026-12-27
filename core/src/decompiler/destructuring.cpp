// Decompiler: the clean view, `[a, b] = o` from the calls of its iterator.
//
// Hermes compiles `[a, b] = o` to calls of next() and tests of whether the iterator is
// done, in blocks that change with the version, the optimisations and the number of
// variables. So the shape of the code is not looked at. It is run instead, on symbols,
// once for each number of items that the iterable can have. The language says what
// must happen each time: which calls, which stores, and what the variables hold.

#include "decompiler/destructuring.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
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
constexpr size_t MAX_LINES = 300;   // from the iterator to its end
constexpr uint32_t MAX_ITEMS = 32;

struct Value {
    enum Type : uint8_t { BEFORE, UNDEFINED, CONSTANT, ITEM, ITERATOR, BOOLEAN } type = BEFORE;
    uint32_t number = 0;             // BEFORE: what this variable held; ITEM: which; BOOLEAN: 0 or 1
    const Node* constant = nullptr;

    bool operator==(const Value& o) const {
        return type == o.type && number == o.number && (!constant ? !o.constant : o.constant && constant->text == o.constant->text);
    }
};

struct Event {
    enum Type : uint8_t { NEXT, CLOSE, STORE } type;
    const Node* target = nullptr;  // STORE: a variable of other functions too
    Value value;

    bool operator==(const Event& o) const {
        return type == o.type && value == o.value && (!target || target->text == o.target->text);
    }
};

// One run of the statements, on an iterable with `items` items.
class Run {
public:
    Run(const Variables& variables, uint32_t items) : variables_(variables), items_(items) {}

    // False if there is something that is not part of a destructuring.
    bool lines(const Lines& all, size_t from, size_t to) {
        for (size_t i = from; i < to; i++) {
            const Node& n = *all[i];
            if (n.kind == Kind::Note) continue;
            if (n.kind == Kind::Line ? !line(n) : !branch(n)) return false;
        }
        return true;
    }

    void set(uint32_t v, Value value) { values[v] = value; }

    std::map<uint32_t, Value> values;  // of the variables assigned
    std::vector<Event> events;
    uint32_t calls = 0;                // of next()

private:
    bool line(const Node& n) {
        if (next(n)) return true;
        for (const auto& s : n.kids) if (!statement(*s)) return false;
        return true;
    }

    bool branch(const Node& n) {
        if (n.kind != Kind::If || n.kids[1]->kind != Kind::Block) return false;
        const auto test = value(*n.kids[0]);
        if (!test || test->type != Value::BOOLEAN) return false;
        if (test->number) return lines(n.kids[1]->kids, 0, n.kids[1]->kids.size());
        return n.kids.size() < 3 || lines(n.kids[2]->kids, 0, n.kids[2]->kids.size());
    }

    // `r0 = r5.next(); if (r0.done) r0 = r5 = undefined; else r0 = r0.value;`
    bool next(const Node& n) {
        if (n.kids.size() != 2 || n.kids[1]->kind != Kind::If || n.kids[1]->kids.size() != 3) return false;
        const uint32_t item = variables_.assigned(*n.kids[0]);
        if (item == NONE) return false;
        const Node& call = *n.kids[0]->kids[0]->kids[1];
        if (call.kind != Kind::Call || call.kids.size() != 1 || !isMember(*call.kids[0], "next")) return false;
        const auto iterator = value(*call.kids[0]->kids[0]);
        const Node& test = *n.kids[1]->kids[0];
        const Node& atEnd = *n.kids[1]->kids[1];
        const Node& otherwise = *n.kids[1]->kids[2];
        if (!iterator || iterator->type != Value::ITERATOR || calls > MAX_ITEMS) return false;
        if (!isMember(test, "done") || variables_.of(*test.kids[0]) != item) return false;
        if (variables_.assigned(atEnd) != item || variables_.assigned(otherwise) != item) return false;
        const Node& both = *atEnd.kids[0]->kids[1];
        if (both.kind != Kind::Assign || both.kids[1]->text != "undefined") return false;
        const uint32_t done = variables_.of(*both.kids[0]);
        const Node& taken = *otherwise.kids[0]->kids[1];
        if (done == NONE || !isMember(taken, "value") || variables_.of(*taken.kids[0]) != item) return false;

        events.push_back({Event::NEXT, nullptr, {}});
        if (calls < items_) set(item, {Value::ITEM, calls});
        else { set(done, {Value::UNDEFINED}); set(item, {Value::UNDEFINED}); }
        calls++;
        return true;
    }

    static bool isMember(const Node& n, const char* property) { return n.kind == Kind::Member && n.text == property; }

    bool statement(const Node& s) {
        if (s.kind == Kind::Raw && s.text == "%1?.return?.();") {
            const auto iterator = value(*s.kids[0]);
            if (!iterator || (iterator->type != Value::ITERATOR && iterator->type != Value::UNDEFINED)) return false;
            if (iterator->type == Value::ITERATOR) events.push_back({Event::CLOSE, nullptr, {}});
            return true;
        }
        if (s.kind != Kind::Expression || s.kids[0]->kind != Kind::Assign) return false;
        const Node& target = *s.kids[0]->kids[0];
        const auto stored = value(*s.kids[0]->kids[1]);
        if (!stored) return false;
        if (target.kind == Kind::Captured) { events.push_back({Event::STORE, &target, *stored}); return true; }
        const uint32_t v = variables_.assigned(s);
        if (v == NONE || !variables_.isPlain(v)) return false;
        set(v, *stored);
        return true;
    }

    std::optional<Value> value(const Node& n) const {
        switch (n.kind) {
            case Kind::Reg:
            case Kind::Name: {
                const uint32_t v = variables_.of(n);
                if (v == NONE || !variables_.canMove(n)) return std::nullopt;
                const auto it = values.find(v);
                return it == values.end() ? Value{Value::BEFORE, v} : it->second;
            }
            case Kind::Literal:
                if (n.text[0] == '/') return std::nullopt;  // a new object each time
                return n.text == "undefined" ? Value{Value::UNDEFINED} : Value{Value::CONSTANT, 0, &n};
            case Kind::Paren: return value(*n.kids[0]);
            case Kind::Unary: {
                const auto a = value(*n.kids[0]);
                if (n.text != "!" || !a || (a->type != Value::BOOLEAN && a->type != Value::UNDEFINED)) return std::nullopt;
                return Value{Value::BOOLEAN, a->type == Value::UNDEFINED || !a->number};
            }
            case Kind::Binary: {
                if (n.text != "===" && n.text != "!==") return std::nullopt;
                const auto a = value(*n.kids[0]), b = value(*n.kids[1]);
                auto known = [](const auto& x) { return x && (x->type == Value::UNDEFINED || x->type == Value::ITERATOR); };
                if (!known(a) || !known(b)) return std::nullopt;
                return Value{Value::BOOLEAN, (a->type == b->type) == (n.text == "===")};
            }
            default: return std::nullopt;
        }
    }

    const Variables& variables_;
    const uint32_t items_;
};

// `it = o[Symbol.iterator]();`
bool takesIterator(const Node& line, const Variables& variables) {
    if (line.kind != Kind::Line || line.kids.size() != 1 || variables.assigned(*line.kids[0]) == NONE) return false;
    const Node& call = *line.kids[0]->kids[0]->kids[1];
    if (call.kind != Kind::Call || call.kids.size() != 1 || call.kids[0]->kind != Kind::Index) return false;
    const Node& key = *call.kids[0]->kids[1];
    return key.kind == Kind::Name && key.text == "Symbol.iterator";
}

bool isClose(const Node& s) { return s.kind == Kind::Raw && s.text == "%1?.return?.();"; }

// Whether the last thing done is to close an iterator, always or not.
bool endsWithClose(const Node& n) {
    if (n.kind == Kind::Line) return n.kids.size() == 1 && isClose(*n.kids[0]);
    return n.kind == Kind::If && n.kids.size() == 2 && n.kids[1]->kind == Kind::Block && !n.kids[1]->kids.empty() &&
           endsWithClose(*n.kids[1]->kids.back());
}

} // namespace

size_t rebuildDestructuring(Lines& lines, size_t last, const Variables& variables,
                            const std::function<bool(uint32_t)>& isLive, const std::function<bool(uint32_t)>& inCatch) {
    if (!endsWithClose(*lines[last])) return 0;
    size_t first = last;
    while (!takesIterator(*lines[first], variables))
        if (first-- == 0 || last - first > MAX_LINES) return 0;
    const uint32_t iterator = variables.assigned(*lines[first]->kids[0]);
    if (!variables.isPlain(iterator)) return 0;

    auto run = [&](uint32_t items) -> std::optional<Run> {
        Run r(variables, items);
        r.set(iterator, {Value::ITERATOR});
        return r.lines(lines, first + 1, last + 1) ? std::optional<Run>(std::move(r)) : std::nullopt;
    };
    const auto full = run(UINT32_MAX);
    if (!full || full->calls > MAX_ITEMS) return 0;
    const uint32_t count = full->calls;
    std::vector<Run> runs;  // with 0 items, 1 item...
    for (uint32_t items = 0; items < count; items++) {
        auto r = run(items);
        if (!r) return 0;
        runs.push_back(std::move(*r));
    }
    runs.push_back(*full);

    // Where each item goes: a store, or a register.
    std::vector<const Node*> stores(count);
    for (const Event& e : full->events)
        if (e.type == Event::STORE) {
            if (e.value.type != Value::ITEM || stores[e.value.number]) return 0;
            stores[e.value.number] = e.target;
        }
    for (uint32_t items = 0; items <= count; items++) {
        std::vector<Event> expected;
        for (uint32_t i = 0; i < count; i++) {
            if (i <= items) expected.push_back({Event::NEXT, nullptr, {}});
            if (stores[i]) expected.push_back({Event::STORE, stores[i], i < items ? Value{Value::ITEM, i} : Value{Value::UNDEFINED}});
        }
        if (items == count) expected.push_back({Event::CLOSE, nullptr, {}});
        if (runs[items].events != expected) return 0;
    }

    std::set<uint32_t> written;
    for (const Run& r : runs) for (const auto& entry : r.values) written.insert(entry.first);
    std::vector<uint32_t> targets(count, NONE);
    std::vector<std::pair<uint32_t, NodePtr>> after;  // what else the registers get
    for (uint32_t v : written) {
        if (inCatch(v)) return 0;
        if (!isLive(v)) continue;
        std::vector<Value> ends;
        for (const Run& r : runs) {
            const auto it = r.values.find(v);
            ends.push_back(it == r.values.end() ? Value{Value::BEFORE, v} : it->second);
        }
        const Value& end = ends.back();
        if (end.type == Value::ITEM) {
            for (uint32_t items = 0; items < count; items++)
                if (!(ends[items] == (end.number < items ? end : Value{Value::UNDEFINED}))) return 0;
            uint32_t& target = targets[end.number];
            if (target != NONE) after.emplace_back(v, variables.node(target));
            else if (stores[end.number]) return 0;
            else target = v;
            continue;
        }
        for (const Value& e : ends) if (!(e == end)) return 0;
        if (end.type == Value::UNDEFINED) after.emplace_back(v, js::undefined());
        else if (end.type == Value::CONSTANT) after.emplace_back(v, js::clone(*end.constant));
        else if (end.type == Value::BEFORE && end.number != v && !written.count(end.number) && variables.isRegister(end.number))
            after.emplace_back(v, variables.node(end.number));
        else return 0;
    }

    std::vector<NodePtr> pattern;
    for (uint32_t i = 0; i < count; i++)
        pattern.push_back(stores[i] ? js::clone(*stores[i]) : targets[i] != NONE ? variables.node(targets[i])
                          // An empty place; a comma at the end would not count.
                          : js::name(i + 1 == count ? "," : ""));
    Node& start = *lines[first];
    NodePtr source = std::move(start.kids[0]->kids[0]->kids[1]->kids[0]->kids[0]);
    start.kids[0] = js::expression(js::assign(js::array(std::move(pattern)), std::move(source)));
    const auto at = lines.begin() + static_cast<std::ptrdiff_t>(first) + 1;
    lines.erase(at, at + static_cast<std::ptrdiff_t>(last - first));
    for (size_t i = 0; i < after.size(); i++)
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(first + 1 + i),
                     js::line(js::expression(js::assign(variables.node(after[i].first), std::move(after[i].second)))));
    return first + 1 + after.size();
}

} // namespace hbc
