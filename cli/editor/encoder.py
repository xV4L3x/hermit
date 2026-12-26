"""Encoders shared by the interactive editors and the MCP server: strings,
same-size instruction edits, structural edits. No terminal UI import here."""

from __future__ import annotations

import _libhbc

_T = _libhbc.OperandType
_REG_TYPES = (_T.Reg8, _T.Reg32)


class _StrEditError(Exception):
    pass


def _encode_for_entry(value: str, entry, *, same_length: bool) -> bytes:
    """`value` encoded for `entry`: ASCII on an 8-bit entry, UTF-16LE (BMP
    only) on a UTF-16 one. With `same_length` the byte length must also match
    the entry's."""
    if value == "":
        raise _StrEditError(
            "empty value - the same-length edit does not delete the string "
            "(length change needs relocation)" if same_length
            else "empty value - the relocation path does not delete the string")

    if getattr(entry, "is_utf16", False):
        for ch in value:
            cp = ord(ch)
            if 0xD800 <= cp <= 0xDFFF:
                raise _StrEditError(
                    "isolated surrogate not allowed (BMP only on same-length edits)"
                    if same_length else "isolated surrogate not allowed (BMP only)")
            if cp > 0xFFFF:
                raise _StrEditError(
                    f"code point U+{cp:04X} outside the BMP (non-BMP / UTF-16 4B needs relocation)"
                    if same_length
                    else f"code point U+{cp:04X} outside the BMP (non-BMP not yet supported)")
        enc = value.encode("utf-16-le")
    else:
        try:
            enc = value.encode("ascii")
        except UnicodeEncodeError:
            raise _StrEditError(
                "non-ASCII character on an ASCII (8-bit) entry - the entry would have to "
                "become UTF-16 (not supported)")

    if same_length and len(enc) != entry.byte_length:
        raise _StrEditError(
            f"{len(enc)} bytes ≠ {entry.byte_length} original bytes "
            f"(length change needs relocation)")
    return enc


def encode_string_value(value: str, entry) -> bytes:
    """Same-length edit: `value` encoded for `entry` (`_libhbc.StringEntry`, or
    anything with `.is_utf16` / `.byte_length`), with the original byte length."""
    return _encode_for_entry(value, entry, same_length=True)


def encode_string_new_value(value: str, entry) -> bytes:
    """Relocation path: same encoding as `encode_string_value`, any length."""
    return _encode_for_entry(value, entry, same_length=False)


def encode_new_string(value: str) -> bytes:
    """Encoder for `add_string`: kind String, ASCII only, non-empty, any length."""
    if value == "":
        raise _StrEditError("empty string - nothing to add")
    try:
        return value.encode("ascii")
    except UnicodeEncodeError:
        raise _StrEditError(
            "non-ASCII character - new strings are ASCII only (UTF-16 encoding of new "
            "strings not supported)")


# Commit buffer -> bytes

def encode_committed_lines(state) -> dict:
    """Re-encodes the modified lines, keyed by ABSOLUTE file offset
    (`func.offset + line.offset`). Each result must have exactly the length of
    the original instruction.

    Raises `ValueError` for an unknown opcode, `SwitchImm` (its jump table
    isn't relocated), empty slots, or an encoded length different from the original."""
    if state.version is None:
        raise ValueError("HBC version unknown to the editor - cannot encode")

    base = state.func.offset
    out: dict = {}
    for i in state.nav_indices:
        ln = state.lines[i]
        if not ln.dirty:
            continue
        if not ln.complete:
            raise ValueError(
                f"line @{ln.offset:#06x} incomplete - fill it in or press R to restore it")

        desc = state.op_by_mn.get(ln.mnemonic)
        if desc is None:
            raise ValueError(f"line @{ln.offset:#06x}: unknown opcode {ln.mnemonic!r}")
        if desc.jump_kind == "Switch":
            raise ValueError(
                f"line @{ln.offset:#06x}: editing SwitchImm is not supported "
                f"(the attached jump table is not relocated)")

        orig_types = [t for (t, _v, _r) in ln.orig[2]]
        expected = 1 + sum(_libhbc.operand_size(t) for t in orig_types)

        enc = _libhbc.encode_instruction(
            state.version, ln.opcode, [s.value for s in ln.slots])

        if len(enc) != expected:
            raise ValueError(
                f"line @{ln.offset:#06x}: encoded {len(enc)} B ≠ expected {expected} B "
                f"- the edit is not same-size")

        out[base + ln.offset] = enc
    return out


# Structural commit -> Module (insert / delete)

def assemble_committed_function(state):
    """The buffer (inserts and deletes included) as the AsmInstr list for
    `Module.set_function_body`: `(func_idx, asm_instrs, frame_size, warnings, edit_all)`,
    where `warnings` are non-blocking.

    Raises `ValueError` for incomplete lines, unknown opcodes, SwitchImm, an
    inserted jump with no target, the target of a deleted jump, a deleted
    exception handler boundary, or a frameSize bump on a function with an
    exception handler."""
    if state.version is None:
        raise ValueError("HBC version unknown to the editor")

    nav = [state.lines[i] for i in state.nav_indices]
    warnings: list = []

    # ORIGINAL byte offset -> index in nav, to resolve existing jump targets.
    byte_to_idx = {ln.offset: k for k, ln in enumerate(nav) if ln.offset is not None}

    # A deleted instruction must not be an exception handler boundary.
    if state.func.hasExceptionHandler:
        surviving = set(byte_to_idx)
        deleted = {o for o in state._orig_offsets if o is not None} - surviving
        if deleted:
            eh_bounds: set = set()
            for e in state.func.exceptionHandlers:
                eh_bounds |= {e.start, e.end, e.target}
            bad = sorted(deleted & eh_bounds)
            if bad:
                raise ValueError(
                    "deleted an instruction that is an exception handler boundary "
                    f"(offset {[hex(b) for b in bad]}) - move the try/catch first")

    max_reg = -1
    asm = []
    for k, ln in enumerate(nav):
        if not ln.complete:
            raise ValueError(f"line {k}: incomplete instruction - fill it in or cancel")
        desc = state.op_by_mn.get(ln.mnemonic)
        if desc is None:
            raise ValueError(f"line {k}: unknown opcode {ln.mnemonic!r}")
        if desc.jump_kind == "Switch":
            raise ValueError(f"line {k}: SwitchImm not supported")

        operands = [float(s.value) for s in ln.slots]

        jt, ap = -1, -1
        if desc.jump_kind in ("Unconditional", "Conditional"):
            ap = 0
            if ln.inserted:
                if ln.jump_target is None:
                    raise ValueError(f"line {k}: inserted jump has no target (press Enter on the Addr operand)")
                jt = int(ln.jump_target)
            else:
                orig_addr = ln.orig[2][0][1]        # original displacement
                tgt_byte = ln.offset + int(orig_addr)
                if tgt_byte not in byte_to_idx:
                    raise ValueError(
                        f"line {k}: the jump target ({tgt_byte:#x}) was "
                        f"deleted or is no longer aligned to an instruction")
                jt = byte_to_idx[tgt_byte]

        for s in ln.slots:
            if s.type in _REG_TYPES and s.value is not None:
                max_reg = max(max_reg, int(s.value))

        asm.append((ln.opcode, operands, jt, ap,
                    -1 if ln.offset is None else int(ln.offset)))

    frame_size = max(state.func.frameSize, max_reg + 1)
    if frame_size > 127 and not getattr(state.func, "overflowed", False):
        raise ValueError(f"frameSize {frame_size} > 127 (7-bit field) - "
                         f"the function would need to become overflowed (not supported)")
    if frame_size > state.func.frameSize and state.func.hasExceptionHandler:
        raise ValueError(
            "the inserted instruction would use a new register, but the function has "
            "an exception handler - use only registers < {} (frameSize bump is not "
            "safe with EH)".format(state.func.frameSize))

    # soft warning: the last instruction is not a terminator
    if nav:
        last = state.op_by_mn.get(nav[-1].mnemonic)
        if last is not None and last.jump_kind not in ("Return", "Throw"):
            warnings.append(
                f"the last instruction ({nav[-1].mnemonic}) is not Ret/Throw - "
                f"the function might execute past the end of the bytecode")

    return state.func.index, asm, frame_size, warnings, bool(getattr(state, "edit_all", False))


__all__ = [
    "_StrEditError", "encode_string_value", "encode_string_new_value",
    "encode_new_string", "encode_committed_lines", "assemble_committed_function",
]
