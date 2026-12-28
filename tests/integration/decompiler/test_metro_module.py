"""A decompiled Metro bundle must run, and its modules export the same values.

Also covers the values read before what they were read from changes."""

import subprocess

import pytest

import _libhbc
from testutil import hermes_compiler

VERSIONS = (94, 95, 96, 98, 99)

RUNTIME = """
var defs = {}, cache = {}, log = [];
globalThis.__d = function (f, id, deps) { defs[id] = [f, deps]; };
globalThis.__r = function req(id) {
  if (cache[id]) return cache[id].exports;
  var m = cache[id] = {exports: {}};
  defs[id][0](globalThis, req, null, null, m, m.exports, defs[id][1]);
  return m.exports;
};
"""

BUNDLE = """
__d(function (g, r, i, a, m, e, d) {
  var _interop = r(d[0]);
  Object.defineProperty(e, "__esModule", {value: true});
  e.default = void 0;
  var _lib = _interop(r(d[1])), _plain = _interop(r(d[2])), _named = r(d[2]);
  e.default = function () { return [_lib.default(2), _plain.default.limit, _named.run(3), _named.lazy.name2]; };
}, 0, [1, 2, 16]);
__d(function (g, r, i, a, m, e, d) {
  m.exports = function (x) { return x && x.__esModule ? x : {default: x}; };
  m.exports.__esModule = true;
  m.exports.default = m.exports;
}, 1, []);
__d(function (g, r, i, a, m, e, d) {
  Object.defineProperty(e, "__esModule", {value: true});
  e.default = function (x) { return x * 10; };
  e.name2 = "lib";
  e.count = 1;
  var before = e.count, first = e;
  e.count = before + 1;
  e.was = before;
  m = e.was;             // the parameters are ordinary variables
  e = {lost: m};
  first.last = e.lost;
}, 2, [16]);
__d(function (g, r, i, a, m, e, d) {
  var old = m.exports;
  old.gone = 1;
  m.exports = {limit: 3, run: function (x) { return x + 1; }, get lazy() { log.push("lazy"); return r(d[0]); }};
  m.exports.old = old.gone;
}, 16, [2]);
var main = __r(0);
print(JSON.stringify([main.default(), Object.keys(__r(2)), __r(2), __r(16), __r(1) === __r(1).default, log]));
"""

# What was read stays what it was, however the global or the property changes.
READ_THEN_CHANGED = """
globalThis.one = function () { return "old"; };
globalThis.box = {k: 1};
globalThis.n = 1;
var log = [];
Object.defineProperty(globalThis, "seen", {get: function () { log.push("get"); return log; }});
function callOld() { var f = one; one = function () { return "new"; }; return f() + one(); }
function useOld() { var b = globalThis.box; globalThis.box = {k: 2}; return b.k + "," + globalThis.box.k; }
function count() { var s = ""; for (var i = 0; i < 3; i++) { var was = n; n = was * 2; s += was + ":" + n + " "; } return s; }
function getter() { var s = seen; return [s.length, s.length, s === log]; }
function swap(o) { var m = o.m; o.m = null; return m.call(o, 1); }
function missing() { try { return nowhere; } catch (e) { return e.name; } }
function late(o) { return o.m(o.m = null, 2); }
print(JSON.stringify([callOld(), useOld(), count(), getter(), missing(),
  swap({m: function (x) { return [x, this.m]; }}), late({m: function (x, y) { return [x, y]; }})]));
"""


def _hermes(version):
    exe = hermes_compiler(version)
    if exe is None:
        pytest.skip(f"no hermes for HBC {version}")
    return exe


def _run(exe, source, path):
    path.write_text(source)
    r = subprocess.run([exe, "-O0", "-w", str(path)], capture_output=True, text=True, timeout=20)
    assert r.returncode == 0, r.stderr + source
    return r.stdout


def _decompiled(exe, source, opt, tmp_path, clean=True):
    js, hbc = tmp_path / "in.js", tmp_path / "in.hbc"
    js.write_text(source)
    subprocess.run([exe, opt, "-w", "-emit-binary", "-out", str(hbc), str(js)], check=True)
    f = _libhbc.HBCFile.open(str(hbc))
    return f, f.decompile(f.header().global_code_index, nested=True, clean=clean)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
@pytest.mark.parametrize("clean", [True, False])
def test_bundle(clean, version, opt, tmp_path):
    exe = _hermes(version)
    f, code = _decompiled(exe, BUNDLE, opt, tmp_path, clean)
    if opt == "-O":  # as every release build; -O0 is only recognised from v98 on
        assert len(f.recover_modules()) == 4
    expected = _run(exe, RUNTIME + BUNDLE, tmp_path / "original.js")
    assert "lib" in expected
    assert _run(exe, RUNTIME + code + "\nglobal.call(globalThis);", tmp_path / "decompiled.js") == expected, code
    if f.recover_modules():
        assert "// module_16" in code, code  # the names are still there, to read


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
@pytest.mark.parametrize("clean", [True, False])
def test_read_then_changed(clean, version, opt, tmp_path):
    exe = _hermes(version)
    _, code = _decompiled(exe, READ_THEN_CHANGED, opt, tmp_path, clean)
    expected = _run(exe, READ_THEN_CHANGED, tmp_path / "original.js")
    assert _run(exe, code + "\nglobal.call(globalThis);", tmp_path / "decompiled.js") == expected, code


@pytest.mark.parametrize("version", VERSIONS)
@pytest.mark.parametrize("clean", [True, False])
def test_one_function_does_not_name_a_changed_value(clean, version, tmp_path):
    """Without the inner functions the names stand for the registers, but not when
    the function changes what they name."""
    f, _ = _decompiled(_hermes(version), READ_THEN_CHANGED + BUNDLE, "-O", tmp_path)
    text = {x.name: f.decompile(x.index, clean=clean) for x in f.functions()}
    assert "= one();" not in text["callOld"], text["callOld"]
    factory = {m.module_id: m.function_index for m in f.recover_modules()}
    assert "\n  module = " not in f.decompile(factory[1], clean=clean)
