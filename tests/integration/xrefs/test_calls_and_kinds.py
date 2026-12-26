"""call_graph() and the async/generator flags on samples compiled for the test."""

import subprocess

import pytest

import _libhbc
from testutil import hermes_compiler


def _compile(version, opt, source, tmp_path):
    hermes = hermes_compiler(version)
    if hermes is None:
        pytest.skip(f"no hermes for HBC {version}")
    js, hbc = tmp_path / "a.js", tmp_path / "a.hbc"
    js.write_text(source)
    subprocess.run([hermes, opt, "-w", "-emit-binary", "-out", str(hbc), str(js)], check=True)
    return _libhbc.HBCFile.open(str(hbc))


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", [98, 99])
def test_super_call_is_in_the_call_graph(version, opt, tmp_path):
    f = _compile(version, opt, "globalThis.A = class {};"
                 "globalThis.B = class B extends A { constructor() { super(1); } };", tmp_path)
    names = [x.name for x in f.functions()]
    calls = [c for c in f.call_graph() if c.mnemonic == "CallWithNewTarget"]
    assert [names[c.caller_index] for c in calls] == ["B"]
    assert not calls[0].is_resolved


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", [98, 99])
def test_disassembly_keeps_the_kind_of_the_header(version, opt, tmp_path):
    f = _compile(version, opt, "globalThis.a = async function a() { await 1; };"
                 "globalThis.g = function* g() { yield 1; };"
                 "globalThis.p = function p() {};", tmp_path)

    def kinds():
        return [(x.name, x.isAsync, x.isGenerator) for x in f.functions()]
    before = kinds()
    for x in f.functions():
        f.disasm(x.index)
    assert kinds() == before
    assert {("a", True, False), ("g", False, True), ("p", False, False)} <= set(before)
