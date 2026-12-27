// Private header: the clean view, `[a, b] = o` from the calls of its iterator.
#pragma once

#include "decompiler/ast.h"
#include "decompiler/variables.h"

#include <cstddef>
#include <functional>

namespace hbc {

// If the statements up to `lines[last]` take the first items of an iterable and close
// its iterator, replaces them with `[a, b] = o` and gives the number of the line after it.
// Else gives 0, and changes nothing. `isLive`: whether the value that a variable has
// after `lines[last]` can be read, `inCatch`: whether a `catch` around can read it.
size_t rebuildDestructuring(js::Lines& lines, size_t last, const Variables& variables,
                            const std::function<bool(uint32_t)>& isLive, const std::function<bool(uint32_t)>& inCatch);

} // namespace hbc
