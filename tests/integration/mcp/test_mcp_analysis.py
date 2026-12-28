"""MCP value-analysis and Metro module tools, on a small bundle compiled here and
on the generated corpus."""

import json
import subprocess

import pytest
from testutil import HERMES, corpus_path

# Metro shape: __d(factory, id, dependencyMap), then __r(entry). Module 1 calls an
# export of module 0.
_BUNDLE = """
var mods = {};
function __d(f, id, deps) { mods[id] = {f: f, deps: deps, m: {exports: {}}}; }
function __r(id) {
  var x = mods[id];
  if (!x.done) { x.done = true; x.f(globalThis, __r, null, null, x.m, x.m.exports, x.deps); }
  return x.m.exports;
}
__d(function (global, _$$_REQUIRE, _d, _a, module, exports, _dependencyMap) {
  exports.double = function double(n) { return n * 2; };
}, 0, []);
__d(function (global, _$$_REQUIRE, _d, _a, module, exports, _dependencyMap) {
  var lib = _$$_REQUIRE(_dependencyMap[0]);
  print(lib.double(21));
}, 1, [0]);
__r(1);
"""


@pytest.fixture()
def bundle(call, tmp_path):
    if HERMES is None:
        pytest.skip("hermes (HBC 96) not installed")
    src, out = tmp_path / "bundle.js", tmp_path / "bundle.hbc"
    src.write_text(_BUNDLE)
    subprocess.run([HERMES, "-O", "-emit-binary", "-g0", "-out", str(out), str(src)],
                   check=True, timeout=60)
    res = call("open_hbc", path=str(out))
    assert "error" not in res, res
    return call


def test_list_modules(bundle):
    metro = bundle("list_modules")["metro"]
    assert len(metro) == bundle("hbc_info")["modules"]["metro"] == 2
    page = bundle("list_modules", limit=1, offset=1)
    assert page["metro"] == metro[1:] and page["metro_total"] == 2


def test_get_module(bundle):
    lib, app = bundle("get_module", module=0), bundle("get_module", module="module:1")
    assert (lib["is_entry"], app["is_entry"]) == (False, True)
    assert app["dependencies"] == [0]
    assert lib["included_by"] == [{"module_id": 1, "dependency_indices": [0]}]
    assert app["included_by"] == []
    export, = lib["exports"]["names"]
    assert export["name"] == "double"
    assert export["value"]["function_index"] in lib["functions"]
    assert "error" in bundle("get_module", module=7)


def test_module_functions_and_decompilation(bundle):
    for module in (0, 1):
        ids = bundle("get_module", module=module)["functions"]
        listed = bundle("list_functions", module=module)["functions"]
        assert [f["index"] for f in listed] == ids
        assert {f["module_id"] for f in listed} == {module}

        res = bundle("decompile_module", module=module)
        assert [f["function_index"] for f in res["functions"]] == ids
        assert res["functions"][0]["javascript"] == \
            bundle("decompile", func=ids[0])["javascript"]
        by_register = bundle("decompile_module", module=module, registers=True)["functions"][0]["javascript"]
        assert by_register == bundle("decompile", func=ids[0], registers=True)["javascript"]
        assert by_register != res["functions"][0]["javascript"]
    page = bundle("decompile_module", module=0, limit=1, offset=1)
    assert page["total"] == 2 and len(page["functions"]) == 1
    outside = bundle("get_function", func="__d")["function"]["index"]
    listed = bundle("list_functions")["functions"]
    assert "module_id" not in listed[outside]


def test_resolved_calls_cross_modules(bundle):
    export, = bundle("get_module", module=0)["exports"]["names"]
    double = export["value"]["function_index"]
    factory = bundle("get_module", module=1)["function_index"]

    callees = bundle("get_resolved_calls", func=factory)["calls"]
    call_site = next(c for c in callees if c["callee_index"] == double)
    assert call_site["via"] == "Export"
    callers = bundle("get_resolved_calls", func=double, direction="callers")["calls"]
    assert callers == [{"caller_index": factory, "offset": call_site["offset"],
                        "via": "Export", "is_construct": False}]
    assert "error" in bundle("get_resolved_calls", func=double, direction="sideways")


def test_value_flow(bundle):
    factory = bundle("get_module", module=1)["function_index"]
    flow = bundle("get_value_flow", func=factory)["instructions"]
    assert any(i["result"] and i["result"]["kind"] == "Module" for i in flow)
    offsets = {i["offset"]: i["mnemonic"]
               for i in bundle("disassemble", func=factory)["instructions"]}
    assert all(offsets[i["offset"]] == i["mnemonic"] for i in flow)


def test_environments(call):
    call("open_hbc", path=str(corpus_path("env_chain_g.hbc")))
    outer = call("get_environments", func="outer")
    middle = call("get_environments", func="middle")
    inner = call("get_environments", func="inner")

    slot, = outer["environments"][0]["slots"]
    assert (slot["slot"], slot["name"]) == (0, "x")
    assert {u["is_store"] for u in slot["uses"]} == {True, False}
    outer_key = {"function_index": outer["function_index"],
                 "offset": outer["environments"][0]["offset"]}
    assert middle["captured"] == middle["environments"][0]["parent"] == outer_key
    assert inner["environments"] == []
    assert outer_key in [a["env"] for a in inner["accesses"]]


def test_string_xrefs_report_literal_elements(call):
    call("open_hbc", path=str(corpus_path("xrefs_literals.hbc")))
    literals = {(s["function_index"], s["instruction_offset"]): s
                for s in call("list_literal_sites", limit=-1)["sites"]}
    kinds = set()
    for i in range(call("list_strings")["total"]):
        for site in call("get_string_xrefs", string=i)["sites"]:
            if site["kind"] == "Operand":
                assert "element_index" not in site
                continue
            kinds.add(site["kind"])
            literal = literals[site["function_index"], site["instruction_offset"]]
            elements = literal["keys" if site["kind"] == "ObjectKey" else "elements"]
            holders = [k for k, e in enumerate(elements) if "string" in e and e["value"] == i]
            assert (holders[0], len(holders)) == (site["element_index"], site["element_count"])
    assert kinds == {"ArrayElement", "ObjectKey", "ObjectValue"}


def test_literal_sites_carry_their_edit_index(call):
    call("open_hbc", path=str(corpus_path("array_object_literals.hbc")))
    everything = call("list_literal_sites", limit=-1)["sites"]
    assert [s["index"] for s in everything] == list(range(len(everything)))
    objects = call("list_literal_sites", kind="object", limit=-1)["sites"]
    assert objects and all(everything[s["index"]] == s for s in objects)


def test_analysis_results_are_json_serializable(bundle):
    for name, kwargs in [("get_module", {"module": 1}), ("decompile_module", {"module": 1}),
                         ("get_resolved_calls", {"func": 0}), ("get_value_flow", {"func": 0}),
                         ("get_environments", {"func": 0})]:
        json.dumps(bundle(name, **kwargs))
