"""Fixtures shared by the MCP tests.

``hello.hbc`` has no literal buffers: ``literal_hbc`` is built from it by inserting
array/object buffers (offsets and SHA-1 footer updated), then adding literal
sites through ``HermitProject``.
"""

from __future__ import annotations

import hashlib
import struct
from pathlib import Path

import pytest

import _libhbc
from cli.literals import SLPTag, encode_slp_sequence, encode_slp_value
from cli.project import HermitProject

import hermit_mcp.session as session_mod
from hermit_mcp._sdk import ToolError
from hermit_mcp.server import build_server

REPO_ROOT = Path(__file__).resolve().parents[3]
HELLO = REPO_ROOT / "tests" / "fixtures" / "hello.hbc"

# Fixed file-header field offsets (see doc/hbc-format/v96-format.md).
_OFF_FILE_LENGTH = 0x20
_OFF_FUNC_COUNT = 0x28
_OFF_ARRAY_BUF = 0x50
_OFF_OBJ_KEY_BUF = 0x54
_OFF_OBJ_VAL_BUF = 0x58
_OFF_DEBUG_OFFSET = 0x68
_FUNC_TABLE = 128
_SMALL_FUNC_HEADER = 16
_OFF_MASK = 0x1FFFFFF          # 25-bit offset / infoOffset fields
_FOOTER = 20

# Empty sections are omitted by section_map(), so reserve valid SLP buffers.
_ARRAY_BUF = b"\x70\x00\x00\x00\x00\x00\x00\x00"
_OBJ_KEY_BUF = b"\x40\x00\x00\x00"
_OBJ_VAL_BUF = b"\x70\x00\x00\x00\x00\x00\x00\x00"


def _u32(buf: bytearray, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def _set_u32(buf: bytearray, off: int, value: int) -> None:
    struct.pack_into("<I", buf, off, value)


def _insert_literal_buffers(raw: bytes) -> bytes:
    """Insert the three buffer sections into ``raw`` (an unmodified hello.hbc).

    The buffers go right after the string storage, i.e. at the start of what
    was the bytecode section (hello has no mid-section before it). Every
    absolute offset at or after that point is shifted by the inserted size.
    """
    file = _libhbc.HBCFile.from_bytes(bytes(raw))
    storage = next(s for s in file.section_map() if s.name == "string storage")
    insert_at = storage.offset + storage.size
    blob = _ARRAY_BUF + _OBJ_KEY_BUF + _OBJ_VAL_BUF
    shift = len(blob)

    out = bytearray(raw[:insert_at] + blob + raw[insert_at:])
    _set_u32(out, _OFF_FILE_LENGTH, _u32(raw, _OFF_FILE_LENGTH) + shift)
    _set_u32(out, _OFF_ARRAY_BUF, len(_ARRAY_BUF))
    _set_u32(out, _OFF_OBJ_KEY_BUF, len(_OBJ_KEY_BUF))
    _set_u32(out, _OFF_OBJ_VAL_BUF, len(_OBJ_VAL_BUF))
    _set_u32(out, _OFF_DEBUG_OFFSET, _u32(raw, _OFF_DEBUG_OFFSET) + shift)

    # Function offset/infoOffset use 25-bit fields; keep the other flag bits.
    func_count = _u32(raw, _OFF_FUNC_COUNT)
    for i in range(func_count):
        base = _FUNC_TABLE + i * _SMALL_FUNC_HEADER
        w0 = _u32(out, base)
        w2 = _u32(out, base + 8)
        _set_u32(out, base, (w0 & ~_OFF_MASK) | ((w0 & _OFF_MASK) + shift))
        _set_u32(out, base + 8, (w2 & ~_OFF_MASK) | ((w2 & _OFF_MASK) + shift))

    out[-_FOOTER:] = hashlib.sha1(bytes(out[:-_FOOTER])).digest()
    return bytes(out)


def _build_literal_hbc(dest: Path) -> Path:
    """Write a valid ``.hbc`` with one array and one object literal site."""
    base = _insert_literal_buffers(HELLO.read_bytes())

    parsed = _libhbc.HBCFile.from_bytes(base)
    assert parsed.header().array_buffer_size == len(_ARRAY_BUF)
    assert bytes(_libhbc.Module.from_hbcfile(parsed).serialize()) == base

    proj = HermitProject.from_hbc(_write(base, dest.with_suffix(".base.hbc")))

    # NewArrayWithBuffer / NewObjectWithBuffer bodies start with count=0.
    ret = (92, [0.0], -1, -1, -1)
    array_fn = [(5, [0.0, 0.0, 0.0, 0.0], -1, -1, -1), ret]
    object_fn = [(1, [0.0, 0.0, 0.0, 0.0, 0.0], -1, -1, -1), ret]
    arr_idx = proj.apply_add_function(array_fn, 1)
    obj_idx = proj.apply_add_function(object_fn, 1)

    sites = list(proj.hbc.literal_sites())
    arr_site = next(s for s in sites if not s.is_object)
    assert arr_site.function_index == arr_idx and arr_site.count == 0

    arr_payload = encode_slp_sequence([(SLPTag.INTEGER, struct.pack("<i", 42))])
    proj.apply_array_resize(arr_site.function_index, arr_site.instruction_offset,
                            False, True, arr_payload, b"", sites.index(arr_site))

    key_index = proj.apply_add_identifier("Hello, ")
    proj.apply_add_identifier("mcp_test_key")
    sites = list(proj.hbc.literal_sites())
    obj_site = next(s for s in sites if s.is_object)
    assert obj_site.function_index == obj_idx and obj_site.count == 0
    key_payload = encode_slp_sequence([(SLPTag.SHORT_STRING, encode_slp_value(
        SLPTag.SHORT_STRING, str(key_index), string_count=len(proj.hbc.strings())))])
    val_payload = encode_slp_sequence([(SLPTag.INTEGER, struct.pack("<i", 7))])
    proj.apply_array_resize(obj_site.function_index, obj_site.instruction_offset,
                            True, True, val_payload, key_payload,
                            sites.index(obj_site))

    proj.write_patched(str(dest))

    final = _libhbc.HBCFile.from_bytes(dest.read_bytes())
    counts = sorted(s.count for s in final.literal_sites())
    assert counts == [1, 1], counts
    assert bytes(_libhbc.Module.from_hbcfile(final).serialize()) == dest.read_bytes()
    return dest


@pytest.fixture()
def call(tmp_path):
    """A fresh server (write root = ``tmp_path``, edits on) + a ``call(name, **kwargs)``,
    which returns a failure as ``{"error": ..., "error_type": ...}``."""
    session_mod._session = None  # each test gets an isolated Session
    server = build_server(root=str(tmp_path), allow_edits=True)
    tools = server._tool_manager._tools

    def _call(name, **kwargs):
        try:
            return tools[name].fn(**kwargs)
        except ToolError as exc:
            return {"error": str(exc.__cause__), "error_type": type(exc.__cause__).__name__}

    _call.tools = tools
    _call.root = tmp_path
    yield _call
    session_mod._session = None


def _write(data: bytes, path: Path) -> str:
    path.write_bytes(data)
    return str(path)


@pytest.fixture(scope="session")
def literal_hbc(tmp_path_factory) -> str:
    """Path to a session-scoped ``.hbc`` with one array + one object literal site."""
    dest = tmp_path_factory.mktemp("mcp-edit") / "literals.hbc"
    return str(_build_literal_hbc(dest))
