// Private header: the clean view, statements in the form that a person would give them.
#pragma once

#include "decompiler/ast.h"

namespace hbc {

// `else if`, `switch`, tests without needless negations, literals on more lines. The last step of the clean view: an
// If can then have another one as its `else`, instead of a Block.
void improveShapes(js::Lines& code);

} // namespace hbc
