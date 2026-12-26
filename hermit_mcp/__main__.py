"""Command-line entry point for ``python -m hermit_mcp``.

The server is imported after parsing arguments, so help and version work
without its runtime dependencies.
"""

from __future__ import annotations

import argparse
import os
import sys

from cli._version import __version__


TRANSPORTS = ("stdio", "http", "sse")
# The names for which the SDK checks the Host and Origin headers (DNS rebinding).
LOCAL_HOSTS = ("127.0.0.1", "localhost", "::1")


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="hermit-mcp",
        description="MCP server exposing hermit's Hermes bytecode (HBC) "
                    "analysis and patching tools.",
    )
    parser.add_argument(
        "--version", action="version", version=f"hermit-mcp {__version__}",
    )
    parser.add_argument(
        "--transport",
        choices=TRANSPORTS,
        default=os.environ.get("HERMIT_MCP_TRANSPORT", "stdio"),
        help="transport to use (default: stdio, or $HERMIT_MCP_TRANSPORT). "
             "'http' runs streamable HTTP + SSE; 'sse' runs the legacy "
             "HTTP + SSE transport.",
    )
    parser.add_argument(
        "--root",
        default=os.environ.get("HERMIT_MCP_ROOT"),
        help="directory write_hbc may write to; without it (or $HERMIT_MCP_ROOT) "
             "nothing can be written.",
    )
    parser.add_argument(
        "--allow-edits", action="store_true",
        default=os.environ.get("HERMIT_MCP_ALLOW_EDITS", "").lower() in ("1", "true", "yes"),
        help="enable the editing tools (default: off, or $HERMIT_MCP_ALLOW_EDITS=1).",
    )
    parser.add_argument(
        "--host", default=os.environ.get("HERMIT_MCP_HOST", "127.0.0.1"),
        help="local HTTP address: 127.0.0.1 (default), localhost or ::1 "
             "(only with --transport http or sse).",
    )
    parser.add_argument(
        "--port", type=int,
        default=os.environ.get("HERMIT_MCP_PORT", "8765"),
        help="HTTP port (only with --transport http or sse, default 8765).",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)
    if args.transport not in TRANSPORTS:  # argparse does not check a default
        parser.error(f"unknown transport {args.transport!r} in HERMIT_MCP_TRANSPORT")
    if args.transport != "stdio" and args.host not in LOCAL_HOSTS:
        parser.error(f"host {args.host!r} refused: the server has no authentication and "
                     f"only listens on {', '.join(LOCAL_HOSTS)}")

    try:
        from hermit_mcp.server import run_server
    except ModuleNotFoundError as exc:
        if (exc.name or "").split(".")[0] != "mcp":
            raise
        print("hermit: the MCP server needs the `mcp` package - install it with "
              "`pip install 'hermit-hbc[mcp]'` (pipx: `pipx inject hermit-hbc mcp`)",
              file=sys.stderr)
        return 1

    try:
        run_server(
            transport=args.transport, root=args.root,
            host=args.host, port=args.port, allow_edits=args.allow_edits,
        )
    except KeyboardInterrupt:
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main())
