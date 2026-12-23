"""Tag 6 of a literal buffer: a one-byte string index up to HBC v96, `undefined`
from v98 on. The edits go through `edit array:<N>` and run in the Hermes VM."""

import json
import subprocess

import pytest
from prompt_toolkit.input import create_pipe_input
from prompt_toolkit.output import DummyOutput

import _libhbc
import cli.editor
from cli import display
from cli.literals import SLPTag, decode_slp, encode_slp_sequence, tag6_is_undefined
from cli.project import HermitProject
from cli.repl import HermitREPL
from test_multiversion import VERSIONS
from testutil import CT, CX, DOWN, ENTER, LEFT, RIGHT, hermes_compiler

STATIC_HERMES = [p for p in VERSIONS if p.values[0] >= 98]

SOURCE = """
var o = {a: 1, u: undefined, s: "end", n: 5};
print(JSON.stringify([o.a, String(o.u), o.s, o.n, Object.keys(o)]));
"""


def _compile(version, tmp_path):
    js, out = tmp_path / "s.js", tmp_path / "s.hbc"
    js.write_text(SOURCE)
    subprocess.run([hermes_compiler(version), "-O", "-emit-binary", "-out", str(out), str(js)],
                   check=True, capture_output=True, timeout=60)
    return out


def _run(version, path):
    r = subprocess.run([hermes_compiler(version), "-b", str(path)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0, r.stderr
    return json.loads(r.stdout)


def _edit(version, tmp_path, monkeypatch, keys):
    """Runs `edit array:<the object>` with `keys` typed in, then the patched file."""
    path = _compile(version, tmp_path)
    assert _run(version, path) == [1, "undefined", "end", 5, ["a", "u", "s", "n"]]
    repl = HermitREPL()
    repl.project = HermitProject.from_hbc(str(path))
    site = next(i for i, s in enumerate(repl.project.hbc.literal_sites()) if s.is_object)
    real = cli.editor.run_array_editor

    def typed(*args, **kwargs):
        with create_pipe_input() as inp:
            inp.send_text(keys + CX + "y")
            return real(*args, **kwargs, _input=inp, _output=DummyOutput())

    monkeypatch.setattr(cli.editor, "run_array_editor", typed)
    repl._dispatch(f"edit array:{site}")
    assert repl.project.is_patched
    out = tmp_path / "patched.hbc"
    repl.project.write_patched(str(out))
    return _run(version, out)


@pytest.mark.parametrize("version", STATIC_HERMES)
def test_edit_after_undefined_same_size(version, tmp_path, monkeypatch):
    assert _edit(version, tmp_path, monkeypatch, DOWN * 3 + ENTER + "77" + ENTER) == \
        [1, "undefined", "end", 77, ["a", "u", "s", "n"]]


@pytest.mark.parametrize("version", STATIC_HERMES)
def test_undefined_becomes_true_and_the_rest_is_kept(version, tmp_path, monkeypatch):
    # The picker opens on Undefined, the 7th type; True is the 2nd.
    assert _edit(version, tmp_path, monkeypatch, DOWN + ENTER + CT + LEFT * 5 + ENTER + ENTER) == \
        [1, "true", "end", 5, ["a", "u", "s", "n"]]


@pytest.mark.parametrize("version", STATIC_HERMES)
def test_integer_becomes_undefined(version, tmp_path, monkeypatch):
    # From Integer, the 5th type, to Undefined, the 7th.
    assert _edit(version, tmp_path, monkeypatch, ENTER + CT + RIGHT * 2 + ENTER + ENTER) == \
        [None, "undefined", "end", 5, ["a", "u", "s", "n"]]


@pytest.mark.parametrize("version", STATIC_HERMES)
def test_listing_shows_undefined(version, tmp_path):
    f = _libhbc.HBCFile.open(str(_compile(version, tmp_path)))
    rows = display.arrays_to_ansi_rows(
        f.literal_sites(), f.array_buffer(), f.obj_key_buffer(), f.obj_value_buffer(),
        f.strings(), f.functions(), tag6_undefined=tag6_is_undefined(f))
    assert any("'u': undefined, 's': 'end', 'n': 5" in r for r in rows)


def test_tag6_by_version():
    raw = bytes([0x61, 0x71, 1, 0, 0, 0])
    items = decode_slp(raw, 0, 2, tag6_undefined=True)
    assert [(i.tag, i.value) for i in items] == [(SLPTag.UNDEFINED, None), (SLPTag.INTEGER, 1)]
    assert encode_slp_sequence([(SLPTag.UNDEFINED, b""), (SLPTag.INTEGER, raw[2:])]) == raw
    assert encode_slp_sequence([(SLPTag.UNDEFINED, b"")] * 20) == bytes([0x80 | 0x60, 20])
    assert decode_slp(bytes([0x61, 0x09]), 0, 1)[0][:2] == (SLPTag.BYTE_STRING, 9)
    assert [_libhbc.literal_tag6_is_undefined(v) for v in (94, 95, 96, 98, 99)] == \
        [False, False, False, True, True]


def test_the_picker_offers_what_the_version_can_write():
    old, new = (cli.editor.ArrayEditState(0, None, [], None, [], [], tag6_undefined=t).tag_order
                for t in (False, True))
    assert SLPTag.BYTE_STRING in old and SLPTag.UNDEFINED not in old
    assert SLPTag.UNDEFINED in new and SLPTag.BYTE_STRING not in new
