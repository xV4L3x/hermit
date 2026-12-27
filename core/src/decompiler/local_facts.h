// Private header: facts the decompiler reads off the instructions around a call
// or an object literal, stored as InstrAnnot entries.
#pragma once

#include "decompiler/decompiler.h"
#include "hbc/hbc.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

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
                   const std::vector<ExceptionHandlerInfo>& handlers,
                   std::unordered_map<uint32_t, InstrAnnot>& annots);

// What ThrowIfEmpty and ThrowIfThisInitialized are going to find, when it is known.
void annotateUninitialized(const CFGData& cfg, std::unordered_map<uint32_t, InstrAnnot>& annots);

// Resolves object literals described by a shape table (v98+) and the property
// name behind each PutOwnBySlotIdx on them.
void annotateObjectLiterals(const HBCFile& self, const CFGData& cfg,
                            std::unordered_map<uint32_t, InstrAnnot>& annots);

// Defines an accessor: object, key, getter or undefined, setter or undefined,
// enumerable flag.
bool isAccessorDefinition(std::string_view mnemonic);

// HermesBuiltin.copyRestArgs(from): an array of the caller's arguments starting
// at the 0-based index `from`, `this` excluded.
bool isRestArgsCopy(const Instruction& instr, const FormatVersion* format);

// Name of the builtin a CallBuiltin* calls, "" for any other instruction.
std::string calledBuiltin(const Instruction& instr, const FormatVersion* format);

// Marks what is left without a use in a class constructor written with `this` and
// `super(...)`: these take new.target and the parent class by themselves.
void annotateConstructor(const CFGData& cfg, int64_t thisReg, const FormatVersion* format,
                         std::unordered_map<uint32_t, InstrAnnot>& annots);

// Marks which accessors a definition sets, and the own property stores that can
// hit an accessor of the same object, or an inherited one (`__proto__`
// included): a plain assignment would call the setter instead of defining the
// property. `definesFields`: any object not made here can have one. Needs the property names found by annotateObjectLiterals(), and
// annotateBuiltinArgs().
void annotateAccessors(const CFGData& cfg, const std::vector<InstrValues>& values,
                       const std::vector<std::string>& strings, int64_t thisReg,
                       const FormatVersion* format, bool definesFields,
                       std::unordered_map<uint32_t, InstrAnnot>& annots);

// Finds the spreads that can be written as such: `[x, ...a]`, `f(x, ...a)`,
// `o.m(...a)`, `new C(...a)`, `{x: 1, ...o}`. Only when the array or object is
// built in one basic block and nothing else can tell the difference; the others
// are spelled out by the emitter. Needs annotateBuiltinArgs().
void annotateSpreads(const HBCFile& self, const CFGData& cfg, int64_t thisReg,
                     const std::vector<ExceptionHandlerInfo>& handlers,
                     std::unordered_map<uint32_t, InstrAnnot>& annots);

// Finds the raw strings behind each HermesBuiltin.getTemplateObject.
void annotateTemplates(const CFGData& cfg, int64_t thisReg, const FormatVersion* format,
                       std::unordered_map<uint32_t, InstrAnnot>& annots);

// Sets InstrAnnot::lastArg and its variants on the builtin calls, own property
// stores and additions of constants. `thisReg` is the register of the outgoing `this`.
void annotateBuiltinArgs(const CFGData& cfg, int64_t thisReg, const FormatVersion* format,
                         std::unordered_map<uint32_t, InstrAnnot>& annots);

// The 0-based index of the rest parameter, if the function has one that can be
// written as `...param`: a single copyRestArgs, run at most once, after all the
// parameters that are read. `headerParams` is the count in the function header,
// without `this`.
std::optional<uint32_t> restParameter(const CFGData& cfg, uint32_t headerParams,
                                      const FormatVersion* format,
                                      std::unordered_map<uint32_t, InstrAnnot>& annots);

// True if `block` can run again after it has run.
bool canRepeat(const CFGData& cfg, uint32_t block);

// The parameter index an instruction loads (0 is `this`), if it loads one.
std::optional<uint32_t> loadedParam(const Instruction& instr);

} // namespace hbc
