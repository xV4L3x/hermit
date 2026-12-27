// Private header: the clean view, one variable for each use that Hermes makes of a register.
#pragma once

#include "decompiler/ast.h"
#include "decompiler/cleanup.h"

#include <cstdint>
#include <string>
#include <vector>

namespace hbc {

// The registers of a function once they are split: `names[i]` is how number i is written
// while the code is cleaned up, `from[i]` the register that it comes from.
struct SplitRegisters {
    std::vector<std::string> names;
    std::vector<uint32_t>    from;
};

// Gives a number of its own to each group of assignments of a register that no read has
// in common with the others. A parameter keeps its name only for what the caller passed.
SplitRegisters splitRegisters(js::Lines& code, const CleanupFacts& facts);

// Writes the final names, r5 and then r5_2, r5_3... for the variables that come from r5, in
// the order they appear in. Gives the list of the ones to declare.
std::string nameRegisters(js::Lines& code, const CleanupFacts& facts, const SplitRegisters& registers);

} // namespace hbc
