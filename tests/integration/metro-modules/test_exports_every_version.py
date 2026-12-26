"""Modules, exports and calls across modules of one bundle compiled for every
HBC version: the instructions differ a lot from v98 on, what they mean doesn't."""

import subprocess

import pytest

import _libhbc
from testutil import hermes_compiler

VERSIONS = (94, 95, 96, 98, 99)

# The shapes Metro and Babel write. Ids 0 and 16 are also constants of the code
# before the first module, which has branches: v98 loads them only once.
BUNDLE = """
if (globalThis.a) print(0, 16); else print(16, 0);
globalThis.b = globalThis.c ? 0 : 16;
__d(function (g, r, i, a, m, e, d) {
  var _interop = r(d[0]);
  Object.defineProperty(e, "__esModule", {value: true});
  e.default = void 0;
  var lib = _interop(r(d[1])), named = r(d[2]);
  e.default = function start() { named.run(lib.default); return named["a-b"](); };
}, 0, [1, 2, 16]);
__d(function (g, r, i, a, m, e, d) {
  m.exports = function _interopRequireDefault(e) { return e && e.__esModule ? e : {default: e}; };
  m.exports.__esModule = true;
  m.exports.default = m.exports;
}, 1, []);
__d(function (g, r, i, a, m, e, d) {
  "use strict";
  Object.defineProperty(e, "__esModule", {value: true});
  function Lib() {}
  e.default = Lib;
  Object.defineProperty(e, "viaGetter", {enumerable: true, get: function () { return r(d[0]).run; }});
}, 2, [16]);
__d(function (g, r, i, a, m, e, d) {
  var key = "computed";
  function run(x) { return x; }
  m.exports = {run: run, limit: 3, off: false, none: null, text: "t", "a-b": function dashed() {},
               get lazy() { return r(d[0]); }, [key]: run};
}, 16, [2]);
__d(function (g, r, i, a, m, e, d) {
  for (var k in g) e["x" + k] = 1;
  e["quoted name"] = 5;
}, 17, []);
__r(0);
function __d() {}
function __r() {}
"""


def _open(version, source, tmp_path, *flags):
    hermes = hermes_compiler(version)
    if hermes is None:
        pytest.skip(f"no hermes for HBC {version}")
    js, hbc = tmp_path / "a.js", tmp_path / "a.hbc"
    js.write_text(source)
    subprocess.run([hermes, "-O", "-w", *flags, "-emit-binary", "-out", str(hbc), str(js)], check=True)
    return _libhbc.HBCFile.open(str(hbc))


def _exports(f, module):
    """name -> value, a function as its name."""
    out = {}
    for n in f.module_exports(module).names:
        v = n.value
        out[n.name] = (None if v is None else f.functions()[v.index].name
                       if v.kind == _libhbc.AbstractValue.Kind.Closure else str(v))
    return out


@pytest.mark.parametrize("version", VERSIONS)
def test_modules(version, tmp_path):
    f = _open(version, BUNDLE, tmp_path)
    assert [(m.module_id, list(m.dependencies)) for m in f.recover_modules()] == [
        (0, [1, 2, 16]), (1, []), (2, [16]), (16, [2]), (17, [])]
    assert f.metro_entry_modules() == [0]


@pytest.mark.parametrize("version", VERSIONS)
def test_exports(version, tmp_path):
    f = _open(version, BUNDLE, tmp_path)
    assert _exports(f, 0) == {"default": "start"}
    assert _exports(f, 2) == {"default": "Lib", "viaGetter": "module_16.run"}
    # A value that isn't a constant may be unknown before v98, never another one.
    got = _exports(f, 16)
    want = {"run": "run", "limit": "3", "off": "false", "none": "null", "text": '"t"',
            "a-b": "dashed", "lazy": "module_2", "computed": "run"}
    assert set(got) == set(want)
    assert {k: v for k, v in got.items() if v != want[k]} == {}
    assert set(_exports(f, 17)) == {"quoted name"}
    assert [f.module_exports(m).es_module for m in (0, 1, 2, 16, 17)] == [True, True, True, False, False]
    assert [f.module_exports(m).dynamic_names for m in (0, 16, 17)] == [False, False, True]


@pytest.mark.parametrize("version", VERSIONS)
def test_calls_across_modules(version, tmp_path):
    f = _open(version, BUNDLE, tmp_path)
    names = [x.name for x in f.functions()]
    calls = {(names[g.index], names[c.callee]) for g in f.functions() for c in f.resolved_calls(g.index)}
    assert {("start", "run"), ("start", "dashed")} <= calls
    assert any(callee == "_interopRequireDefault" for _, callee in calls)


@pytest.mark.parametrize("version", [98, 99])
def test_call_require(version, tmp_path):
    """A bundle compiled with -Xmetro-require: the module id is in the instruction."""
    f = _open(version, """
        __d($SHBuiltin.moduleFactory(0, function (g, r, i, a, m, e, d) {
          var x = r(5); e.f = x.g; e.h = function h() { return r(7).k(); }; }), 0, [5, 7]);
        __d($SHBuiltin.moduleFactory(5, function (g, r, i, a, m, e, d) { e.g = 1; }), 5, []);
        __d($SHBuiltin.moduleFactory(7, function (g, r, i, a, m, e, d) { e.k = function k() {}; }), 7, []);
        """, tmp_path, "-Xmetro-require")
    assert "CallRequire" in {i.mnemonic for x in f.functions() for i in f.disasm(x.index)}
    assert _exports(f, 0) == {"f": "module_5.g", "h": "h"}
    names = [x.name for x in f.functions()]
    assert [names[c.callee] for c in f.resolved_calls(names.index("h"))] == ["k"]
