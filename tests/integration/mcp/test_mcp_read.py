"""Read-tool tests using ``hello.hbc`` and in-process tool calls."""

import json
from pathlib import Path

import pytest

import _libhbc

REPO_ROOT = Path(__file__).resolve().parents[3]
HELLO = REPO_ROOT / "tests" / "fixtures" / "hello.hbc"


READ_TOOLS = {
    "open_hbc", "list_open_files", "close_hbc", "hbc_info", "section_map",
    "verify_roundtrip", "list_functions", "get_function", "function_ir",
    "list_strings", "get_string_xrefs", "list_literal_sites", "disassemble",
    "decompile", "get_cfg", "get_call_graph", "list_modules",
    "get_source_locations", "opcode_table", "get_module", "decompile_module",
    "get_resolved_calls", "get_value_flow", "get_environments",
}


def test_read_tool_catalogue(call):
    assert READ_TOOLS <= set(call.tools)


def test_open_and_list(call):
    res = call("open_hbc", path=str(HELLO))
    assert res["version"] == 96
    assert res["function_count"] == 2
    assert res["string_count"] == 8
    assert res["hbc_id"].startswith("hbc")
    assert res["path"] == str(HELLO)

    files = call("list_open_files")
    assert files["active"] == res["hbc_id"]
    assert len(files["files"]) == 1
    assert files["files"][0]["name"] == "hello"
    assert files["files"][0]["path"] == str(HELLO)


def test_open_is_idempotent(call):
    a = call("open_hbc", path=str(HELLO))["hbc_id"]
    b = call("open_hbc", path=str(HELLO))["hbc_id"]
    assert a == b
    assert len(call("list_open_files")["files"]) == 1


def test_hbc_info(call):
    call("open_hbc", path=str(HELLO))
    info = call("hbc_info")
    h = info["header"]
    assert h["version"] == 96
    assert h["function_count"] == 2
    assert len(h["source_hash"]) == 40  # SHA-1 as hex
    assert isinstance(info["source_files"], list)
    assert info["modules"] == {"metro": 0, "cjs": 0}


def test_list_functions_and_pagination(call):
    call("open_hbc", path=str(HELLO))
    res = call("list_functions", limit=1, offset=0)
    assert res["total"] == 2
    assert len(res["functions"]) == 1
    assert res["functions"][0]["index"] == 0

    res2 = call("list_functions", limit=1, offset=1)
    assert res2["functions"][0]["index"] == 1

    filtered = call("list_functions", filter="global")
    assert filtered["total"] == 1
    assert filtered["functions"][0]["name"] == "global"


def test_get_function_by_index_and_name(call):
    call("open_hbc", path=str(HELLO))
    by_idx = call("get_function", func=0)["function"]
    by_name = call("get_function", func="global")["function"]
    by_prefix = call("get_function", func="func:0")["function"]
    assert by_idx["index"] == by_name["index"] == by_prefix["index"] == 0
    assert by_idx["frame_size"] >= 1


def test_disassemble_and_decompile(call):
    call("open_hbc", path=str(HELLO))
    dis = call("disassemble", func=0)
    assert dis["function"]["name"] == "global"
    assert dis["instructions"]
    assert all("mnemonic" in i and "operands" in i for i in dis["instructions"])

    dec = call("decompile", func="func:0")
    assert dec["function_index"] == 0
    assert "javascript" in dec and dec["javascript"].strip()
    hbc = _libhbc.HBCFile.open(str(HELLO))
    assert dec["javascript"] == hbc.decompile(0)
    assert call("decompile", func=0, registers=True)["javascript"] == hbc.decompile(0, clean=False) != hbc.decompile(0)


def test_list_strings_and_xrefs(call):
    call("open_hbc", path=str(HELLO))
    strings = call("list_strings", limit=100)
    assert strings["total"] == 8
    kinds = {s["kind"] for s in strings["strings"]}
    assert kinds <= {"String", "Identifier"}

    ident = call("list_strings", kind="identifier", limit=100)
    assert ident["total"] == 3
    assert all(s["kind"] == "Identifier" for s in ident["strings"])

    xrefs = call("get_string_xrefs", string="string:0")
    assert xrefs["string_index"] == 0
    assert xrefs["sites"]  # "!" is used somewhere

    by_value = call("get_string_xrefs", string="global")
    assert by_value["string_value"] == "global"


def test_cfg_and_dot(call):
    call("open_hbc", path=str(HELLO))
    cfg = call("get_cfg", func=0)
    assert "blocks" in cfg and cfg["blocks"]
    assert "entry_id" in cfg

    with_dot = call("get_cfg", func=0, dot=True)
    assert with_dot["dot"].startswith("digraph")


def test_call_graph(call):
    call("open_hbc", path=str(HELLO))
    summary = call("get_call_graph")
    assert summary["total"] == summary["resolved"] + summary["unresolved"]
    around = call("get_call_graph", func=0, direction="callees")
    assert around["direction"] == "callees"
    assert isinstance(around["edges"], list)


def test_section_map_and_roundtrip(call):
    call("open_hbc", path=str(HELLO))
    sections = call("section_map")["sections"]
    names = [s["name"] for s in sections]
    assert "file header" in names
    assert all({"offset", "size", "align"} <= set(s) for s in sections)

    rt = call("verify_roundtrip")
    assert rt["byte_identical"] is True
    assert rt["image_sha1"] == rt["serialized_sha1"]


def test_function_ir(call):
    call("open_hbc", path=str(HELLO))
    ir = call("function_ir", func=0)
    assert ir["instructions"]
    first = ir["instructions"][0]
    assert set(first) >= {"opcode", "mnemonic", "operand_values",
                          "jump_target", "addr_operand_pos", "orig_offset"}


def test_opcode_table(call):
    call("open_hbc", path=str(HELLO))
    table = call("opcode_table")  # defaults to the active project's version
    assert table["version"] == 96
    assert len(table["opcodes"]) > 100
    assert any(o["mnemonic"] == "Ret" for o in table["opcodes"])


def test_literal_sites_empty_on_hello(call):
    call("open_hbc", path=str(HELLO))
    res = call("list_literal_sites")
    assert res["total"] == 0


def test_results_are_json_serializable(call):
    call("open_hbc", path=str(HELLO))
    for name, kwargs in [
        ("hbc_info", {}), ("list_functions", {}), ("list_strings", {}),
        ("disassemble", {"func": 0}), ("get_cfg", {"func": 0}),
        ("get_call_graph", {}), ("section_map", {}), ("verify_roundtrip", {}),
        ("function_ir", {"func": 0}), ("get_source_locations", {"func": 0}),
        ("opcode_table", {}),
    ]:
        json.dumps(call(name, **kwargs))  # raises TypeError if not serializable


# Error responses

def test_error_missing_file(call):
    res = call("open_hbc", path=str(HELLO.parent / "does_not_exist.hbc"))
    assert "error" in res
    assert res["error_type"] == "FileNotFoundError"


@pytest.mark.parametrize("name", ["main.jsbundle", "index.android.bundle", "noextension"])
def test_open_with_any_extension(name, call, tmp_path):
    (tmp_path / name).write_bytes(HELLO.read_bytes())
    link = tmp_path / "link.hbc"
    link.symlink_to(tmp_path / name)
    for path in (tmp_path / name, link):
        assert call("open_hbc", path=str(path))["function_count"] == 2


@pytest.mark.parametrize("content", [b"", b"var a = 1;", b"\xc6\x1f\xbc"])
def test_error_not_bytecode(content, call, tmp_path):
    (tmp_path / "plain.hbc").write_bytes(content)
    for permissive in (False, True):
        assert "not Hermes bytecode" in call("open_hbc", path=str(tmp_path / "plain.hbc"), permissive=permissive)["error"]


def test_property_xrefs_by_name(call):
    call("open_hbc", path=str(HELLO))
    sites = call("get_string_xrefs", string="greet")["sites"]
    assert any(s["mnemonic"].startswith(("PutById", "GetById")) for s in sites), sites


def test_error_unknown_function(call):
    call("open_hbc", path=str(HELLO))
    res = call("get_function", func="nope")
    assert "error" in res
    assert "nope" in res["error"]


def test_error_out_of_range(call):
    call("open_hbc", path=str(HELLO))
    res = call("get_function", func=999)
    assert "error" in res
    assert "out of range" in res["error"]


def test_error_no_open_file(call):
    res = call("hbc_info")
    assert "error" in res
    assert "no file is open" in res["error"]


def test_close_hbc(call):
    hbc_id = call("open_hbc", path=str(HELLO))["hbc_id"]
    closed = call("close_hbc")
    assert closed["closed"] == hbc_id
    assert closed["active"] is None
    assert call("list_open_files")["files"] == []


# Response size

def test_listings_are_paginated(call):
    call("open_hbc", path=str(HELLO))
    whole = call("disassemble", func=0)
    page = call("disassemble", func=0, limit=2, offset=1)
    assert page["total"] == whole["total"] == len(whole["instructions"])
    assert page["instructions"] == whole["instructions"][1:3]
    ir = call("function_ir", func=0)["instructions"]
    assert call("function_ir", func=0, limit=2, offset=1)["instructions"] == ir[1:3]

    text = call("decompile", func=0)
    lines = text["javascript"].split("\n")
    assert text["total_lines"] == len(lines)
    assert call("decompile", func=0, limit=2, offset=1)["javascript"] == "\n".join(lines[1:3])


def test_oversized_response_is_refused(call, monkeypatch):
    monkeypatch.setattr("hermit_mcp.tools_read.MAX_RESPONSE", 1000)
    assert "error" not in call("open_hbc", path=str(HELLO))
    assert "use limit/offset" in call("disassemble", func=0)["error"]
    assert "error" not in call("disassemble", func=0, limit=1)


def test_string_filter_ignores_case(call):
    call("open_hbc", path=str(HELLO))
    found = call("list_strings", filter="HELLO")["strings"]
    assert [s["value"] for s in found] == ["Hello, "]
