"""Interactive full-screen editors: instructions (`edit func:`), strings
(`edit string:`) and array/object literals (`edit array:`).

Names are loaded on first use: importing `cli.editor.encoder` must not pull in
prompt_toolkit."""

from __future__ import annotations

import importlib

_LAZY_EXPORTS = {
    "assemble_committed_function": "cli.editor.encoder",
    "encode_committed_lines": "cli.editor.encoder",
    "ArrayEditState": "cli.editor.arrays",
    "_SLP_TAG_ORDER": "cli.editor.arrays",
    "run_array_editor": "cli.editor.arrays",
    "EditorState": "cli.editor.instructions",
    "new_function_seed_instrs": "cli.editor.instructions",
    "new_function_stub": "cli.editor.instructions",
    "run_editor": "cli.editor.instructions",
    "StringEditState": "cli.editor.strings",
    "_StrEditError": "cli.editor.strings",
    "encode_new_identifier": "cli.editor.strings",
    "encode_new_string": "cli.editor.strings",
    "encode_string_commit": "cli.editor.strings",
    "encode_string_new_value": "cli.editor.strings",
    "encode_string_relocation_commit": "cli.editor.strings",
    "encode_string_value": "cli.editor.strings",
    "run_string_editor": "cli.editor.strings",
}

__all__ = sorted(_LAZY_EXPORTS)


def __getattr__(name: str):
    module_name = _LAZY_EXPORTS.get(name)
    if module_name is None:
        raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
    value = getattr(importlib.import_module(module_name), name)
    globals()[name] = value
    return value


def __dir__() -> list:
    return sorted(set(globals()) | set(_LAZY_EXPORTS))
