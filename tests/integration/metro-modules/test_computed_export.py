"""Exports whose name is a computed key: PutOwnByVal takes the value before the key."""

import subprocess

import pytest

import _libhbc
from testutil import hermes_compiler


@pytest.mark.parametrize("version", [94, 95, 96])
def test_computed_key_is_the_name(version, tmp_path):
    hermes = hermes_compiler(version)
    if hermes is None:
        pytest.skip(f"no hermes for HBC {version}")
    js, hbc = tmp_path / "a.js", tmp_path / "a.hbc"
    js.write_text("""
        __d(function (g, r, i, a, m, e, d) { m.exports = {["realName"]: "someValue"}; }, 0, []);
        __d(function (g, r, i, a, m, e, d) { var k = "kk"; m.exports = {x: 1, [k]: "v"}; }, 1, []);
        function __d() {}""")
    subprocess.run([hermes, "-O", "-emit-binary", "-out", str(hbc), str(js)], check=True)
    f = _libhbc.HBCFile.open(str(hbc))
    assert [str(n) for n in f.module_exports(0).names] == ['<ModuleExport realName = "someValue">']
    assert {n.name for n in f.module_exports(1).names} == {"x", "kk"}
