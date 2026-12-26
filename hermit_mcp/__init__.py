"""MCP server for HBC inspection and patching.

Not named ``mcp``, which is the SDK's package. Importing it only adds the local
``_libhbc`` build paths to ``sys.path``; the server is in ``hermit_mcp.server``.
"""

from __future__ import annotations

import os
import sys
from pathlib import Path

__all__ = ["ensure_libhbc_importable", "REPO_ROOT"]

REPO_ROOT = Path(__file__).resolve().parent.parent


def _candidate_dirs() -> list[Path]:
    out: list[Path] = []
    env = os.environ.get("HERMIT_LIBHBC")
    if env:
        out.append(Path(env).expanduser())
    out.append(REPO_ROOT / "build" / "bindings")
    return out


def ensure_libhbc_importable() -> None:
    """Put ``$HERMIT_LIBHBC``, ``build/bindings`` and the repository root on
    ``sys.path``, in that order."""
    dirs = [*_candidate_dirs(), REPO_ROOT]
    missing = [str(p) for p in dirs if p.is_dir() and str(p) not in sys.path]
    for sp in reversed(missing):  # each insert goes first
        sys.path.insert(0, sp)


ensure_libhbc_importable()
