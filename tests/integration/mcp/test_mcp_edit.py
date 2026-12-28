"""MCP editing tests using direct tool calls.

``hello.hbc`` covers instructions, strings and function edits. The generated
``literal_hbc`` fixture covers array and object literal operations.

These files have no exception handler or ``SwitchImm``. Handler relocation is
tested in ``test_mcp_multiversion.py``, the refusals in the C++ unit tests and
the CLI patcher tests.
"""

import hashlib
import io
import json
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import _libhbc
import pytest
from test_mcp_read import READ_TOOLS
from testutil import corpus_path

REPO_ROOT = Path(__file__).resolve().parents[3]
HELLO = REPO_ROOT / "tests" / "fixtures" / "hello.hbc"

# Opcodes referenced by the structural tests (HBC 96).
OP_LOAD_CONST_ZERO = 122
OP_LOAD_CONST_INT = 111
OP_RET = 92


@pytest.fixture()
def hello(call):
    return call("open_hbc", path=str(HELLO))


EDIT_TOOLS = {
    "patch_instruction", "set_string_value", "add_string", "set_literal_element",
    "add_literal_element", "remove_literal_element", "assemble_function",
    "add_function", "diff_image", "write_hbc", "discard_edits",
    "add_identifier", "rename_identifier",
}


def test_tool_catalogue(call):
    assert set(call.tools) == READ_TOOLS | EDIT_TOOLS


# instructions: same-size patch

def test_patch_instruction_same_size(call, hello):
    res = call("patch_instruction", func=0, offset=0x1B,
               opcode="LoadConstString", operands=[0, 4])
    assert "error" not in res, res
    assert res["old_mnemonic"] == "LoadConstString"
    assert res["mnemonic"] == "LoadConstString"
    assert len(bytes.fromhex(res["bytes"])) == 4
    assert res["is_patched"] is True

    ins = call("disassemble", func=0)["instructions"]
    target = next(i for i in ins if i["offset"] == 0x1B)
    assert target["operands"][1]["value"] == 4
    assert target["operands"][1]["string"] == "use strict"


def test_patch_instruction_rejects_size_change(call, hello):
    # LoadConstString is 4 bytes; a Ret is 2 -> refuse (use assemble_function).
    res = call("patch_instruction", func=0, offset=0x1B, opcode="Ret", operands=[0])
    assert "error" in res
    assert "same-size" in res["error"] or "assemble_function" in res["error"]
    assert call("diff_image")["is_patched"] is False


def test_patch_instruction_shared_bytecode_needs_edit_all(call):
    call("open_hbc", path=str(corpus_path("xrefs_literals_g0.hbc")))
    shared = [f for f in call("list_functions")["functions"] if f["shared"]]
    assert len(shared) == 2
    ins = call("disassemble", func=shared[0]["index"])["instructions"][0]
    edit = {"func": shared[0]["index"], "offset": ins["offset"], "opcode": ins["opcode"],
            "operands": [o["value"] for o in ins["operands"]]}

    refused = call("patch_instruction", **edit)
    assert "shared bytecode" in refused["error"]
    assert call("diff_image")["is_patched"] is False
    assert "error" not in call("patch_instruction", **edit, edit_all=True)


def test_patch_instruction_unknown_offset(call, hello):
    res = call("patch_instruction", func=0, offset=0x9999, opcode="Ret", operands=[0])
    assert "error" in res
    assert "no instruction at offset" in res["error"]


# strings

def test_set_string_value_relocation(call, hello):
    old = call("list_strings", limit=100)["strings"][3]["value"]
    assert old == "hermit"

    res = call("set_string_value", string=3, value="A much longer value!")
    assert "error" not in res, res
    assert res["index"] == 3
    assert res["old_value"] == "hermit"
    assert res["new_value"] == "A much longer value!"

    after = call("list_strings", limit=100)["strings"]
    assert after[3]["value"] == "A much longer value!"
    assert [s["value"] for s in after[:3]] == ["!", "Hello, ", "global"]


def test_set_string_value_refuses_identifier(call, hello):
    strings = call("list_strings", limit=100)["strings"]
    ident = next(s for s in strings if s["kind"] == "Identifier")
    res = call("set_string_value", string=ident["index"], value="zzz")
    assert "error" in res
    assert "rename_identifier" in res["error"]


def test_set_string_value_unknown(call, hello):
    res = call("set_string_value", string="nothing-matches", value="x")
    assert "error" in res


def test_add_string(call, hello):
    before = call("hbc_info")["header"]["string_count"]
    res = call("add_string", value="brandNewString")
    assert "error" not in res, res
    assert res["index"] == before
    assert res["is_patched"] is True

    strings = call("list_strings", limit=100)["strings"]
    assert len(strings) == before + 1
    assert strings[before]["value"] == "brandNewString"
    assert strings[before]["kind"] == "String"


def test_add_string_rejects_bad_values(call, hello):
    assert "error" in call("add_string", value="")
    assert "error" in call("add_string", value="caf\u00e9")  # non-ASCII


# identifiers

def _by_value(call, value):
    return [s for s in call("list_strings", limit=100)["strings"] if s["value"] == value]


def test_add_identifier(call, hello):
    res = call("add_identifier", value="brandNewName")
    assert "error" not in res, res
    assert [s["kind"] for s in _by_value(call, "brandNewName")] == ["Identifier"]
    assert "already exists" in call("add_identifier", value="brandNewName")["error"]


def test_rename_identifier_everywhere(call, hello):
    sites = call("get_string_xrefs", string="greet")["sites"]
    res = call("rename_identifier", identifier="greet", value="welcomeAll")
    assert "error" not in res, res
    assert res["site_count"] == len(sites) > 1
    assert res["warnings"] == []
    assert _by_value(call, "greet") == []
    assert call("get_string_xrefs", string="welcomeAll")["sites"] == sites
    assert call("verify_roundtrip")["byte_identical"] is True


def test_rename_identifier_reports_a_merge(call, hello):
    res = call("rename_identifier", identifier="log", value="console")
    assert "error" not in res, res
    assert len(res["warnings"]) == 1 and "same property" in res["warnings"][0]


def test_rename_identifier_number_is_an_index(call, hello):
    index = _by_value(call, "greet")[0]["index"]
    call("add_identifier", value=str(index))
    res = call("rename_identifier", identifier=index, value="byIndex")
    assert res["old_value"] == "greet", res


def test_rename_identifier_single_site(call, hello):
    sites = call("get_string_xrefs", string="greet")["sites"]
    site = next(s for s in sites if s["mnemonic"].startswith("GetById"))
    where = {"func": site["function_index"], "offset": site["instruction_offset"]}

    res = call("rename_identifier", identifier="greet", value="other", **where)
    assert "error" not in res, res
    assert call("get_string_xrefs", string="other")["sites"] == [site]
    assert site not in call("get_string_xrefs", string="greet")["sites"]


def test_rename_identifier_refusals_change_nothing(call, hello):
    for kwargs in (
        {"identifier": "hermit"},                             # kind String
        {"identifier": "greet", "func": 0},                   # offset missing
        {"identifier": "greet", "func": 0, "offset": 0x1B},   # names another string
        {"identifier": "absent"},
    ):
        assert "error" in call("rename_identifier", value="other", **kwargs), kwargs
    assert call("diff_image")["is_patched"] is False


# literals (array + object sites from the synthesized fixture)

def _sites(call):
    return call("list_literal_sites", limit=100)["sites"]


def test_list_literal_fixture(call, literal_hbc):
    call("open_hbc", path=literal_hbc)
    sites = _sites(call)
    assert len(sites) == 2
    arr = next(s for s in sites if not s["is_object"])
    obj = next(s for s in sites if s["is_object"])
    assert arr["count"] == 1 and arr["elements"][0]["value"] == 42
    assert obj["count"] == 1 and obj["elements"][0]["value"] == 7
    assert obj["keys"][0]["string"] == "Hello, "


def test_set_literal_element_value(call, literal_hbc):
    call("open_hbc", path=literal_hbc)
    arr_i = next(i for i, s in enumerate(_sites(call)) if not s["is_object"])

    res = call("set_literal_element", site=arr_i, index=0, tag="Integer", value="99")
    assert "error" not in res, res
    assert res["site"]["elements"][0]["value"] == 99
    assert res["is_patched"] is True


def test_set_literal_element_type_change(call, literal_hbc):
    call("open_hbc", path=literal_hbc)
    arr_i = next(i for i, s in enumerate(_sites(call)) if not s["is_object"])

    res = call("set_literal_element", site=arr_i, index=0, tag="Null", value="")
    assert "error" not in res, res
    assert res["site"]["elements"][0]["tag"] == "Null"
    assert res["site"]["elements"][0]["value"] is None


def test_literal_element_out_of_range(call, literal_hbc):
    call("open_hbc", path=literal_hbc)
    arr_i = next(i for i, s in enumerate(_sites(call)) if not s["is_object"])
    res = call("set_literal_element", site=arr_i, index=5, tag="Integer", value="1")
    assert "error" in res
    assert "out of range" in res["error"]


def test_add_and_remove_literal_element(call, literal_hbc):
    call("open_hbc", path=literal_hbc)
    arr_i = next(i for i, s in enumerate(_sites(call)) if not s["is_object"])

    added = call("add_literal_element", site=arr_i, tag="Number", value="1.5")
    assert "error" not in added, added
    assert added["site"]["count"] == 2
    assert added["site"]["elements"][1]["tag"] == "Number"
    assert added["site"]["elements"][1]["value"] == 1.5

    removed = call("remove_literal_element", site=arr_i)
    assert "error" not in removed, removed
    assert removed["site"]["count"] == 1
    assert removed["site"]["elements"][0]["value"] == 42


def test_object_literal_edit(call, literal_hbc):
    call("open_hbc", path=literal_hbc)
    obj_i = next(i for i, s in enumerate(_sites(call)) if s["is_object"])

    strings = call("list_strings", limit=100)["strings"]
    key_index = next(
        i for i, s in enumerate(strings)
        if s["value"] == "mcp_test_key"
    )

    res = call("set_literal_element", site=obj_i, index=0,
               tag="Integer", value="123")
    assert res["site"]["elements"][0]["value"] == 123

    added = call("add_literal_element", site=obj_i,
                 tag="Integer", value="5", key_index=key_index)

    assert "error" not in added, added
    assert added["site"]["count"] == 2
    assert added["site"]["elements"][1]["value"] == 5
    assert added["site"]["keys"][1]["value"] == key_index

    removed = call("remove_literal_element", site=obj_i)
    assert removed["site"]["count"] == 1

def test_literal_identifier_string_is_refused(call, literal_hbc):
    # 9999 is past the end of the string table.
    call("open_hbc", path=literal_hbc)
    arr_i = next(i for i, s in enumerate(_sites(call)) if not s["is_object"])
    res = call("set_literal_element", site=arr_i, index=0, tag="ShortString",
               value="9999")
    assert "error" in res


def test_edit_of_a_long_literal_is_not_reported_as_a_failure(call, literal_hbc, monkeypatch):
    """The edit is applied before the result is built."""
    call("open_hbc", path=literal_hbc)
    monkeypatch.setattr("hermit_mcp.tools_read.MAX_RESPONSE", 100)
    res = call("add_literal_element", site=0, tag="Integer", value="5")
    assert res["site"]["count"] == 2 and "elements" not in res["site"]


# image lifecycle: diff / write / discard

def test_diff_image(call, hello):
    res = call("diff_image")
    assert res["byte_identical"] is True
    assert res["changed_bytes"] == 0
    assert res["image_size"] == res["disk_size"]

    call("add_string", value="x")
    res = call("diff_image")
    assert res["is_patched"] is True
    assert res["byte_identical"] is False
    assert res["changed_bytes"] > 0
    assert res["image_sha1"] != res["disk_sha1"]


def test_write_hbc_and_reopen_roundtrip(call, hello):
    call("set_string_value", string=3, value="round-trip-value")
    out = call.root / "produced.hbc"
    res = call("write_hbc", out_path=str(out))
    assert "error" not in res, res
    assert res["written"] == call("diff_image")["image_size"]
    assert out.exists()

    reopened = call("open_hbc", path=str(out))
    assert "error" not in reopened, reopened
    assert call("verify_roundtrip")["byte_identical"] is True
    values = [s["value"] for s in call("list_strings", limit=100)["strings"]]
    assert values[3] == "round-trip-value"


def test_literal_edit_write_reopen_roundtrip(call, literal_hbc):
    call("open_hbc", path=literal_hbc)
    arr_i = next(i for i, s in enumerate(_sites(call)) if not s["is_object"])
    call("set_literal_element", site=arr_i, index=0, tag="Integer", value="1234")
    call("add_literal_element", site=arr_i, tag="Integer", value="9")

    out = call.root / "literals_out.hbc"
    res = call("write_hbc", out_path=str(out))
    assert "error" not in res, res

    _libhbc.HBCFile.open(str(out))  # directly re-parsable by the C++ parser
    call("open_hbc", path=str(out))
    sites = _sites(call)
    arr = next(s for s in sites if not s["is_object"])
    assert [e["value"] for e in arr["elements"]] == [1234, 9]
    assert call("verify_roundtrip")["byte_identical"] is True


def test_write_hbc_refuses_source_overwrite(call, hello):
    call("set_string_value", string=3, value="changed")
    res = call("write_hbc", out_path=str(HELLO))
    assert "error" in res
    assert res["error_type"] == "PermissionDenied"


def test_write_hbc_never_overwrites(call, hello):
    """Open, closed or never opened: an existing file keeps its content."""
    opened, closed, other, link = (call.root / f"{n}.hbc" for n in "abcd")
    for path in (opened, closed, other):
        path.write_bytes(HELLO.read_bytes())
    link.symlink_to(other)
    call("open_hbc", path=str(opened))
    call("close_hbc", hbc_id=call("open_hbc", path=str(closed))["hbc_id"])
    call("add_string", value="edited", hbc_id=hello["hbc_id"])
    for target in (opened, closed, other, link):
        res = call("write_hbc", out_path=str(target), hbc_id=hello["hbc_id"])
        assert res["error_type"] == "PermissionDenied", target
        assert target.read_bytes() == HELLO.read_bytes()


def test_failed_write_leaves_no_file(call, hello, monkeypatch):
    class Full(io.BytesIO):
        def write(self, data):
            raise OSError("disk full")

    def full_disk(path, mode):
        Path(path).touch()
        return Full()

    monkeypatch.setattr("hermit_mcp.permissions.open", full_disk, raising=False)
    out = call.root / "out.hbc"
    assert "disk full" in call("write_hbc", out_path=str(out))["error"]
    assert not out.exists()


def test_source_rewritten_on_disk(call):
    """The server works on the version it opened, and survives a truncation."""
    src = call.root / "src.hbc"
    src.write_bytes(HELLO.read_bytes())
    call("open_hbc", path=str(src))
    src.write_bytes(b"")
    assert call("decompile", func=0)["javascript"]
    call("write_hbc", out_path=str(call.root / "copy.hbc"))
    assert (call.root / "copy.hbc").read_bytes() == HELLO.read_bytes()
    assert call("add_string", value="x")["is_patched"] is True


def test_concurrent_edits_are_all_kept(call, hello):
    """SDK 2.x runs tools in worker threads: no acknowledged edit may be lost."""
    before = call("hbc_info")["header"]["string_count"]
    interval = sys.getswitchinterval()
    sys.setswitchinterval(1e-5)
    try:
        with ThreadPoolExecutor(16) as pool:
            res = list(pool.map(lambda i: call("add_string", value=f"s{i}"), range(48)))
    finally:
        sys.setswitchinterval(interval)
    assert len({r["index"] for r in res}) == 48
    assert call("hbc_info")["header"]["string_count"] == before + 48


def test_permissive_file_is_read_only(call):
    call("open_hbc", path=str(HELLO), permissive=True)
    assert call("decompile", func=0)["javascript"]
    assert "read-only" in call("add_string", value="x")["error"]
    assert "read-only" in call("rename_identifier", identifier="greet", value="x")["error"]
    call("discard_edits")  # reloads in the same mode
    assert "read-only" in call("add_string", value="x")["error"]


def test_write_hbc_refuses_outside_root(call, hello):
    sibling = call.root.parent / f"{call.root.name}-evil"  # shares the root's prefix
    sibling.mkdir()
    (call.root / "link").symlink_to(sibling)
    for outside in (call.root.parent / "outside.hbc", sibling / "x.hbc",
                    call.root / "link" / "x.hbc", call.root / ".." / "outside.hbc"):
        res = call("write_hbc", out_path=str(outside))
        assert res["error_type"] == "PermissionDenied", outside
        assert not outside.exists()


def test_truncated_literal_instruction_is_refused(call, literal_hbc):
    """The patcher would write past the function body."""
    data = bytearray(Path(literal_hbc).read_bytes())
    site = next(s for s in _libhbc.HBCFile.from_bytes(bytes(data)).literal_sites()
                if not s.is_object)
    header = 128 + 16 * site.function_index + 4  # small header, bytecodeSizeInBytes: 15 bits
    word = int.from_bytes(data[header:header + 4], "little")
    data[header:header + 4] = ((word & ~0x7FFF) | (site.instruction_offset + 6)).to_bytes(4, "little")
    data[-20:] = hashlib.sha1(data[:-20]).digest()
    path = call.root / "truncated.hbc"
    path.write_bytes(data)
    call("open_hbc", path=str(path))
    index = next(i for i, s in enumerate(_sites(call)) if not s["is_object"])
    for tool, args in (("set_literal_element", {"index": 0, "tag": "Integer", "value": "1"}),
                       ("add_literal_element", {}), ("remove_literal_element", {})):
        assert "truncated instruction" in call(tool, site=index, **args)["error"]


def test_write_hbc_refuses_bad_extension(call, hello):
    res = call("write_hbc", out_path=str(call.root / "out.txt"))
    assert "error" in res
    assert "extension" in res["error"]
    assert "error" not in call("write_hbc", out_path=str(call.root / "main.jsbundle"))


def test_discard_edits(call, hello):
    call("set_string_value", string=3, value="temporary")
    assert call("diff_image")["is_patched"] is True

    res = call("discard_edits")
    assert "error" not in res, res
    assert res["is_patched"] is False
    assert call("diff_image")["is_patched"] is False
    assert call("diff_image")["byte_identical"] is True
    assert call("list_strings", limit=100)["strings"][3]["value"] == "hermit"


# Structural function edits

def test_function_ir_and_assemble_identity(call, hello):
    ir = call("function_ir", func=1)
    assert "error" not in ir, ir
    assert ir["instructions"]

    entries = [[e["opcode"], e["operand_values"], e["jump_target"],
                e["addr_operand_pos"], e["orig_offset"]] for e in ir["instructions"]]
    before = [i["mnemonic"] for i in call("disassemble", func=1)["instructions"]]

    res = call("assemble_function", func=1, ir=entries)
    assert "error" not in res, res
    assert res["instruction_count"] == len(entries)
    assert res["is_patched"] is True

    after = [i["mnemonic"] for i in call("disassemble", func=1)["instructions"]]
    assert after == before


def test_assemble_function_insert_instruction(call, hello):
    ir = call("function_ir", func=1)["instructions"]
    body = [[e["opcode"], e["operand_values"], e["jump_target"],
             e["addr_operand_pos"], e["orig_offset"]] for e in ir]
    # Prepend `LoadConstZero r3`; frameSize 11 -> 12.
    body.insert(0, [OP_LOAD_CONST_ZERO, [3.0], None, -1, -1])

    res = call("assemble_function", func=1, ir=body, frame_size=12)
    assert "error" not in res, res
    mnemonics = [i["mnemonic"] for i in call("disassemble", func=1)["instructions"]]
    assert mnemonics[0] == "LoadConstZero"
    assert len(mnemonics) == len(body)
    # The other function is untouched.
    assert call("disassemble", func=0)["instructions"][0]["mnemonic"] == "DeclareGlobalVar"


def test_assemble_function_insert_jump(call, hello):
    ir = call("function_ir", func=1)["instructions"]
    body = [[e["opcode"], e["operand_values"], e["jump_target"],
             e["addr_operand_pos"], e["orig_offset"]] for e in ir]
    # `JNotEqual r1, r2` (Addr8, Reg8, Reg8) jumping to the original Ret (last).
    body.insert(0, [186, [0.0, 1.0, 2.0], len(body), 0, -1])

    res = call("assemble_function", func=1, ir=body, frame_size=11)
    assert "error" not in res, res
    ins = call("disassemble", func=1)["instructions"]
    assert ins[0]["mnemonic"] == "JNotEqual"
    # The displacement points at the Ret instruction's offset.
    ret_off = ins[-1]["offset"]
    assert ins[0]["offset"] + ins[0]["operands"][0]["value"] == ret_off


def test_add_function(call, hello):
    before = call("hbc_info")["header"]["function_count"]
    ir = [{"opcode": OP_LOAD_CONST_ZERO, "operand_values": [0.0], "jump_target": None,
           "addr_operand_pos": -1, "orig_offset": -1},
          {"opcode": OP_RET, "operand_values": [0.0], "jump_target": None,
           "addr_operand_pos": -1, "orig_offset": -1}]
    res = call("add_function", ir=ir, frame_size=1)
    assert "error" not in res, res
    assert res["function_index"] == before

    mnemonics = [i["mnemonic"] for i in
                 call("disassemble", func=res["function_index"])["instructions"]]
    assert mnemonics == ["LoadConstZero", "Ret"]

    out = call.root / "with_new_fn.hbc"
    assert "error" not in call("write_hbc", out_path=str(out))
    call("open_hbc", path=str(out))
    assert call("hbc_info")["header"]["function_count"] == before + 1


def test_signed_imm32_roundtrip(call, hello):
    """function_ir reports a negative Imm32 as a raw u32; assemble_function accepts
    that value back."""
    res = call("add_function", ir=[[OP_LOAD_CONST_INT, [0.0, -5.0], -1, -1, -1],
                                   [OP_RET, [0.0], -1, -1, -1]], frame_size=1)
    assert "error" not in res, res
    idx = res["function_index"]

    ir = call("function_ir", func=idx)["instructions"]
    assert ir[0]["operand_values"][1] == 4294967291  # raw u32 of -5
    entries = [[e["opcode"], e["operand_values"], e["jump_target"],
                e["addr_operand_pos"], e["orig_offset"]] for e in ir]

    again = call("assemble_function", func=idx, ir=entries)
    assert "error" not in again, again
    val = call("disassemble", func=idx)["instructions"][0]["operands"][1]["value"]
    assert val == -5


def test_assemble_edit_all_on_unshared_function(call, hello):
    ir = call("function_ir", func=0)["instructions"]
    entries = [[e["opcode"], e["operand_values"], e["jump_target"],
                e["addr_operand_pos"], e["orig_offset"]] for e in ir]
    res = call("assemble_function", func=0, ir=entries, edit_all=True)
    assert "error" not in res, res


# Errors and JSON-serializability

def test_edit_error_without_open_file(call):
    res = call("patch_instruction", func=0, offset=0, opcode="Ret", operands=[0])
    assert "error" in res
    assert "no file is open" in res["error"]


def test_empty_ir_is_a_clear_error(call, hello):
    assert "error" in call("assemble_function", func=0, ir=[])
    assert "error" in call("add_function", ir=[], frame_size=1)


def test_edit_results_are_json_serializable(call, literal_hbc):
    call("open_hbc", path=str(HELLO))
    call("add_string", value="json-probe")
    call("set_string_value", string=3, value="json-value")
    for name, kwargs in [
        ("patch_instruction", {"func": 0, "offset": 0x1B,
                               "opcode": "LoadConstString", "operands": [0, 4]}),
        ("set_literal_element", {"site": 0, "index": 0, "tag": "Integer", "value": "1"}),
        ("add_literal_element", {"site": 0, "tag": "Integer", "value": "1"}),
        ("remove_literal_element", {"site": 0}),
        ("diff_image", {}),
        ("function_ir", {"func": 0}),
        ("assemble_function", {"func": 0, "ir": [
            [e["opcode"], e["operand_values"], e["jump_target"],
             e["addr_operand_pos"], e["orig_offset"]]
            for e in call("function_ir", func=0)["instructions"]]}),
    ]:
        if name in ("set_literal_element", "add_literal_element",
                    "remove_literal_element"):
            continue
        json.dumps(call(name, **kwargs))  # raises TypeError if not serializable

    call("open_hbc", path=str(literal_hbc))
    for name, kwargs in [
        ("list_literal_sites", {}),
        ("set_literal_element", {"site": 0, "index": 0, "tag": "Integer", "value": "1"}),
        ("add_literal_element", {"site": 0, "tag": "Integer", "value": "2"}),
        ("remove_literal_element", {"site": 0}),
    ]:
        json.dumps(call(name, **kwargs))
