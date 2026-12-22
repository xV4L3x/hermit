"""The decompiled code must behave like the original.

Each sample is compiled to bytecode, decompiled, and both versions are run on
the same inputs by the Hermes VM. Text-only checks can't catch a dropped branch
or a loop test evaluated once.
"""

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

import _libhbc

_LOCAL = Path.home() / ".local/share/hermit/hermes"


def _hermes(version):
    if version == 96:
        return shutil.which("hermes")
    env = os.environ.get(f"HERMES{version}")
    if env and Path(env).exists():
        return env
    path = _LOCAL / f"hermes{version}"
    return str(path) if path.exists() else None


VERSIONS = [
    pytest.param(v, marks=pytest.mark.skipif(_hermes(v) is None, reason=f"no hermes for HBC {v}"))
    for v in (94, 95, 96, 98, 99)
]

# name -> (source, argument lists).
SAMPLES = {
    "while_early_return": (
        "function f(a, x) { for (var i = 0; i < a.length; i++) { if (a[i] === x) return i; } return -1; }",
        ["[5, 6, 7], 7", "[5], 5", "[5, 6], 9", "[], 1"]),
    "nested_break": (
        "function f(n, m) { var s = 0; for (var i = 0; i < n; i++) for (var j = 0; j < m; j++)"
        " { if (j === 3) break; s += i * j + 1; } return s; }",
        ["3, 5", "0, 2", "4, 2"]),
    "labeled_jumps": (
        "function f(n) { var s = 0; outer: for (var i = 0; i < n; i++) { for (var j = 0; j < 5; j++)"
        " { if (j === i) continue outer; if (i === 4) break outer; s = s * 2 + j + 1; } s += 7; } return s; }",
        ["0", "3", "9"]),
    "while_continue": (
        "function f(n) { var c = 0; while (n > 0) { n--; if (n % 3 === 0) continue; if (n === 1) break;"
        " c += n; } return c; }",
        ["0", "2", "10"]),
    "grouped_cases": (
        'function f(x) { switch (x) { case 1: return "a"; case 2: case 3: return "b"; case 10: return "c";'
        ' default: return "d"; } }',
        ["1", "2", "3", "10", "7"]),
    "case_fall_through": (
        "function f(x) { var r = 0; switch (x) { case 1: r += 1; case 2: r += 10; break; case 3: r += 100;"
        " default: r += 1000; } return r; }",
        ["1", "2", "3", "4"]),
    "switch_in_loop": (
        "function f(n) { var r = 0; loop: for (var i = 0; i < n; i++) { switch (i % 5) { case 0: continue;"
        " case 1: r += 1; break; case 2: r *= 3; case 3: r += 2; break; default: if (r > 40) break loop; } r++; }"
        " return r; }",
        ["0", "4", "30"]),
    "throw_in_loop": (
        "function f(n) { var r = 0; for (var i = 0; i < n; i++) { try { if (i === 2) throw 5; if (i === 6) break;"
        " r += i; } catch (e) { r += e * 100; continue; } r += 1000; } return r; }",
        ["1", "3", "9"]),
    "finally_runs_once": (
        "function f(x) { var r = 1; try { r = r * 3; if (x) return r; r += 4; } finally { r = r * 10; }"
        " return r; }",
        ["0", "1"]),
    "caught_value_used_after_loop": (
        "function f(b) { var a = 0; for (var i = 0; i < 4; i++) { try { throw b; } catch (e) { a = e | 0; }"
        " i = (b ^ i) | 0; if (i < 0) break; } return a + i; }",
        ["3", "-2"]),
    "reused_parameter_register": (
        'function f(a, b) { return "|" + a + "," + b + "," + (a | 0); }',
        ["1, 2", '"x", "y"']),
}

# Ten or more string cases: a StringSwitchImm table from v98 on, comparisons before.
STRING_SWITCH = (
    "function f(x, n) { var r = 0; switch (x) { "
    + " ".join(f"case 'k{i}': r += {i};{' break;' if i % 3 else ''}" for i in range(14))
    + " case 'a\\n\"': return 'esc'; case 'dup': case 'same': r = 50; break; default: r = -1; } return r + n; }",
    [f'"k{i}", 1' for i in range(15)] + ['"a\\n\\"", 1', '"dup", 1', '"same", 1', "3, 1", "undefined, 1"])

# Compiled to a jump table: SwitchImm, or UIntSwitchImm from v98 on.
DENSE_SWITCH = (
    "function f(x, n) { var r = 0; for (var i = 0; i < n; i++) { switch (x + i) { "
    + " ".join(f"case {k}: r = r * 2 + {k};" + (" break;" if k % 3 else "") for k in range(12))
    + " case 12: continue; default: r += 5; } r++; } return r; }",
    ["0, 1", "0, 14", "3, 2", "11, 3", "50, 1"])


# These need nested=True: a closure and the variables it captures share a scope.
NESTED_SAMPLES = {
    "method_calls": (
        'function f(s) { var r = []; for (var i = s.length - 1; i >= 0; i--) r.push(s.charAt(i));'
        ' return r.join("") + "|" + s.replace(/a/g, "b"); }',
        ['"banana"', '""']),
    "this_and_many_arguments": (
        "function f(a) { var o = {v: a, m: function (x, y, z, w, q) { return [this.v, x, y, z, w, q, arguments.length]; }};"
        " var g = o.m; return [o.m(1, 2, 3, 4, 5), o.m(), g.call({v: 9}, a)]; }",
        ["7"]),
    "constructors": (
        "function f(x) { function P(a, b) { this.a = a; this.b = b; } P.prototype.sum = function () { return this.a + this.b; };"
        ' try { if (x < 0) throw new Error("neg" + x); return new P(x, 2).sum(); } catch (e) { return e.message; } }',
        ["4", "-1"]),
    "captured_variables": (
        "function f(n) { var c = n; function inc(d) { c += d; return c; } inc(1); inc(2);"
        " return [c, [1, 2].map(function (v) { c++; return v * c; }), c]; }",
        ["5"]),
    "for_in": (
        "function f(o) { var r = []; for (var k in o) { if (k === 'skip') continue; if (k === 'stop') break; r.push(k + o[k]); }"
        " return r; }",
        ["{a: 1, skip: 2, b: 3, stop: 4, c: 5}", "null", "[7, 8]", "{}"]),
    "for_in_then_code": (
        "function f(o) { var n = 0, last; for (var k in o) { for (var j in o[k]) n += o[k][j]; last = k; } return [n, last, k]; }",
        ["{a: [1, 2], b: {x: 3}}", "undefined"]),
    "object_literals": (
        "function f(a, b) { var o = {k: a, z: [1, 2, b], u: undefined, 'x-y': b, n: 1}; o.w = o.k + o.z[2]; delete o.k;"
        " o[a] = b; return [o, 'u' in o, Object.keys(o)]; }",
        ["1, 2", '"p", null']),
    "arguments_object": (
        "function f(a) { var s = 0; a = 50; for (var i = 0; i < arguments.length; i++) s += arguments[i]; return [s, a]; }",
        ["1, 2, 3", ""]),
    "array_spread_key_order": (
        "function f(a) { var o = {}; o[a] = 'v'; return [o, [a, 1]]; }", ['"key"']),
    "typeof_tests": (
        "function f(x) { if (typeof x === 'object') return 'o'; if (typeof x === 'string' || typeof x === 'number') return 'sn';"
        " return typeof x === 'undefined' ? 'u' : 'other'; }",
        ["null", "{}", '"s"', "1", "undefined", "true"]),
    "generator": (
        "function f(n) { function* g(a) { var x = yield a; for (var i = 0; i < 2; i++) x += yield x * 2; return x; }"
        " var it = g(n), r = [], v = it.next(); while (!v.done) { r.push(v.value); v = it.next(r.length); } return [r, v.value]; }",
        ["3"]),
    "same_closure_twice": (
        "function f(a) { function mk(p) { return function () { return p + a; }; } return [mk(1)(), mk(2)()]; }", ["10"]),
}


# An iterable that logs the calls the engine makes. mode: 1 = return() throws,
# 2 = the third next() throws, 3 = no return().
ITERABLE = """
function It(log, values, mode) {
  var it = {};
  it[Symbol.iterator] = function () {
    log.push('begin');
    var i = 0, r = {next: function () {
      log.push('next');
      if (mode === 2 && i === 2) throw new Error('next' + i);
      return i < values.length ? {value: values[i++], done: false} : {value: 9, done: true};
    }};
    if (mode !== 3) r.return = function () {
      log.push('return');
      if (mode === 1) throw new Error('return');
      return {};
    };
    return r;
  };
  return it;
}
"""
_MODES = ["0", "1", "2", "3"]


def _logged(body):
    """f(mode): runs `body` with a fresh log and returns it with the outcome."""
    return ("function f(mode) { var log = [], end; try { end = (function () { %s })(); }"
            " catch (e) { end = 'threw ' + e.message; } return [log, end]; }" % body)


# Object rest passes the keys to leave out as an object without a prototype. The
# decompiled code calls HermesBuiltin, which only compiled code can reach.
OBJECT_REST = (
    "function f(o) { var {k, 'a-b': z = 3, toString: t, ...rest} = o; return [k, z, typeof t, rest]; }",
    ["{k: 1, m: 7}", "{'a-b': 2, q: 'x', k: 0}", "[4, 5]"])
COPY_REST = """
var HermesBuiltin = {copyDataProperties: function (to, from, skip) {
  Object.keys(from).forEach(function (k) { if (!(k in skip)) to[k] = from[k]; });
  return to;
}, silentSetPrototypeOf: Object.setPrototypeOf};
"""
OBJECT_PARENT = (
    "function f(p) { var o = {__proto__: p, a: 1, b: 'x'}, e = {__proto__: p};"
    " return [o.a, o.b, o.q, e.q, Object.getPrototypeOf(o) === p, typeof o.toString]; }",
    ["{q: 5}", "null", "7"])

# These compile to a plain loop over the iterator: written as for-of.
FOR_OF_SAMPLES = {
    "break_and_continue": _logged(
        "var r = 0; for (var x of It(log, [1, 2, 3, 9, 1], mode)) {"
        " if (x === 2) continue; if (x > 5) break; r += x; } return r;"),
    "return": _logged("for (var x of It(log, [0, 5, 6], mode)) { if (x) return x; } return 'none';"),
    "throw": _logged("for (var x of It(log, [1, 2], mode)) { if (x > 1) throw new Error('body' + x); }"),
    "code_before_break": _logged(
        "for (var x of It(log, [1, 2, 3], mode)) { log.push(x);"
        " if (x === 2) { log.push('leaving'); break; } } log.push('after');"),
    "nested_labels": _logged(
        "outer: for (var x of It(log, [1, 2, 3], mode)) { for (var y of It(log, [x, 7], mode)) {"
        " if (y === 1) continue outer; if (y === 2) break outer; log.push(y); } }"),
    "try_finally_inside": _logged(
        "for (var x of It(log, [1, 2, 3], mode)) { try { log.push(x); if (x === 1) continue; if (x === 2) throw 0; }"
        " catch (e) { break; } finally { log.push('f'); } }"),
    "arrays_and_strings": (
        "function f(mode) { var r = []; for (var x of [mode, 'q']) for (var c of 'ab') r.push(x + c); return r; }"),
}

# Array destructuring has no loop: the iterator calls are spelled out.
DESTRUCTURING_SAMPLES = {
    "defaults_and_holes": _logged("var [a, , b = 7, c = 8] = It(log, [1, 2, undefined], mode); return [a, b, c];"),
    "stops_early": _logged("var [a] = It(log, [1, 2], mode); return a;"),
    "rest": _logged("var [a, ...b] = It(log, [1, 2, 3], mode); return [a, b];"),
    "default_that_throws": _logged("var [a = null.x] = It(log, [undefined], mode); return a;"),
}


def _run_js(exe, code, calls, path):
    # Warnings about undeclared registers go to stderr; stdout is what matters.
    path.write_text(code + "\n" + "\n".join(f"print(JSON.stringify(f({c})));" for c in calls))
    r = subprocess.run([exe, str(path)], capture_output=True, text=True, timeout=5)
    assert r.returncode == 0, r.stderr + "\n" + code
    return r.stdout.splitlines()


def _decompile(exe, source, opt, tmp_path, nested=False):
    src, hbc = tmp_path / "sample.js", tmp_path / "sample.hbc"
    src.write_text(source + "\nglobalThis.f = f;\n")
    subprocess.run([exe, opt, "-emit-binary", "-out", str(hbc), str(src)], check=True, timeout=60)
    f = _libhbc.HBCFile.open(str(hbc))
    index = next(i for i, fn in enumerate(f.functions()) if fn.name == "f")
    return f.decompile(index, nested=nested)


def _check(version, opt, source, calls, tmp_path, nested=False, prelude=""):
    exe = _hermes(version)
    code = _decompile(exe, source, opt, tmp_path, nested)
    assert "unstructured region" not in code, code
    expected = _run_js(exe, prelude + source, calls, tmp_path / "original.js")
    assert len(expected) == len(calls)
    assert _run_js(exe, prelude + code, calls, tmp_path / "decompiled.js") == expected, code
    return code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_same_behaviour(version, sample, opt, tmp_path):
    _check(version, opt, *SAMPLES[sample], tmp_path)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", NESTED_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_same_behaviour_nested(version, sample, opt, tmp_path):
    _check(version, opt, *NESTED_SAMPLES[sample], tmp_path, nested=True)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", FOR_OF_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_for_of(version, sample, opt, tmp_path):
    code = _check(version, opt, FOR_OF_SAMPLES[sample], _MODES, tmp_path, nested=True, prelude=ITERABLE)
    assert re.search(r"for \(\w+ of \w+\)", code) and "Symbol.iterator" not in code, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", DESTRUCTURING_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_array_destructuring(version, sample, opt, tmp_path):
    _check(version, opt, DESTRUCTURING_SAMPLES[sample], _MODES, tmp_path, nested=True, prelude=ITERABLE)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_object_rest(version, opt, tmp_path):
    _check(version, opt, *OBJECT_REST, tmp_path, nested=True, prelude=COPY_REST)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_object_literal_with_a_parent(version, opt, tmp_path):
    _check(version, opt, *OBJECT_PARENT, tmp_path, nested=True)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_dense_switch(version, opt, tmp_path):
    _check(version, opt, *DENSE_SWITCH, tmp_path)


def test_yield_keeps_the_sent_value(tmp_path):
    exe = _hermes(96)
    if exe is None:
        pytest.skip("no hermes for HBC 96")
    src, hbc = tmp_path / "gen.js", tmp_path / "gen.hbc"
    src.write_text("function* g(a) { var x = yield a; var y = yield x * 2; return x + y; }\nglobalThis.g = g;\n")
    subprocess.run([exe, "-O", "-emit-binary", "-out", str(hbc), str(src)], check=True, timeout=60)
    f = _libhbc.HBCFile.open(str(hbc))
    code = next(c for c in (f.decompile(i) for i in range(len(f.functions()))) if "function*" in c)
    assert len(re.findall(r"^\s*\S+ = yield \S+;$", code, re.M)) == 2, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_string_switch(version, opt, tmp_path):
    _check(version, opt, *STRING_SWITCH, tmp_path)


@pytest.mark.skipif(_hermes(98) is None, reason="no hermes for HBC 98")
def test_undefined_in_a_v98_literal_does_not_shift_the_rest(tmp_path):
    """Tag 6 of a literal buffer is `undefined` from v98 on, not a string."""
    code = _decompile(_hermes(98), "function f() { return {a: 1, b: undefined, c: 'end'}; }", "-O", tmp_path)
    assert '{"a": 1, "b": undefined, "c": "end"}' in code


@pytest.mark.skipif(_hermes(98) is None, reason="no hermes for HBC 98")
@pytest.mark.parametrize("sample,opcode", [(DENSE_SWITCH, "UIntSwitchImm"), (STRING_SWITCH, "StringSwitchImm")])
def test_patcher_refuses_a_v98_jump_table(sample, opcode, tmp_path):
    """Module can't relocate a jump table, whatever the opcode is called."""
    exe, (source, _) = _hermes(98), sample
    _decompile(exe, source, "-O", tmp_path)
    f = _libhbc.HBCFile.open(str(tmp_path / "sample.hbc"))
    index = next(i for i, fn in enumerate(f.functions()) if fn.name == "f")
    assert any(i.mnemonic == opcode for i in f.disasm(index))
    from cli.project import _ir_from_disasm
    by_mn = {d.mnemonic: d for d in _libhbc.opcode_table(98)}
    with pytest.raises(ValueError, match="SwitchImm"):
        _ir_from_disasm(f.disasm(index), by_mn)
