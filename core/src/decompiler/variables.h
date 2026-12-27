// Private header: the variables of a function, as the clean view sees them.
#pragma once

#include "decompiler/ast.h"
#include "decompiler/cleanup.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace hbc {

// Calls `write` on the registers that `n` assigns, and `read` on the ones it reads.
template <typename Write, typename Read>
void visitRegisters(js::Node& n, Write write, Read read) {
    auto target = [&](js::Node& t) { t.kind == js::Kind::Reg ? write(t) : visitRegisters(t, write, read); };
    switch (n.kind) {
        case js::Kind::Function: return;
        case js::Kind::Reg:
        case js::Kind::Name:
        case js::Kind::Comment: read(n); return;  // a comment can name the registers of what it stands for
        case js::Kind::Assign:
            if (n.kids[0]->kind == js::Kind::Array) for (const auto& t : n.kids[0]->kids) target(*t);
            else target(*n.kids[0]);
            visitRegisters(*n.kids[1], write, read);
            return;
        case js::Kind::Postfix: target(*n.kids[0]); read(*n.kids[0]); return;
        case js::Kind::For:
            target(*n.kids[0]);
            visitRegisters(*n.kids[1], write, read);
            visitRegisters(*n.kids[2], write, read);
            return;
        default:
            for (size_t i = 0; i < n.kids.size(); i++) {
                visitRegisters(*n.kids[i], write, read);
                if (n.kind == js::Kind::Raw && i < 32 && (n.number >> i & 1)) write(*n.kids[i]);
            }
    }
}

// Calls `use` on each word of a comment, which can be the name of a register.
template <typename Use>
void forEachWord(const std::string& text, Use use) {
    for (size_t i = 0; i < text.size();) {
        const size_t end = std::min(text.find(' ', i), text.size());
        use(text.substr(i, end - i));
        i = end + 1;
    }
}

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

// Registers, parameters, `this` and `globalThis`, each with a number: a register its index.
// Registers and names with the same text are the same variable.
class Variables {
public:
    static constexpr uint32_t NONE = UINT32_MAX;

    explicit Variables(const CleanupFacts& facts) : facts_(facts), paramsAliased_(!facts.isStrict && facts.usesArguments) {
        size_ = static_cast<uint32_t>(facts.regNames.size());
        numbered_.resize(size_);
        for (uint32_t r = 0; r < size_; r++) {
            numbered_[r] = isNumber(facts.regNames[r], r);
            if (!numbered_[r]) others_.emplace_back(facts.regNames[r], r);
        }
        auto add = [&](const std::string& name) { if (named(name) == NONE) others_.emplace_back(name, size_++); };
        for (const auto& p : facts.paramNames) add(p);
        add("this");
        add("globalThis");
    }

    size_t size() const { return size_; }

    // The variable that this node reads or writes, NONE for any other expression: the
    // text of a register can also be what it holds, like `module_2.App`.
    uint32_t of(const js::Node& n) const {
        if (n.kind == js::Kind::Reg && n.number < numbered_.size() && facts_.regNames[n.number] == n.text) return n.number;
        return n.kind == js::Kind::Reg || n.kind == js::Kind::Name ? named(n.text) : NONE;
    }
    uint32_t named(const std::string& name) const {
        if (name.size() > 1 && name.size() < 9 && name[0] == 'r') {  // r12
            uint32_t v = 0;
            size_t i = 1;
            for (; i < name.size() && name[i] >= '0' && name[i] <= '9'; i++) v = v * 10 + static_cast<uint32_t>(name[i] - '0');
            if (i == name.size() && isNumbered(v) && facts_.regNames[v] == name) return v;
        }
        for (const auto& [other, v] : others_)
            if (other == name) return v;
        return NONE;
    }

    bool isNumbered(uint32_t v) const { return v < numbered_.size() && numbered_[v]; }

    bool isRegister(uint32_t v) const { return v < numbered_.size(); }
    js::NodePtr node(uint32_t reg) const { return js::reg(reg, facts_.regNames[reg]); }

    // Whether only the assignments written in the code change it.
    bool isPlain(uint32_t v) const { return !paramsAliased_ || isNumbered(v); }

    // Whether it makes no difference when, or if, this variable is read.
    bool canMove(const js::Node& n) const {
        if (n.text == "this") return !facts_.derivedConstructor;
        return n.text == "globalThis" || isPlain(of(n));
    }

    // The target of a statement `register = value`, else NONE.
    uint32_t assigned(const js::Node& statement) const {
        if (statement.kind != js::Kind::Expression || statement.kids[0]->kind != js::Kind::Assign) return NONE;
        const js::Node& target = *statement.kids[0]->kids[0];
        return target.kind == js::Kind::Reg ? of(target) : NONE;
    }

    static bool mentionsArguments(const js::Node& n) {
        if (n.kind == js::Kind::Function) return false;
        if (n.kind == js::Kind::Name && n.text == "arguments") return true;
        for (const auto& k : n.kids)
            if (mentionsArguments(*k)) return true;
        return false;
    }

private:
    // Whether `name` is `r` and this number.
    static bool isNumber(const std::string& name, uint32_t number) {
        size_t i = name.size();
        do {
            if (i-- < 2 || name[i] != static_cast<char>('0' + number % 10)) return false;
            number /= 10;
        } while (number);
        return i == 1 && name[0] == 'r';
    }

    const CleanupFacts& facts_;
    std::vector<bool> numbered_;                            // the registers written rN
    std::vector<std::pair<std::string, uint32_t>> others_;  // the other names: a few
    uint32_t size_ = 0;
    bool paramsAliased_;
};

} // namespace hbc
