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

// Registers, parameters, `this` and `globalThis`, each with a number: a register its index.
// Registers and names with the same text are the same variable.
class Variables {
public:
    static constexpr uint32_t NONE = UINT32_MAX;

    Variables(const js::Lines& code, const CleanupFacts& facts) : facts_(facts) {
        size_ = static_cast<uint32_t>(facts.regNames.size());
        numbered_.resize(size_);
        for (uint32_t r = 0; r < size_; r++) {
            numbered_[r] = facts.regNames[r] == "r" + std::to_string(r);
            if (!numbered_[r]) others_.emplace_back(facts.regNames[r], r);
        }
        auto add = [&](const std::string& name) { if (named(name) == NONE) others_.emplace_back(name, size_++); };
        for (const auto& p : facts.paramNames) add(p);
        add("this");
        add("globalThis");
        if (!facts.isStrict)
            for (const auto& n : code) paramsAliased_ |= mentionsArguments(*n);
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

private:
    static bool mentionsArguments(const js::Node& n) {
        if (n.kind == js::Kind::Function) return false;
        if (n.kind == js::Kind::Name && n.text == "arguments") return true;
        for (const auto& k : n.kids)
            if (mentionsArguments(*k)) return true;
        return false;
    }

    const CleanupFacts& facts_;
    std::vector<bool> numbered_;                            // the registers written rN
    std::vector<std::pair<std::string, uint32_t>> others_;  // the other names: a few
    uint32_t size_ = 0;
    bool paramsAliased_ = false;
};

} // namespace hbc
