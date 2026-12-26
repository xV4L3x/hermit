"""Helpers shared by the integration tests: corpus loading, the `hermes` VM,
terminal key codes and headless drivers for the three editors."""

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest
from prompt_toolkit.input.defaults import create_pipe_input
from prompt_toolkit.output import DummyOutput

import _libhbc
from cli.editor import (
    EditorState, StringEditState, run_array_editor, run_editor, run_string_editor,
)
from cli.literals import decode_slp
from cli.project import HermitProject
from cli.repl import HermitREPL

CORPUS = Path(__file__).resolve().parents[2] / "seeder" / "corpus"

# Keys as a terminal sends them.
UP, DOWN, RIGHT, LEFT = "\x1b[A", "\x1b[B", "\x1b[C", "\x1b[D"
ENTER, ESC = "\r", "\x1b"
CC, CK, CN, CR, CT, CX, CZ = "\x03", "\x0b", "\x0e", "\x12", "\x14", "\x18", "\x1a"

# The Hermes VM (HBC 96) used to run patched files; None if not installed.
HERMES = shutil.which("hermes") or (
    "/usr/local/bin/hermes" if Path("/usr/local/bin/hermes").exists() else None
)

_ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")


def strip_ansi(s: str) -> str:
    return _ANSI_RE.sub("", s)


def corpus_path(name: str) -> Path:
    """`seeder/corpus/<name>`; skips the test if the corpus file isn't generated."""
    path = CORPUS / name
    if not path.exists():
        pytest.skip(f"missing corpus: {name} - regenerate it with `python -m seeder.compile`")
    return path


def load_project(name: str) -> HermitProject:
    return HermitProject.from_hbc(str(corpus_path(name)))


def open_corpus(name: str) -> "_libhbc.HBCFile":
    return _libhbc.HBCFile.open(str(corpus_path(name)), _libhbc.ValidationMode.Strict)


def open_repl(name: str) -> HermitREPL:
    r = HermitREPL()
    r._open_file(str(corpus_path(name)))
    return r


def hermes_compiler(version: int):
    """Path of the `hermes` of an HBC version, or None (see README.md)."""
    if version == 96:
        return shutil.which("hermes")
    env = os.environ.get(f"HERMES{version}")
    if env and Path(env).exists():
        return env
    p = Path.home() / ".local" / "share" / "hermit" / "hermes" / f"hermes{version}"
    return str(p) if p.exists() else None


def function_index(proj, name):
    return next(f.index for f in proj.hbc.functions() if f.name == name)


def string_index(proj, value):
    return list(proj.hbc.strings()).index(value)


def instruction_state(proj, func_idx) -> EditorState:
    """The state `edit func:<func_idx>` opens the editor with."""
    hbc = proj.hbc
    return EditorState(hbc.functions()[func_idx], hbc.disasm(func_idx), strings=hbc.strings(),
                       opcodes=_libhbc.opcode_table(hbc.version()), version=hbc.version())


def identifier_state(proj, idx) -> StringEditState:
    hbc = proj.hbc
    xrefs = [x for x in hbc.string_xrefs() if x.string_index == idx]
    return StringEditState(idx, hbc.strings(), hbc.string_kinds(), hbc.string_entries(),
                           xrefs, hbc.functions())


def site_values(proj, idx):
    """(site, values, keys or None) of `array:<idx>`, as `EditCommand._edit_array`
    decodes them: byte offsets are absolute in `proj.image_bytes`."""
    site = proj.hbc.literal_sites()[idx]
    image = proj.image_bytes
    if site.is_object:
        key_off = proj.hbc.obj_key_buffer_offset()
        val_off = proj.hbc.obj_value_buffer_offset()
        keys = decode_slp(image, key_off + site.key_buffer_idx, site.count)
        vals = decode_slp(image, val_off + site.buffer_idx, site.count)
        return site, vals, keys
    arr_off = proj.hbc.array_buffer_offset()
    vals = decode_slp(image, arr_off + site.buffer_idx, site.count)
    return site, vals, None


def run_hermes(path):
    """Runs a .hbc on the Hermes VM and returns the CompletedProcess."""
    return subprocess.run([HERMES, str(path)], capture_output=True, text=True, timeout=30)


def drive_instructions(state, keys):
    """Feeds `keys` (then Ctrl+C as a safety net) to the instruction editor."""
    with create_pipe_input() as inp:
        inp.send_text(keys + CC)
        run_editor(state.func, [], _input=inp, _output=DummyOutput(), _state=state)
    return state


def drive_strings(state, keys):
    with create_pipe_input() as inp:
        inp.send_text(keys + CC)
        run_string_editor(_state=state, _input=inp, _output=DummyOutput())
    return state


def drive_arrays(state, keys):
    with create_pipe_input() as inp:
        inp.send_text(keys + CC)
        run_array_editor(_state=state, _input=inp, _output=DummyOutput())
    return state
