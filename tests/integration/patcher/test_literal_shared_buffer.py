"""From HBC v98 on arrays and objects keep their values in one, deduplicated buffer:
an array site and an object site can read the same bytes."""

import json
import subprocess

import pytest

from cli.literals import SLPTag, encode_slp_sequence
from cli.project import HermitProject
from test_multiversion import VERSIONS
from testutil import hermes_compiler


@pytest.mark.parametrize("version", [p for p in VERSIONS if p.values[0] >= 98])
def test_array_edit_leaves_an_object_with_the_same_bytes_alone(version, tmp_path):
    js, path = tmp_path / "shared.js", tmp_path / "shared.hbc"
    js.write_text("function f() { return [1, 2]; } function g() { return {a: 1, b: 2}; }"
                  " print(JSON.stringify([f(), g()]));")
    subprocess.run([hermes_compiler(version), "-O", "-emit-binary", "-out", str(path), str(js)],
                   check=True, capture_output=True, timeout=60)
    proj = HermitProject.from_hbc(str(path))
    sites = proj.hbc.literal_sites()
    i = next(k for k, s in enumerate(sites) if not s.is_object)
    j = next(k for k, s in enumerate(sites) if s.is_object)
    assert proj.sites_sharing_buffer(i) == [j]
    first = proj.hbc.array_buffer_offset() + sites[i].buffer_idx + 1
    with pytest.raises(ValueError, match="buffer shared"):
        proj.apply_array_patch("array", first, (42).to_bytes(4, "little"), i)

    # The editor detaches instead.
    items = [(SLPTag.INTEGER, n.to_bytes(4, "little")) for n in (42, 2)]
    proj.apply_array_relocation(sites[i].function_index, sites[i].instruction_offset, False,
                                encode_slp_sequence(items), i, {0})
    out = tmp_path / "patched.hbc"
    proj.write_patched(str(out))
    r = subprocess.run([hermes_compiler(version), "-b", str(out)], capture_output=True, text=True, timeout=30)
    assert json.loads(r.stdout) == [[42, 2], {"a": 1, "b": 2}]
