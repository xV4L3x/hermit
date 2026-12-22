"""Source locations and file names, compared with what Hermes itself prints."""

import re
import shutil
import subprocess
from pathlib import Path

import pytest

import _libhbc

_LOCAL = Path.home() / ".local/share/hermit/hermes"
SOURCE = """function f(a) {
  var x = a + 1;

  g(x);
  return function () {
    return x;
  };
}
function g(y) {
  for (var i = 0; i < y; i++)
    if (i > 3) throw y;
}
f(2);
"""


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", [96, 98, 99])
def test_same_locations_as_hermes(version, opt, tmp_path):
    exe = shutil.which("hermes") if version == 96 else str(_LOCAL / f"hermes{version}")
    if not exe or not Path(exe).exists():
        pytest.skip(f"no hermes for HBC {version}")
    src, hbc = tmp_path / "located.js", tmp_path / "located.hbc"
    src.write_text(SOURCE)
    subprocess.run([exe, "-g", opt, "-emit-binary", "-out", hbc, src], check=True)
    dump = subprocess.run([exe, "-g", opt, "-dump-bytecode", src], capture_output=True, text=True, check=True).stdout
    expected, function = {}, None
    for line in dump.split("Debug source table:")[1].splitlines():
        if m := re.search(r"function idx (\d+)", line):
            function = expected.setdefault(int(m[1]), [])
        elif m := re.match(r"\s+bc (\d+): line (\d+) col (\d+)", line):
            function.append(tuple(map(int, m.groups())))
    assert sum(map(len, expected.values())) > 5

    f = _libhbc.HBCFile.open(str(hbc))
    assert f.source_files() == [str(src)]
    for i in range(len(f.functions())):
        assert [(p.address, p.line, p.column) for p in f.source_locations(i)] == expected.get(i, [])
        # v98 dropped the names of the variables.
        if version >= 98:
            assert not f.scope_variables(i) and not f.textified_callees(i)
        f.decompile(i)
    assert version >= 98 or [v.name for v in f.scope_variables(1)] == ["a", "x"][-len(f.scope_variables(1)):]
