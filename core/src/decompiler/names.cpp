// Decompiler: the clean view, the names of the variables.

#include "decompiler/names.h"

#include "decompiler/expression.h"
#include "decompiler/variables.h"

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <utility>

namespace hbc {

namespace {

using js::Kind;
using js::Lines;
using js::Node;

constexpr uint32_t NONE = Variables::NONE;
constexpr size_t MAX_NAME = 40;

bool isUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool isLower(char c) { return c >= 'a' && c <= 'z'; }
bool isNamePart(char c) { return isAsciiLetter(c) || isAsciiDigit(c) || c == '_' || c == '$'; }

// ---- What a value is called ----------------------------------------------------

// Map: map, URL: url, XMLHttpRequest: xmlHttpRequest.
std::string withLowerStart(std::string name) {
    for (size_t i = 0; i < name.size() && isUpper(name[i]); i++) {
        if (i > 0 && i + 1 < name.size() && isLower(name[i + 1])) break;
        name[i] = static_cast<char>(name[i] - 'A' + 'a');
    }
    return name;
}

std::string lastPart(const std::string& path) { return path.substr(path.rfind('.') + 1); }

const Node& withoutParens(const Node& n) {
    if (n.kind == Kind::Paren) return withoutParens(*n.kids[0]);
    return n.kind == Kind::Sequence ? withoutParens(*n.kids.back()) : n;
}

// What the thing that is called is called.
std::string calleeName(const Node& callee) {
    const Node& n = withoutParens(callee);
    switch (n.kind) {
        case Kind::Member: return n.text;
        case Kind::Reg:
        case Kind::Name:
        case Kind::Captured: return lastPart(n.text);
        default: return {};
    }
}

// getUser(): user, isOpen(): isOpen, Object.keys(): keys, Error(): error.
std::string resultName(const Node& callee) {
    const std::string name = calleeName(callee);
    for (const char* whole : {"keys", "values", "entries"}) if (name == whole) return name;
    if (name == "useState" || name == "useReducer") return {};  // two things in an array
    auto startsWith = [&](std::string_view verb) {
        return name.size() > verb.size() && name.compare(0, verb.size(), verb) == 0 && isUpper(name[verb.size()]);
    };
    for (const char* verb : {"is", "has", "can", "should"}) if (startsWith(verb)) return name;
    for (const std::string_view verb : {"get", "create", "make", "build", "fetch", "find", "load", "read", "compute", "use"})
        if (startsWith(verb)) return withLowerStart(name.substr(verb.size()));
    if (callee.kind == Kind::Name && name.size() > 1 && isUpper(name[0]) && isLower(name[1])) return withLowerStart(name);
    return {};
}

std::string functionName(const Node& n) {
    const size_t end = std::min(n.text.find_first_of("({"), n.text.size());
    size_t start = end;
    while (start > 0 && n.text[start - 1] == ' ') start--;
    const size_t last = start;
    while (start > 0 && isNamePart(n.text[start - 1])) start--;
    const std::string name = n.text.substr(start, last - start);
    return name == "function" || name == "class" ? "" : name;
}

// Empty: nothing says it.
std::string nameOfValue(const Node& n) {
    switch (n.kind) {
        case Kind::Paren:
        case Kind::Sequence: return nameOfValue(withoutParens(n));
        // `globalThis.Object`: the name has a meaning already.
        case Kind::Member: return n.kids[0]->text == "globalThis" ? "" : n.text;
        case Kind::Call: return resultName(*n.kids[0]);
        case Kind::New: return withLowerStart(calleeName(*n.kids[0]));
        case Kind::Unary: return n.text == "await " ? nameOfValue(*n.kids[0]) : "";
        case Kind::Binary: return n.text == "||" || n.text == "??" ? nameOfValue(*n.kids[0]) : "";
        case Kind::Conditional: {
            const std::string name = nameOfValue(*n.kids[1]);
            return name.empty() ? nameOfValue(*n.kids[2]) : name;
        }
        case Kind::Function:
        case Kind::Class: return functionName(n);
        case Kind::Name: return n.number == js::CAUGHT ? "error" : "";
        default: return {};
    }
}

// As in r5, r5_2, param_0, f1_slot2, f1_scope80, module_7, func_3: they mean something already.
bool isGenerated(const std::string& name) {
    size_t i = 0;
    while (i < name.size() && isAsciiLetter(name[i])) i++;
    const std::string word = name.substr(0, i);
    if (word == "r" || word == "f" || word == "L" || word == "B") return i < name.size() && isAsciiDigit(name[i]);
    for (const char* start : {"param", "module", "func", "anonymous"})
        if (word == start) return i + 1 < name.size() && name[i] == '_';
    return false;
}

// `name` as it can be used, empty if it can't.
std::string usable(std::string name) {
    name.erase(0, std::min(name.find_first_not_of('_'), name.size()));
    if (name.size() < 2 || name.size() > MAX_NAME || !isValidIdentifier(name) || isGenerated(name)) return {};
    for (const char* bad : {"undefined", "NaN", "Infinity", "eval", "arguments", "async", "of"}) if (name == bad) return {};
    return name;
}

// Whether the first kid is a key and not a variable.
bool hasPlainKey(const Node& n) { return (n.kind == Kind::Property || n.kind == Kind::Method) && n.text.empty(); }

// ---- The names of a function -----------------------------------------------------

class Namer {
public:
    Namer(const CleanupFacts& facts, const SplitRegisters& registers, NameSet& taken)
        : variables_(facts), registers_(registers), taken_(taken), found_(registers.names.size()),
          last_(registers.names.size()) {}

    void run(Lines& code) {
        for (const auto& n : code) look(*n);
        taken_.sort();
        for (auto& n : code) write(*n);
    }

private:
    struct Found {
        std::string name;
        bool        isClear = true;   // no assignment says something else
        bool        isFinal = false;  // `name` is the one to write
    };

    // ---- Which name the assignments of each variable suggest

    Found* foundOf(const Node& target) {
        const uint32_t v = target.kind == Kind::Reg ? variables_.of(target) : NONE;
        return variables_.isNumbered(v) ? &found_[v] : nullptr;
    }
    void suggest(const Node& target, std::string name) {
        if (Found* f = foundOf(target)) suggest(*f, std::move(name));
    }
    static void suggest(Found& found, std::string name) {
        Found* f = &found;
        if (!f->isClear) return;
        if (name.empty() || (!f->name.empty() && f->name != name)) f->isClear = false;
        else f->name = std::move(name);
    }
    // Also adds what the code mentions to the names that are taken.
    void look(const Node& n) {
        taken_.addFrom(n, variables_);
        switch (n.kind) {
            case Kind::Function: return;
            case Kind::Assign: {
                const Node& target = *n.kids[0];
                const Node& value = *n.kids[1];
                if (target.kind == Kind::Array) for (const auto& t : target.kids) suggest(*t, "");
                else if (Found* f = foundOf(target); f && f->isClear && !saysNothing(value, target))
                    suggest(*f, usable(nameOfValue(value)));
                break;
            }
            case Kind::For: {
                const Node& left = *n.kids[0];
                suggest(left.kind == Kind::Declaration ? *left.kids[0] : left, n.text == "in" ? "key" : "");
                break;
            }
            case Kind::Raw:
                for (size_t i = 0; i < n.kids.size() && i < 32; i++) if (n.number >> i & 1) suggest(*n.kids[i], "");
                break;
            default: break;
        }
        for (size_t i = hasPlainKey(n) ? 1 : 0; i < n.kids.size(); i++) look(*n.kids[i]);
    }
    // A constant or a new value in the place of the one that has a name.
    bool saysNothing(const Node& value, const Node& target) const {
        if (value.kind == Kind::Literal || value.kind == Kind::Array || value.kind == Kind::Object) return true;
        return value.kind == Kind::Binary && std::any_of(value.kids.begin(), value.kids.end(), [&](const auto& k) {
            return k->kind == Kind::Reg && k->text == target.text;  // x = x + 1
        });
    }

    // ---- The final names

    const std::string& nameOf(uint32_t v) {
        Found& found = found_[v];
        std::string& name = found.name;
        if (found.isFinal) return name;
        found.isFinal = true;
        if (found.isClear && !name.empty()) {
            const std::string first = name;
            uint32_t n = ++used_[first];
            if (n > 1) name = first + "_" + std::to_string(n);
            while (taken_.has(name) || (n > 1 && used_.count(name))) name = first + "_" + std::to_string(++n);
            used_[first] = n;
            if (n > 1) used_[name]++;
            return name;
        }
        const uint32_t r = registers_.from[v];
        name = "r" + std::to_string(r);
        if (++last_[r] > 1) name += "_" + std::to_string(last_[r]);
        return name;
    }

    void write(Node& n) {
        switch (n.kind) {
            case Kind::Function: return;
            case Kind::Reg:
                if (const uint32_t v = variables_.of(n); variables_.isNumbered(v)) n.text = nameOf(v);
                return;
            case Kind::Comment:
                renameInComment(n.text, [&](const std::string& word) {
                    const uint32_t v = variables_.named(word);
                    return variables_.isNumbered(v) ? nameOf(v) : word;
                });
                return;
            case Kind::Try:
                write(*n.kids[0]);
                if (const uint32_t v = variables_.named(n.text); variables_.isNumbered(v)) {
                    suggest(*variables_.node(v), "error");
                    n.text = nameOf(v);
                }
                write(*n.kids[1]);
                return;
            default:
                for (auto& k : n.kids) write(*k);
        }
    }

    const Variables variables_;
    const SplitRegisters& registers_;
    NameSet& taken_;
    std::vector<Found> found_;    // by variable
    std::vector<uint32_t> last_;  // by register: how many variables are named after it
    std::unordered_map<std::string, uint32_t> used_;  // name: how many variables have it, with a number after
};

} // namespace

void NameSet::add(std::string_view name) {
    const size_t hash = std::hash<std::string_view>{}(name);
    size_t& recent = recent_[hash % recent_.size()];
    if (recent == hash) return;
    recent = hash;
    hashes_.push_back(hash);
}
void NameSet::add(const NameSet& other) { hashes_.insert(hashes_.end(), other.hashes_.begin(), other.hashes_.end()); }

void NameSet::addFrom(std::string_view code) {
    for (size_t i = 0; i < code.size();) {
        if (!isNamePart(code[i])) { i++; continue; }
        size_t end = i;
        while (end < code.size() && isNamePart(code[end])) end++;
        const bool isProperty = i > 0 && code[i - 1] == '.' && !(i > 1 && code[i - 2] == '.');
        if (!isProperty && !isAsciiDigit(code[i])) add(code.substr(i, end - i));
        i = end;
    }
}

void NameSet::addFrom(const Node& n, const Variables& variables) {
    switch (n.kind) {
        case Kind::Reg: if (!variables.isNumbered(variables.of(n))) addFrom(n.text); return;
        case Kind::Name:
        case Kind::Captured:
        case Kind::Code:
        case Kind::Raw:
        case Kind::Var:
        case Kind::Let:
        case Kind::Try: addFrom(n.text); return;
        default: return;
    }
}

void NameSet::addFrom(const Lines& code, const CleanupFacts& facts) {
    const Variables variables(facts);
    auto look = [&](auto&& self, const Node& n) -> void {
        if (n.kind == Kind::Function) return;
        addFrom(n, variables);
        for (size_t i = hasPlainKey(n) ? 1 : 0; i < n.kids.size(); i++) self(self, *n.kids[i]);
    };
    for (const auto& n : code) look(look, *n);
}

void NameSet::sort() {
    std::sort(hashes_.begin(), hashes_.end());
    hashes_.erase(std::unique(hashes_.begin(), hashes_.end()), hashes_.end());
}
bool NameSet::has(std::string_view name) const {
    return std::binary_search(hashes_.begin(), hashes_.end(), std::hash<std::string_view>{}(name));
}

void nameRegisters(Lines& code, const CleanupFacts& facts, const SplitRegisters& registers, NameSet& taken) {
    Namer(facts, registers, taken).run(code);
}

} // namespace hbc
