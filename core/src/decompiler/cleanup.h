// Private header: the clean view, which moves values to where they are used.
#pragma once

#include "decompiler/ast.h"

#include <string>
#include <vector>

namespace hbc {

// What cleanUp() has to know about the function.
struct CleanupFacts {
    const std::vector<std::string>& regNames;    // see DecompileContext
    const std::vector<std::string>& paramNames;
    bool isStrict;            // else `arguments` follows assignments to the parameters, and back
    bool derivedConstructor;  // `this` can't be read before super()
    bool usesArguments = false;  // the code mentions `arguments`; filled by cleanUp()
};

// First makes a variable of each separate use of a register, see splitRegisters().
// Writes constants and copies of a register in place of the registers that hold them,
// where every way to that point gives the register the same one. Then removes the
// assignments that nothing in the function can read, keeping what their value does, and
// joins expressions and improves
// the shapes (see joinExpressions() and improveShapes()). Functions inside this one are left alone: their
// registers are other variables. The code must not be isUnstructured().
// Gives the registers that the code mentions, to declare: `r0, r1, r1_2`.
std::string cleanUp(js::Lines& code, const CleanupFacts& facts);

// `r0, r1, ...`: the registers that `code` mentions, without the functions inside it.
std::string registersIn(const js::Lines& code);

} // namespace hbc
