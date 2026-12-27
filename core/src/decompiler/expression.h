// Private header: one instruction as JavaScript, and the helpers for names and
// literals that the rest of the decompiler uses.
#pragma once

#include "decompiler/ast.h"
#include "decompiler/decompiler.h"

#include <cstdint>
#include <string>
#include <vector>

namespace hbc {

// Stands for a line break inside a template literal, where indenting the next
// line would change the text. HBCFile::decompile puts the line breaks back.
inline constexpr char KEPT_NEWLINE = '\x01';

// What one instruction does, all on one line.
struct Statements {
    std::vector<js::NodePtr> nodes;
    std::string              comment;  // at the end of the line, with its `//`
};

// A leaf (non control-flow) instruction; also Ret and Throw. Jumps are consumed by
// structureCFG. No nodes for VM bookkeeping with no JS equivalent (CreateEnvironment,
// ProfilePoint, ...).
Statements emitInstruction(const Instruction& instr, const DecompileContext& ctx);
std::string print(const Statements& statements);

// The test of a conditional jump. True exactly when the CondTaken edge is followed, so
// callers can always write `if (cond) { <CondTaken> } else { <CondFallThru> }`
// whatever the jump mnemonic.
js::NodePtr condition(const Instruction& instr, const DecompileContext& ctx);

// Not std::isalpha: it follows the locale, which Python sets (on macOS it accepts
// bytes of a UTF-8 sequence).
inline bool isAsciiLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
inline bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }

// Each is described at its definition.
std::string regName(const DecompileContext& ctx, uint32_t idx);
bool isIdentifierName(const std::string& s);
bool isValidIdentifier(const std::string& s);
bool isAnonymous(const FunctionInfo& fi);
std::string functionRefName(const std::vector<FunctionInfo>& functions, uint32_t idx);
std::string commentText(std::string s);
std::string jsStringLiteral(const std::string& s);
std::string builtinRef(const DecompileContext& ctx, uint32_t id);
std::string propAccess(const std::string& objExpr, const std::string& propName);
extern const char* const DELEGATE_WITH_FLAG;

} // namespace hbc
