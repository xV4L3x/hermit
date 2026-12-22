// Private header: generators of v98+ (Static Hermes), turned back into the form
// v94-v96 have.
//
// Up to v96 the VM runs generators: StartGenerator, SaveGenerator, ResumeGenerator
// and CompleteGenerator suspend and resume a frame. Static Hermes compiles the
// body to a plain function step(action, value) instead
// (lib/Optimizer/Scalar/LowerGeneratorFunction.cpp in the Hermes source): what must
// survive a yield lives in an environment made next to the generator object, a
// switch on a hidden variable jumps to where the last yield left off, and all the
// `try` of the source become one, whose handler jumps to the right `catch` by a
// second hidden variable.
#pragma once

#include "hbc/hbc.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace hbc {

struct StepGenerator {
    CFGData                           cfg;       // with the four instructions of v94-v96, and YieldStar
    std::vector<Instruction>          instrs;    // the ones in `cfg`, in block order
    std::vector<ExceptionHandlerInfo> handlers;  // one target per `try`, inner first
};

// The environment that holds the state of a generator object, if `step` is the
// body of one and creating it only copies parameters there.
std::optional<EnvKey> stepGeneratorState(const HBCFile& self, uint32_t step);

// Undoes the lowering: follows the hidden variables, whose values are constants,
// and connects each yield to the code that runs after it. The variables kept
// across yields become registers. Blocks and new instructions get offsets past the
// end of the function; an instruction kept from the original keeps its own.
// nullopt if `step` is not such a function, or does anything not understood.
std::optional<StepGenerator> rebuildStepGenerator(const HBCFile& self, uint32_t step);

// The body of a v94-v96 generator with each `yield*`, a loop in the bytecode, as one
// instruction `YieldStar value, returning, source`; rebuildStepGenerator() does the
// same. nullopt if there is none, or one isn't in the form Hermes gives it.
std::optional<StepGenerator> foldYieldStars(const HBCFile& self, uint32_t function);

} // namespace hbc
