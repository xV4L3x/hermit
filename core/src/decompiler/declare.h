// Private header: the clean view, where each variable is declared.
#pragma once

#include "decompiler/ast.h"
#include "decompiler/cleanup.h"

namespace hbc {

// Declares the registers, each in the smallest block that has all of its uses: with
// `const` or `let` where it gets its first value, if that is a statement of that block, else
// with a `let` before. A variable that keeps its value from one turn of a loop to
// the next is declared outside of the loop.
void declareRegisters(js::Lines& code, const CleanupFacts& facts);

} // namespace hbc
