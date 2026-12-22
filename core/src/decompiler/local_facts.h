// Private header: facts the decompiler reads off the instructions around a call
// or an object literal, stored as InstrAnnot entries.
#pragma once

#include "decompiler/decompiler.h"
#include "hbc/hbc.h"

#include <cstdint>
#include <unordered_map>

namespace hbc {

// Outgoing arguments of a call that reads them from the top of the frame
// (Call, Construct, CallDirect, CallBuiltin, ...): `count` includes `this`.
struct FrameArgs {
    bool     used    = false;
    uint32_t count   = 0;
    bool     hasThis = true;  // false: the callee ignores `this`, its register is not set
};
FrameArgs frameArgs(const Instruction& instr);

// Marks, per call, how `this` is passed (undefined, the object the method was
// read from, or anything else), and folds CreateThis + Construct + SelectObject
// into a plain `new`. `thisReg` is the register of the outgoing `this`.
void annotateCalls(const CFGData& cfg, int64_t thisReg,
                   std::unordered_map<uint32_t, InstrAnnot>& annots);

// Resolves object literals described by a shape table (v98+) and the property
// name behind each PutOwnBySlotIdx on them.
void annotateObjectLiterals(const HBCFile& self, const CFGData& cfg,
                            std::unordered_map<uint32_t, InstrAnnot>& annots);

} // namespace hbc
