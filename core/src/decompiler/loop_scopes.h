// Private header: the captured variables that are new at each turn of a loop.
#pragma once

#include "decompiler/ast.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace hbc {

struct LoopVariable {
    uint32_t    id = 0;    // `number` of its Kind::Captured nodes
    std::string name;
    std::string property;  // its name as a property of the object below
};

// Writes the variables of an environment that is new at each turn of a loop: a
// `let` in the block that is left before the loop creates the next one. The
// environment is made where `code` has Kind::NewScope with the number `scope`; those
// nodes are removed in any case. If the function goes on using the variables after
// the loop, they become properties of an object called `object`, which has a second
// name outside. Returns what is to be declared for the whole function ("" if nothing),
// or nullopt if it can't be done: the variables are then left as they are.
std::optional<std::string> declareInLoop(js::Lines& code, uint32_t scope, const std::vector<LoopVariable>& variables,
                                         const std::string& object);

} // namespace hbc
