"""MCP edits on every supported HBC version, checked by running the written file
on the Hermes VM of the same version. A missing VM skips its version (see
``patcher/test_multiversion.py`` for where they are looked up)."""

import os
import shutil
import subprocess
from pathlib import Path

import pytest

_LOCAL = Path.home() / ".local" / "share" / "hermit" / "hermes"

_SAMPLE = """
function total(o) { var s = 0; for (var i = 0; i < 4; i++) s += o.alpha; return s; }
function risky(x) { try { if (x < 0) throw new Error("neg"); return x; } catch (e) { return -1; } }
var obj = {alpha: 10, beta: "two"};
var list = [1, 2, 3];
print("label", total(obj), risky(5), risky(-5));
print(JSON.stringify(obj), list.join("-"));
"""
_OUTPUT = ["label 40 5 -1", '{"alpha":10,"beta":"two"} 1-2-3']


def _hermes(version):
    if version == 96:
        return shutil.which("hermes")
    local = _LOCAL / f"hermes{version}"
    return os.environ.get(f"HERMES{version}") or (str(local) if local.exists() else None)


@pytest.fixture(params=(94, 95, 96, 98, 99))
def vm(request, call, tmp_path):
    """``run(name) -> stdout lines`` of the current image, on a fresh sample (or on
    the source given as indirect parameter ``(version, source)``)."""
    version, source = request.param if isinstance(request.param, tuple) else (
        request.param, _SAMPLE)
    hermes = _hermes(version)
    if hermes is None:
        pytest.skip(f"no hermes for HBC {version}")
    src, hbc = tmp_path / "sample.js", tmp_path / "sample.hbc"
    src.write_text(source)
    subprocess.run([hermes, "-O", "-emit-binary", "-g0", "-out", str(hbc), str(src)],
                   check=True, timeout=60)
    assert call("open_hbc", path=str(hbc))["version"] == version

    def run(name):
        out = tmp_path / f"{name}.hbc"
        res = call("write_hbc", out_path=str(out))
        assert "error" not in res, res
        r = subprocess.run([hermes, str(out)], capture_output=True, text=True, timeout=30)
        assert r.returncode == 0, r.stderr
        return r.stdout.splitlines()

    return run


def ok(res):
    assert "error" not in res, res
    return res


def _site(call, kind):
    return call("list_literal_sites", kind=kind)["sites"][0]


def test_read_tools(vm, call):
    assert vm("copy") == _OUTPUT
    assert call("verify_roundtrip")["byte_identical"] is True
    for f in call("list_functions")["functions"]:
        i = f["index"]
        for name in ("disassemble", "decompile", "get_cfg", "function_ir", "get_value_flow",
                     "get_environments", "get_resolved_calls"):
            ok(call(name, func=i))
        assert all(x["mnemonic"] != "???"
                   for x in call("disassemble", func=i)["instructions"])
    assert len(call("opcode_table")["opcodes"]) > 190


def test_string_and_identifiers(vm, call):
    ok(call("set_string_value", string="label", value="a longer label"))
    ok(call("rename_identifier", identifier="alpha", value="renamed"))
    assert vm("out") == ["a longer label 40 5 -1", '{"renamed":10,"beta":"two"} 1-2-3']


def test_rename_single_site(vm, call):
    site = next(s for s in call("get_string_xrefs", string="alpha")["sites"]
                if s["kind"] == "Operand")
    ok(call("rename_identifier", identifier="alpha", value="gamma",
            func=site["function_index"], offset=site["instruction_offset"]))
    assert vm("out") == ["label NaN 5 -1", _OUTPUT[1]]


def test_literals(vm, call):
    array, obj = _site(call, "array"), _site(call, "object")
    ok(call("set_literal_element", site=array["index"], index=0, tag="Integer", value="7"))
    ok(call("add_literal_element", site=array["index"], tag="Integer", value="4"))
    key = ok(call("add_identifier", value="gamma"))["index"]
    ok(call("add_literal_element", site=obj["index"], tag="True", value="", key_index=key))
    assert vm("out") == ["label 40 5 -1",
                         '{"alpha":10,"beta":"two","gamma":true} 7-2-3-4']
    ok(call("remove_literal_element", site=array["index"]))
    ok(call("remove_literal_element", site=obj["index"]))
    assert vm("removed")[1] == '{"alpha":10,"beta":"two"} 7-2-3'


def test_object_value(vm, call):
    res = call("set_literal_element", site=_site(call, "object")["index"], index=0,
               tag="Integer", value="20")
    ok(res)
    assert vm("out") == ["label 80 5 -1", '{"alpha":20,"beta":"two"} 1-2-3']


_UNDEFINED = """
var o = {a: undefined, b: 1, c: "two", d: undefined, e: 2.5};
print(Object.keys(o).map(function (k) { return k + "=" + o[k]; }).join());
"""


@pytest.mark.parametrize("vm", [(v, _UNDEFINED) for v in (98, 99)], indirect=True)
def test_undefined_in_an_object_literal(vm, call):
    """Tag 6 is ``undefined`` from HBC 98 on, a string index before."""
    site = _site(call, "object")
    assert [e["tag"] for e in site["elements"]] == [
        "Undefined", "Integer", "ShortString", "Undefined", "Number"]
    ok(call("set_literal_element", site=site["index"], index=0, tag="Integer", value="9"))
    ok(call("set_literal_element", site=site["index"], index=1, tag="Undefined", value=""))
    assert vm("set") == ["a=9,b=undefined,c=two,d=undefined,e=2.5"]
    key = ok(call("add_identifier", value="f"))["index"]
    ok(call("add_literal_element", site=site["index"], tag="True", value="", key_index=key))
    assert vm("add") == ["a=9,b=undefined,c=two,d=undefined,e=2.5,f=true"]
    ok(call("remove_literal_element", site=site["index"]))
    ok(call("remove_literal_element", site=site["index"]))
    assert vm("remove") == ["a=9,b=undefined,c=two,d=undefined"]


def test_tag_6_has_one_meaning_per_version(vm, call):
    version = call("hbc_info")["version"]
    site = _site(call, "array")["index"]
    tag = "ByteString" if version >= 98 else "Undefined"
    assert f"literals have no {tag}" in call(
        "set_literal_element", site=site, index=0, tag=tag, value="0")["error"]


_CLOSURE = """
function counter() { var n = 0; return function () { return ++n; }; }
var next = counter(); next();
print(next());
"""


@pytest.mark.parametrize("vm", [(v, _CLOSURE) for v in (94, 95, 96, 98, 99)], indirect=True)
def test_nested_decompilation(vm, call):
    flat = ok(call("decompile", func="counter"))["javascript"]
    nested = ok(call("decompile", func="counter", nested=True))["javascript"]
    assert "++" not in flat and nested.count("function") > flat.count("function")


_STRING_SWITCH = """
function f(x) { switch (x) { %s default: return -1; } }
print(f("k3"), f("zz"));
""" % " ".join(f'case "k{i}": return {i};' for i in range(12))


@pytest.mark.parametrize("vm", [(v, _STRING_SWITCH) for v in (98, 99)], indirect=True)
def test_string_switch_labels(vm, call):
    switch = next(i for i in call("disassemble", func="f")["instructions"] if "switch_targets" in i)
    assert sorted(switch["switch_strings"]) == sorted(f"k{i}" for i in range(12))
    assert len(switch["switch_strings"]) == len(switch["switch_targets"])


_MIXED = """
function f(x) { return x; }
print(JSON.stringify({a: 1, b: 2, c: f(3), d: f(4)}));
"""


@pytest.mark.parametrize("vm", [(v, _MIXED) for v in (96, 98, 99)], indirect=True)
def test_remove_from_object_with_computed_values_is_refused(vm, call):
    """The remaining stores would write outside the object."""
    assert "error" in call("remove_literal_element", site=_site(call, "object")["index"])
    assert vm("out") == ['{"a":1,"b":2,"c":3,"d":4}']


_PROTO = """
var p = {base: 1};
print(JSON.stringify({__proto__: p, alpha: 1, gamma: 3}));
"""


@pytest.mark.parametrize("vm", [(v, _PROTO) for v in (98, 99)], indirect=True)
def test_rename_to_an_existing_key_is_refused(vm, call):
    assert "error" in call("rename_identifier", identifier="gamma", value="alpha")
    ok(call("rename_identifier", identifier="gamma", value="delta"))
    assert vm("out") == ['{"alpha":1,"delta":3}']


def test_structural_edit(vm, call):
    """Insert no-ops (jumps, long relaxation, exception handler relocated), and add
    a function."""
    opcodes = {o["mnemonic"]: o["opcode"] for o in call("opcode_table")["opcodes"]}
    for name in ("total", "risky"):
        ir = ok(call("function_ir", func=name))["instructions"]
        for x in ir:
            if x["jump_target"] is not None and x["jump_target"] > 0:
                x["jump_target"] += 70
        ir[1:1] = [[opcodes["Mov"], [0, 0], None, -1, -1]] * 70
        ok(call("assemble_function", func=name, ir=ir))
    added = ok(call("add_function", ir=[[opcodes["LoadConstZero"], [0], None, -1, -1],
                                        [opcodes["Ret"], [0], None, -1, -1]]))
    assert added["function_index"] == call("list_functions")["total"] - 1
    assert vm("out") == _OUTPUT
