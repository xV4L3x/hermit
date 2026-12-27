// Private header: the clean view, expressions written inside the statement that uses them.
#pragma once

#include "decompiler/ast.h"
#include "decompiler/variables.h"

namespace hbc {

// `r1 = f(); r2 = r1.x;` becomes `r2 = f().x;`, for a register that is read only there.
// What the code does stays in the same order: getters, calls, exceptions, reads of
// variables that others can change. Needs the marks of js::Node.
void joinExpressions(js::Lines& code, const Variables& variables);

} // namespace hbc
