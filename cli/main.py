"""hermit CLI: python -m cli.main [--version] [file.hbc]

`hermit mcp` is handled before argparse, which would take `mcp` for the file."""

from __future__ import annotations

import argparse
import sys

from cli._version import __version__


def cmd_mcp(argv: list[str]) -> int:
    """Run the MCP server with its own argument parser."""
    try:
        from hermit_mcp.__main__ import main as mcp_main
    except ModuleNotFoundError as exc:
        if exc.name != "hermit_mcp":
            raise
        print("hermit: this installation does not include the MCP server", file=sys.stderr)
        return 1

    return mcp_main(argv)


def main(argv: list[str] | None = None) -> None:
    argv = list(sys.argv[1:]) if argv is None else list(argv)

    if argv and argv[0] == "mcp":
        raise SystemExit(cmd_mcp(argv[1:]))

    parser = argparse.ArgumentParser(
        prog="hermit",
        description="Hermes Reverse Engineering & Manipulation Interactive Toolkit.",
    )
    parser.add_argument("file", nargs="?", help="HBC file to open (.hbc)")
    parser.add_argument("--permissive", action="store_true",
                        help="open files with invalid string entries, read-only (malware analysis)")
    parser.add_argument("--version", action="version", version=f"hermit {__version__}")
    args = parser.parse_args(argv)

    from cli.repl import HermitREPL  # imported late: --version/--help don't need the C++ module
    HermitREPL().run(args.file, args.permissive)


if __name__ == "__main__":
    main()
