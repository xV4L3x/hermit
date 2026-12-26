# Changelog

The release workflow publishes the section of the version being released.

## Unreleased

- `hermit mcp`, an MCP server to read and patch `.hbc` files from an MCP client: an
  extra on PyPI (`hermit-hbc[mcp]`), and a separate `hermit-mcp` release archive,
  Debian package and Homebrew formula (the plain REPL ships without it). The editing
  tools need `--allow-edits`. See `doc/mcp.md`.

## 0.4.0

### Decompiler

- `decompile --nested` writes JavaScript that can be run: inner functions in place,
  variables declared, calls with the right `this`.
- Generators, async functions, `yield*`, `for-of`, destructuring, spread, rest
  parameters, getters and setters, tagged templates, `switch` and natural loops.
- Classes, private names and `super` on HBC 98 and 99.
- Many fixes to control flow, exception handlers and captured variables. The output
  is checked by running it against the original on the Hermes VM, on fixed samples
  and on random programs.
- Limits and conventions are described in `doc/decompiler.md`.

### Formats and analysis

- HBC 99 (Static Hermes) can be parsed, decompiled and patched.
- Debug info, Metro module exports and the call graph of HBC 98 and 99.
- Decompiling a whole bundle is about 5 times faster, but takes more memory (2.9 GB
  instead of 2.2 on a bundle with 150,000 functions).

### Build

- `cmake -B build` makes an optimised build by default.

### Upgrading

- To run decompiled code on a Hermes 98 or 99 VM, pass `-Xes6-block-scoping`.
