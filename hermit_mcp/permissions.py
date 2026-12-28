"""Path checks for reading HBC files and writing patched copies.

Reads accept existing Hermes bytecode files anywhere, whatever their name. Writes must stay within the
configured root and never replace an existing file; without a root they are refused.
"""

from __future__ import annotations

import os
from pathlib import Path
from typing import Optional


MAGIC = bytes.fromhex("c61fbc03c103191f")  # how a Hermes bytecode file starts
WRITABLE = (".hbc", ".jsbundle", ".bundle")


class PermissionDenied(Exception):
    """The output path violates the write policy."""


def _resolve(path: str | os.PathLike[str]) -> Path:
    """Resolve a path, including symlinks and non-existent targets."""
    return Path(os.path.expanduser(str(path))).resolve()


class Permissions:
    """Path checks for one write root."""

    def __init__(self, root: str | None = None) -> None:
        self.set_root(root)

    @property
    def root(self) -> Optional[Path]:
        return self._root

    def set_root(self, root: str | None) -> None:
        self._root = _resolve(root) if root else None

    def check_read(self, path: str | os.PathLike[str]) -> Path:
        """Resolved path of an existing Hermes bytecode file. Checked before reading the
        rest of it: apps call theirs main.jsbundle or index.android.bundle."""
        p = _resolve(path)
        if not p.exists():
            raise FileNotFoundError(f"file not found: {p}")
        if not p.is_file():
            raise ValueError(f"not a regular file: {p}")
        with open(p, "rb") as fh:
            if fh.read(len(MAGIC)) != MAGIC:
                raise ValueError(f"not Hermes bytecode: {p} does not start with {MAGIC.hex(' ')}. "
                                 "A bundle that is plain JavaScript can be read as text")
        return p

    def check_write(self, out_path: str | os.PathLike[str]) -> Path:
        """Resolved output path: a new bytecode file under the root."""
        if self._root is None:
            raise PermissionDenied(
                "no write root is configured: start the server with --root or HERMIT_MCP_ROOT")
        out = _resolve(out_path)
        if not out.is_relative_to(self._root):
            raise PermissionDenied(
                f"write path {out} is outside the authorised root {self._root} "
                f"(set HERMIT_MCP_ROOT or --root to allow it)"
            )
        if out.suffix.lower() not in WRITABLE:
            raise ValueError(f"output extension {out.suffix!r} - expected one of {', '.join(WRITABLE)}")
        return out

    def write_new(self, out_path: str | os.PathLike[str], data: bytes) -> Path:
        """Create the output file; an existing file is refused, never replaced."""
        out = self.check_write(out_path)
        try:
            fh = open(out, "xb")  # exclusive creation: no check-then-write race
        except FileExistsError:
            raise PermissionDenied(
                f"{out} already exists and is never overwritten - choose another output path"
            ) from None
        try:
            with fh:
                fh.write(data)
        except OSError:
            out.unlink(missing_ok=True)  # do not leave a truncated file
            raise
        return out
