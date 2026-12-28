"""MCP editing tools for instructions, strings and literals.

Registered only when the server is started with ``--allow-edits``.
``HermitProject`` applies edits in memory and validates the result. Only
``write_hbc`` writes a file. No postponed annotations here, as in ``tools_read``.
"""

from typing import Any, Optional

import _libhbc
from cli.editor.encoder import encode_new_string, encode_string_new_value
from cli.literals import (
    SLPTag, encode_slp_sequence, encode_slp_value, reencode_value_bytes, rebuild_site_bytes,
    slp_type_name, tag6_is_undefined,
)
from cli.project import IDENTIFIER_OPCODES
from hermit_mcp import serde
from hermit_mcp._sdk import annotations
from hermit_mcp.session import get_session
from hermit_mcp.tools_read import (
    _as_index, _guard, _strip_prefix, check_size, resolve_array, resolve_func, resolve_string,
)

# IR operands use u32; these operand types need signed conversion.
_SIGNED_OPERANDS = ("Imm32", "Addr8", "Addr32")

# HBC 98+: object literals whose keys the core does not list, and stores to a
# fixed slot of an object literal.
_UNTRACKED_KEYS = ("NewObjectWithBufferAndParent", "NewTypedObjectWithBuffer")
_SLOT_STORES = ("PutOwnBySlotIdx", "PutOwnBySlotIdxLong")

_TAG_BY_NAME = {slp_type_name(t).lower(): t for t in SLPTag}
_TAG_BY_NAME.update({t.name.lower(): t for t in SLPTag})


def _resolve_tag(tag: Any, hbc) -> SLPTag:
    """Accept an SLP tag as an int or a name ("Integer", "short_string", ...).
    Undefined and ByteString share a wire value: each file has only one of them."""
    out = _parse_tag(tag)
    if out == (SLPTag.BYTE_STRING if tag6_is_undefined(hbc) else SLPTag.UNDEFINED):
        raise ValueError(f"HBC {hbc.version()} literals have no {slp_type_name(out)}")
    return out


def _parse_tag(tag: Any) -> SLPTag:
    if isinstance(tag, bool):
        raise ValueError(f"invalid SLP tag: {tag!r}")
    if isinstance(tag, int):
        try:
            return SLPTag(tag)
        except ValueError:
            raise ValueError(f"unknown SLP tag number: {tag}")
    key = str(tag).strip().lower().replace("_", "").replace(" ", "")
    for name, value in _TAG_BY_NAME.items():
        if name.replace("_", "") == key:
            return value
    raise ValueError(f"unknown SLP tag name: {tag!r} "
                     f"(expected one of: {[slp_type_name(t) for t in SLPTag]})")


def _resolve_identifier(project, spec: Any) -> int:
    """``identifier`` argument -> string index of an Identifier. A name that is
    also the value of a plain string designates the Identifier."""
    name = _strip_prefix(str(spec), "string:")
    idx = _find_identifier(project, name) if _as_index(name) is None else None
    if idx is None:
        idx = resolve_string(project, spec)
    if project.hbc.string_kinds()[idx] != _libhbc.StringKind.Identifier:
        raise ValueError(f"string:{idx} is not an Identifier - use set_string_value")
    return idx


def _find_identifier(project, name: str) -> Optional[int]:
    return next((i for i, (s, k) in enumerate(zip(project.hbc.strings(),
                                                  project.hbc.string_kinds()))
                 if k == _libhbc.StringKind.Identifier and s == name), None)


def _editable_site(project, spec: Any) -> tuple:
    """``site`` argument -> ``(index, LiteralSite)``. Refuses an instruction cut by
    the end of its function: the patcher would write past the function body."""
    index = resolve_array(project, spec)
    site = project.hbc.literal_sites()[index]
    version = project.hbc.version()
    desc = next(d for d in _libhbc.opcode_table(version) if d.mnemonic == site.mnemonic)
    size = len(_libhbc.encode_instruction(version, desc.opcode, [0.0] * len(desc.operands)))
    func = project.hbc.functions()[site.function_index]
    if site.instruction_offset + size > func.bytecodeSizeInBytes:
        raise ValueError(f"array:{index} is a truncated instruction - it cannot be edited")
    return index, site


def _uses_any(project, func_index: int, mnemonics: tuple) -> bool:
    return any(i.mnemonic in mnemonics for i in project.hbc.disasm(func_index))


def _site_result(project, site_idx: int) -> dict:
    """The edited site; without its elements if it is too long for a response."""
    site = project.hbc.literal_sites()[site_idx]
    literals = serde.LiteralDecoder(project.hbc)
    out = {"site": serde.literal_site_to_dict(site, literals), "is_patched": project.is_patched}
    try:
        check_size(out)
    except ValueError:  # the edit is applied: not an error
        out["site"] = serde.literal_site_to_dict(site, literals, decode=False)
    return out


def _encoded_items(elements) -> list:
    return [(e.tag, reencode_value_bytes(e.tag, e.value)) for e in elements]


def register(server) -> None:
    """Declare the editing tools on ``server``."""
    session = get_session()

    def tool(fn=None, *, read_only=False, destructive=False):
        if fn is None:
            return lambda f: tool(f, read_only=read_only, destructive=destructive)
        hints = annotations(read_only=read_only, destructive=destructive)
        # No size check: the edit is already applied when the result is built.
        return server.tool(description=fn.__doc__, annotations=hints)(_guard(fn, check=False))

    # instructions

    @tool
    def patch_instruction(func: Any, offset: int, opcode: Any,
                          operands: Optional[list] = None,
                          hbc_id: Optional[str] = None,
                          edit_all: bool = False) -> dict[str, Any]:
        """Same-size, in-place re-encoding of one instruction.

        ``offset`` is the instruction's byte offset within the function (as
        reported by disassemble), ``opcode`` an opcode number or mnemonic, and
        ``operands`` the numeric operand values (jump displacements included).
        The encoded instruction must have exactly the original length - use
        assemble_function for edits that change sizes. For a function with shared
        bytecode, pass ``edit_all=true``: the patch applies to the whole group."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        if f.shared and not edit_all:
            raise ValueError(
                f"func[{f.index}] has shared bytecode (×{f.shareCount}): the patch would "
                f"change every function of the group - pass edit_all=true to accept it")
        version = project.hbc.version()

        instrs = project.hbc.disasm(f.index)
        pos = next((i for i, x in enumerate(instrs) if x.offset == offset), None)
        if pos is None:
            raise ValueError(
                f"no instruction at offset {offset:#x} in func[{f.index}] {f.name} "
                f"(valid offsets: {[hex(x.offset) for x in instrs[:20]]}"
                f"{'...' if len(instrs) > 20 else ''})")
        orig = instrs[pos]
        next_off = instrs[pos + 1].offset if pos + 1 < len(instrs) else f.bytecodeSizeInBytes
        orig_len = next_off - orig.offset

        if isinstance(opcode, str):
            table = _libhbc.opcode_table(version)
            match = next((d for d in table if d.mnemonic == opcode), None)
            if match is None:
                raise ValueError(f"unknown opcode mnemonic {opcode!r}")
            opcode_num = match.opcode
        else:
            opcode_num = int(opcode)

        enc = _libhbc.encode_instruction(version, opcode_num, [float(x) for x in (operands or [])])
        if len(enc) != orig_len:
            raise ValueError(
                f"encoded {len(enc)} B ≠ {orig_len} B original at {offset:#x} - "
                f"this is not a same-size edit (use assemble_function)")

        abs_off = f.offset + orig.offset
        project.apply_patch(f.index, {abs_off: enc})

        new_ins = project.hbc.disasm(f.index)[pos]
        return {
            "function_index": f.index,
            "offset": orig.offset,
            "old_mnemonic": orig.mnemonic,
            "mnemonic": new_ins.mnemonic,
            "opcode": new_ins.opcode,
            "bytes": enc.hex(),
            "instruction": serde.instruction_to_dict(new_ins),
            "is_patched": project.is_patched,
        }

    # strings

    @tool
    def set_string_value(string: Any, value: str, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Change a string's value (any length). The new bytes are appended to
        the string storage and the entry is re-pointed, which detaches strings
        that share storage. Identifiers are refused: use rename_identifier.
        ``string`` is an index or the exact current value."""
        project = session.get(hbc_id)
        idx = resolve_string(project, string)
        entries = project.hbc.string_entries()
        kinds = project.hbc.string_kinds()
        if kinds[idx] == _libhbc.StringKind.Identifier:
            raise ValueError("Identifier string: it names a property or a global - "
                             "use rename_identifier")

        old_value = project.hbc.strings()[idx]
        enc = encode_string_new_value(value, entries[idx])
        project.apply_string_relocation(idx, enc, value)
        return {
            "index": idx,
            "old_value": old_value,
            "new_value": value,
            "byte_length": len(enc),
            "is_patched": project.is_patched,
        }

    @tool
    def add_string(value: str, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Append a new string (kind String, ASCII only) to the string table.
        Returns its index; reference it later from a LoadConstString."""
        project = session.get(hbc_id)
        encode_new_string(value)  # validate ASCII/non-empty before touching the image
        idx = project.apply_add_string(value)
        return {"index": idx, "value": value, "is_patched": project.is_patched}

    # identifiers

    @tool
    def add_identifier(value: str, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Append a new Identifier (ASCII only), a property or global name that
        GetById/PutById/... can reference or that can key an object literal.
        Refused if it already exists. Returns its index."""
        project = session.get(hbc_id)
        idx = project.apply_add_identifier(value)
        return {"index": idx, "value": value, "is_patched": project.is_patched}

    @tool
    def rename_identifier(identifier: Any, value: str, func: Any = None,
                          offset: Optional[int] = None,
                          hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Rename an Identifier (index or exact name) at every site that uses it,
        or, with ``func`` and ``offset``, at that single instruction only (the new
        name is added, or reused if it exists). get_string_xrefs lists the sites.
        ``warnings`` reports side effects of a global rename."""
        project = session.get(hbc_id)
        idx = _resolve_identifier(project, identifier)
        old = project.hbc.strings()[idx]
        xref = project.hbc.string_xrefs(string_index=idx)
        sites = xref.sites if xref is not None else []
        if (func is None) != (offset is None):
            raise ValueError("func and offset go together: both for one site, none for all")

        if func is not None:
            f = resolve_func(project, func)
            if not any(s.kind == _libhbc.XRefKind.Operand and s.function_index == f.index
                       and s.instruction_offset == offset and s.mnemonic in IDENTIFIER_OPCODES
                       for s in sites):
                raise ValueError(f"no instruction names {old!r} at {offset:#x} in func[{f.index}]")
            if f.shared:  # checked before adding the name: a refusal changes nothing
                raise ValueError(f"func[{f.index}] has shared bytecode (×{f.shareCount}): "
                                 "renaming one site is not supported")
            new_idx = _find_identifier(project, value)
            if new_idx is None:
                new_idx = project.apply_add_identifier(value)
            mnemonic = project.apply_rename_site(f.index, offset, new_idx)
            return {"index": new_idx, "old_value": old, "new_value": value,
                    "function_index": f.index, "offset": offset, "mnemonic": mnemonic,
                    "is_patched": project.is_patched}

        warnings = []
        same_name = _find_identifier(project, value)
        if same_name not in (None, idx):
            # The core does not see the keys of these objects (HBC 98+), so it
            # cannot refuse a rename that gives one of them the same key twice.
            if project.hbc.version() >= 98 and any(
                    _uses_any(project, i, _UNTRACKED_KEYS)
                    for i in range(len(project.hbc.functions()))):
                raise ValueError(
                    f"{value!r} already exists and this file has object literals whose keys "
                    "are not tracked ({__proto__: ...}): the rename could drop a property")
            warnings.append(f"string:{same_name} already names {value!r}: both are now "
                            "the same property")
        as_value = sum(s.kind in (_libhbc.XRefKind.ArrayElement, _libhbc.XRefKind.ObjectValue)
                       or (s.kind == _libhbc.XRefKind.Operand
                           and s.mnemonic not in IDENTIFIER_OPCODES) for s in sites)
        if as_value:
            warnings.append(f"{as_value} site(s) use {old!r} as a string value, which changes too")
        enc = encode_string_new_value(value, project.hbc.string_entries()[idx])
        project.apply_string_relocation(idx, enc, value)
        return {"index": idx, "old_value": old, "new_value": value,
                "site_count": len(sites), "warnings": warnings,
                "is_patched": project.is_patched}

    # literals

    @tool
    def set_literal_element(site: Any, index: int, tag: Any, value: str,
                            hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Change one element of an array/object literal site. ``tag`` is an SLP
        type (name or number: Null, True, False, Number, LongString,
        ShortString, Integer, ByteString up to HBC 96, Undefined from HBC 98); ``value`` is the text form (ignored
        for Null/True/False/Undefined). For a string tag, ``value`` is the string index.
        Type changes and shared buffers are handled by relocation."""
        project = session.get(hbc_id)
        site_idx, s = _editable_site(project, site)
        if not (0 <= index < s.count):
            raise ValueError(f"element index {index} out of range (0-{s.count - 1})")

        literals = serde.LiteralDecoder(project.hbc)
        elements = literals.values(s)
        tag_enum = _resolve_tag(tag, project.hbc)
        new_value_bytes = encode_slp_value(
            tag_enum, value, string_count=len(project.hbc.strings()))
        payload = rebuild_site_bytes(elements, index, tag_enum, new_value_bytes)

        project.apply_array_relocation(
            func_idx=s.function_index, instr_offset=s.instruction_offset,
            is_object=s.is_object, new_buffer_bytes=payload, site_idx=site_idx,
            changed_indices={index})

        return _site_result(project, site_idx)

    @tool
    def add_literal_element(site: Any, tag: Any = "Integer", value: str = "0",
                            key_index: int = 0, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Append one element to a literal site (object key-value pair for
        objects). ``tag``/``value`` describe the new value; for objects
        ``key_index`` is the string-table index of the new key, an Identifier that
        is not already a key of the object (add_identifier creates one)."""
        project = session.get(hbc_id)
        site_idx, s = _editable_site(project, site)

        literals = serde.LiteralDecoder(project.hbc)
        elements = literals.values(s)
        tag_enum = _resolve_tag(tag, project.hbc)
        new_bytes = encode_slp_value(tag_enum, value,
                                     string_count=len(project.hbc.strings()))
        payload = encode_slp_sequence(_encoded_items(elements) + [(tag_enum, new_bytes)])

        key_payload = b""
        if s.is_object:
            old_keys = literals.keys(s)
            key_payload = encode_slp_sequence(
                _encoded_items(old_keys) +
                [(SLPTag.SHORT_STRING if 0 <= key_index <= 0xFFFF else SLPTag.LONG_STRING,
                  encode_slp_value(
                      SLPTag.SHORT_STRING if 0 <= key_index <= 0xFFFF else SLPTag.LONG_STRING,
                      str(key_index), string_count=len(project.hbc.strings())))])

        project.apply_array_resize(
            func_idx=s.function_index, instr_offset=s.instruction_offset,
            is_object=s.is_object, is_add=True, new_buffer_bytes=payload,
            new_key_buffer_bytes=key_payload, site_idx=site_idx)

        return _site_result(project, site_idx)

    @tool
    def remove_literal_element(site: Any, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Remove the LAST element of a literal site (last key-value pair for
        objects). Refused on HBC 98+ for an object in a function that also
        fills object slots with computed values."""
        project = session.get(hbc_id)
        site_idx, s = _editable_site(project, site)
        if s.count == 0:
            raise ValueError(f"literal site {site_idx} has no elements to remove")
        if s.is_object and _uses_any(project, s.function_index, _SLOT_STORES):
            raise ValueError(
                f"func[{s.function_index}] stores computed values by slot number: removing "
                "a pair would make them write outside the object")

        literals = serde.LiteralDecoder(project.hbc)
        elements = literals.values(s)
        payload = encode_slp_sequence(_encoded_items(elements[:-1]))

        key_payload = b""
        if s.is_object:
            keys = literals.keys(s)
            key_payload = encode_slp_sequence(_encoded_items(keys[:-1]))

        project.apply_array_resize(
            func_idx=s.function_index, instr_offset=s.instruction_offset,
            is_object=s.is_object, is_add=False, new_buffer_bytes=payload,
            new_key_buffer_bytes=key_payload, site_idx=site_idx)

        return _site_result(project, site_idx)

    # function structure

    @tool
    def assemble_function(func: Any, ir: list, frame_size: int = 0,
                          edit_all: bool = False, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Replace a function's body with a new instruction list (insert/delete,
        jump relocation, branch relaxation, exception-handler relocation).

        ``ir`` is a list of entries, each either the object produced by
        function_ir or the tuple ``[opcode, operand_values, jump_target,
        addr_operand_pos, orig_offset]``. ``jump_target`` is the index (in this
        list) of the target instruction, or null/-1 for a non-branch. For a
        function with shared bytecode, pass ``edit_all=true`` to apply to the
        whole group (editing only one is not supported)."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        asm = _to_asm(ir, project.hbc.version())
        size = frame_size or f.frameSize
        warnings = project.apply_insertion(f.index, asm, size, edit_all)
        return {
            "function_index": f.index,
            "name": f.name,
            "instruction_count": len(asm),
            "frame_size": project.hbc.functions()[f.index].frameSize,
            "warnings": warnings,
            "is_patched": project.is_patched,
        }

    @tool
    def add_function(ir: list, frame_size: int = 1,
                     hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Add a NEW function at the end of the function table. ``ir`` has the
        shape accepted by assemble_function. Fixed metadata: one parameter
        (``this``), strict mode, no name, no exception handler or debug info."""
        project = session.get(hbc_id)
        asm = _to_asm(ir, project.hbc.version())
        idx = project.apply_add_function(asm, frame_size)
        return {"function_index": idx, "is_patched": project.is_patched}

    # image lifecycle

    @tool(read_only=True)
    def diff_image(hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Compare the in-memory image with the file on disk: whether there are
        unsaved edits, and by how much they differ."""
        import hashlib

        project = session.get(hbc_id)
        image = project.image_bytes
        with open(project.hbc_path, "rb") as fh:
            disk = fh.read()
        changed = sum(1 for a, b in zip(image, disk) if a != b) + abs(len(image) - len(disk))
        return {
            "hbc_id": session.id_of(hbc_id),
            "path": project.hbc_path,
            "is_patched": project.is_patched,
            "byte_identical": image == disk,
            "image_size": len(image),
            "disk_size": len(disk),
            "changed_bytes": changed,
            "image_sha1": hashlib.sha1(image).hexdigest(),
            "disk_sha1": hashlib.sha1(disk).hexdigest(),
        }

    @tool
    def write_hbc(out_path: str, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Write the current in-memory image to ``out_path`` (a faithful copy if
        there are no edits). An existing file is never overwritten: choose a new
        name. The output must fall inside the write root the server was started with."""
        project = session.get(hbc_id)
        data = project.image_bytes
        out = session.permissions.write_new(out_path, data)
        return {"written": len(data), "path": str(out), "is_patched": project.is_patched}

    @tool(destructive=True)
    def discard_edits(hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Drop every in-memory edit and reload the file from disk."""
        hbc_id_out = session.discard(hbc_id)
        project = session.get(hbc_id_out)
        return {"hbc_id": hbc_id_out, "is_patched": project.is_patched, "discarded": True}


def _to_asm(ir: list, version: int) -> list:
    """function_ir entries or plain tuples -> AsmInstr tuples:
    ``(opcode, operands, jump_target_idx, addr_operand_pos, orig_byte_offset)``.

    The opcode table of ``version`` tells which operands are signed: function_ir
    reports raw ``u32`` values, so an ``Imm32`` of ``-5`` comes back as
    ``4294967291`` and is converted before encoding."""
    if not ir:
        raise ValueError("ir is empty")
    table = {d.opcode: d for d in _libhbc.opcode_table(version)}
    asm = []
    for k, entry in enumerate(ir):
        if isinstance(entry, dict):
            opcode = entry["opcode"]
            operands = [float(v) for v in entry.get("operand_values", [])]
            jt = entry.get("jump_target")
            ap = entry.get("addr_operand_pos", -1)
            orig = entry.get("orig_offset", -1)
        else:
            seq = list(entry)
            if len(seq) < 4:
                raise ValueError(f"ir[{k}] must have at least 4 fields, got {len(seq)}")
            opcode = seq[0]
            operands = [float(v) for v in (seq[1] or [])]
            jt = seq[2]
            ap = seq[3]
            orig = seq[4] if len(seq) > 4 else -1
        opcode = int(opcode)

        desc = table.get(opcode)
        if desc is not None:
            for pos, otype in enumerate(desc.operands):
                if pos >= len(operands):
                    break
                if getattr(otype, "name", str(otype)) in _SIGNED_OPERANDS:
                    iv = int(operands[pos])
                    if iv >= 2**31:            # u32 two's complement -> signed
                        iv -= 2**32
                    operands[pos] = float(iv)

        asm.append((opcode, operands, -1 if jt is None else int(jt),
                    int(ap), int(orig)))
    return asm
