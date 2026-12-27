// Private header: the clean view, the names of the variables.
#pragma once

#include "decompiler/ast.h"
#include "decompiler/cleanup.h"
#include "decompiler/split.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hbc {

class Variables;

// A set of names, by hash: two that share one only make a name look taken.
class NameSet {
public:
    void add(std::string_view name);
    // The identifiers in some code, but for the ones after a dot.
    void addFrom(std::string_view code);
    // What `code` mentions, without the functions inside it and the registers of `facts`.
    void addFrom(const js::Lines& code, const CleanupFacts& facts);
    // What one node mentions, without its kids.
    void addFrom(const js::Node& node, const Variables& variables);
    void add(const NameSet& other);
    bool has(std::string_view name) const;  // after sort()
    void sort();

private:
    std::vector<size_t> hashes_;
    std::array<size_t, 64> recent_{};  // some of the last ones added: code repeats its names
};

// Writes the final names of the registers. One whose value says what it is takes the name
// from there: the property it was read from, or what was called or constructed. The
// others are r5 and then r5_2, r5_3... for the variables that come from r5. `taken`:
// names that can't be used, because the code around or inside gives them a meaning.
void nameRegisters(js::Lines& code, const CleanupFacts& facts, const SplitRegisters& registers, NameSet& taken);

} // namespace hbc
