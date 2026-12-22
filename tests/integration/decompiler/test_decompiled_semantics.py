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

# name -> (source, argument lists). Plain arithmetic only: method calls, for-in
# and closures are not rendered as runnable JS yet.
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

# Needs SwitchImm: UIntSwitchImm (v98+) is not structured yet.
DENSE_SWITCH = (
    "function f(x, n) { var r = 0; for (var i = 0; i < n; i++) { switch (x + i) { "
    + " ".join(f"case {k}: r = r * 2 + {k};" + (" break;" if k % 3 else "") for k in range(12))
    + " case 12: continue; default: r += 5; } r++; } return r; }",
    ["0, 1", "0, 14", "3, 2", "11, 3", "50, 1"])


def _run_js(exe, code, calls, path):
    # Warnings about undeclared registers go to stderr; stdout is what matters.
    path.write_text(code + "\n" + "\n".join(f"print(JSON.stringify(f({c})));" for c in calls))
    r = subprocess.run([exe, str(path)], capture_output=True, text=True, timeout=5)
    assert r.returncode == 0, r.stderr + "\n" + code
    return r.stdout.splitlines()


def _decompile(exe, source, opt, tmp_path):
    src, hbc = tmp_path / "sample.js", tmp_path / "sample.hbc"
    src.write_text(source + "\nglobalThis.f = f;\n")
    subprocess.run([exe, opt, "-emit-binary", "-out", str(hbc), str(src)], check=True, timeout=60)
    f = _libhbc.HBCFile.open(str(hbc))
    index = next(i for i, fn in enumerate(f.functions()) if fn.name == "f")
    return f.decompile(index)


def _check(version, opt, source, calls, tmp_path):
    exe = _hermes(version)
    code = _decompile(exe, source, opt, tmp_path)
    assert "unstructured region" not in code, code
    expected = _run_js(exe, source, calls, tmp_path / "original.js")
    assert len(expected) == len(calls)
    assert _run_js(exe, code, calls, tmp_path / "decompiled.js") == expected, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_same_behaviour(version, sample, opt, tmp_path):
    _check(version, opt, *SAMPLES[sample], tmp_path)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS[:3])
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
