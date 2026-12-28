<img width="1774" height="887" alt="Hermit Banner" src="https://github.com/user-attachments/assets/bf7fcdb8-6d7a-4aab-9f19-7ded6d76858e" />

# Hermit

**Hermes Reverse Engineering & Manipulation Interactive Toolkit.**

[![Mentioned in Awesome Reverse Engineering](https://awesome.re/mentioned-badge.svg)](https://github.com/morluto/awesome-reverse-engineering)

hermit inspects, decompiles and structurally patches Hermes bytecode (HBC), the
format React Native apps ship their JavaScript in. Open an `.hbc` file, browse
its functions, read the decompiled JavaScript, edit instructions, strings and
literals in an interactive editor, and write back a file that the Hermes VM
still loads and runs.

Unlike tools that only analyse bytecode, or that patch it in place without
changing sizes, hermit re-serializes the whole file. It can insert and delete
instructions, relocate jumps and exception handlers, rebuild the string and
literal tables, add new functions and recompute the SHA-1 footer. An unmodified
file round-trips byte for byte.

- [Features](#features)
- [Supported HBC versions](#supported-hbc-versions)
- [Install](#install)
- [Build from source](#build-from-source)
- [Getting an `.hbc` file](#getting-an-hbc-file)
- [Using the REPL](#using-the-repl)
- [Editing and patching](#editing-and-patching)
- [Python API](#python-api)
- [MCP server](#mcp-server)
- [Tests](#tests)
- [Project layout](#project-layout)
- [Limitations](#limitations)

## Features

- **Parser**: header, string table (UTF-16 and overflow entries included),
  function table (overflow headers and shared bytecode bodies included),
  literal buffers, exception handlers, debug info, function source table.
- **Disassembler** with per-version opcode tables (94, 95, 96, 98, 99).
- **Control-flow graph** with DOT export, call graph, string cross-references,
  Metro module recovery.
- **Decompiler** from the CFG to JavaScript that can be run: control flow,
  closures, generators, async functions, destructuring, spread and, on v98/v99,
  classes. Deterministic, no AI. Tested by running its output against the
  original on the Hermes VM. See [`doc/decompiler.md`](doc/decompiler.md).
- **Structural patcher**: edit a function body, change string and literal
  values, add a function. Branch relaxation, exception-handler relocation,
  overflow function headers, byte-identical round-trip.
- **Interactive REPL** (GDB style) with a full-screen bytecode editor.

## Supported HBC versions

| Version | Role |
|---|---|
| **96** | Primary target. What shipping React Native apps use: RN 0.73 to 0.83, and RN 0.84+ with Hermes V1 disabled. |
| 94, 95 | Validated. The format is identical to 96, only the opcode tables differ. |
| **98** | Static Hermes (Hermes V1), the default from RN 0.84. A separate wire format (12-byte function headers, object shape table, renumbered opcodes); parsed, round-tripped and patched like 96. |
| 99 | Static Hermes, a small delta over 98. No React Native stable release emits it by default. |

Per-version differences are handled by a `FormatVersion` module selected at
runtime (like the opcode tables), not by inline version branches. Format notes
are in [`doc/hbc-format/`](doc/hbc-format/).

## Install

The quickest way, on macOS or Linux, any architecture:

```bash
pipx install hermit-hbc        # isolated; recommended
# or:  pip install hermit-hbc
hermit app.hbc
```

This pulls the compiled engine (`libhbc`) as a dependency. To use just the
native bindings, without the REPL:

```bash
pip install libhbc
python -c "import _libhbc; print(_libhbc.HBCFile)"
```

**Homebrew** (macOS, Linuxbrew):

```bash
brew install xV4L3x/tap/hermit
# or: brew tap xV4L3x/tap && brew install hermit
# with the MCP server (heavier - pulls the mcp SDK): brew install xV4L3x/tap/hermit-mcp
```

**Debian / Ubuntu** — download `hermit_<version>_<arch>.deb` from a
[release](https://github.com/xV4L3x/hermit/releases) and:

```bash
sudo apt install ./hermit_0.5.0_amd64.deb
```

For the MCP server through a package other than PyPI, use the `hermit-mcp`
variant: `hermit-mcp_<version>_<arch>.deb` or the `hermit-mcp-<version>-<platform>.tar.gz`
archive. It installs the same `hermit` command with the server built in.

**No package manager** — each release also has a self-contained
`hermit-<version>-<platform>.tar.gz` for macOS and Linux (arm64 and x86_64),
needing no Python or compiler:

```bash
tar -xzf hermit-0.5.0-macos-arm64.tar.gz
./hermit-0.5.0-macos-arm64/hermit --version
```

The macOS archive is not signed; clear the quarantine flag once with
`xattr -dr com.apple.quarantine hermit-0.5.0-macos-arm64`. The Linux archive and
`.deb` need glibc 2.35 or newer. The `cfg` command needs `graph-easy` installed
(any install method). Releases are produced by `.github/workflows/release.yml`
and `.github/workflows/wheels.yml` on a `v*` tag.

## Build from source

### Requirements

- CMake 3.20 or newer and a C++20 compiler (Clang or GCC).
- Python 3.10+ with development headers (needed by pybind11).
- Network access on the first configure: pybind11 and Catch2 are fetched with
  CMake `FetchContent` unless they are already installed.
- Optional: [`graph-easy`](https://metacpan.org/pod/Graph::Easy) for the `cfg`
  command (`cpanm Graph::Easy`), `less` as its pager.

### Compile

Run everything from this directory (the one containing `CMakeLists.txt`):

```bash
cmake -B build
cmake --build build -j
```

This builds the `libhbc` static library, the Python module `_libhbc` (in
`build/bindings/`) and the unit tests. The REPL only needs the Python module:

```bash
cmake --build build --target _libhbc
```

The tests can be left out of a build, for example for a release:

```bash
cmake -B build -DHERMIT_BUILD_TESTS=OFF
```

The build is optimised unless `-DCMAKE_BUILD_TYPE=Debug` is given.

Rebuild with the same command after every change to `core/` or `bindings/`.

> **macOS:** if linking fails with an error about a malformed SDK, point the
> build at a complete SDK, for example
> `SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk cmake --build build`.

### Python environment

```bash
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
```

The module `_libhbc` is not installed into the virtualenv. Add its build
directory to `PYTHONPATH` whenever you run hermit:

```bash
export PYTHONPATH=$PWD/build/bindings:$PYTHONPATH
```

## Getting an `.hbc` file

A React Native app ships its bundle as a plain file:

| Platform | Location inside the package |
|---|---|
| Android (`.apk`, a zip) | `assets/index.android.bundle` |
| iOS (`.ipa`, a zip) | `Payload/<App>.app/main.jsbundle` |

If the file starts with the bytes `C6 1F BC 03 C1 03 19 1F`, it is Hermes
bytecode. The REPL only opens files with the `.hbc` extension, so rename it:

```bash
unzip -p app.apk assets/index.android.bundle > app.hbc
xxd app.hbc | head -1      # c61f bc03 c103 191f ...
```

Only analyse apps you are allowed to study, for example your own, or
open-source apps for research.

### Building test bundles from source

To get small, controlled inputs, compile JavaScript or TypeScript with a Hermes
compiler that emits HBC 96 (for example `hermesc` from `react-native` 0.73 to
0.83, under `node_modules/react-native/sdks/hermesc/`):

```bash
hermes -emit-binary -g0 -out hello.hbc hello.js     # -g0: no debug info
```

The `seeder/` package automates this for the sample programs in
`seeder/samples/` and writes the results to `seeder/corpus/`:

```bash
.venv/bin/python -m seeder.compile                       # all samples
.venv/bin/python -m seeder.compile --g0 seeder/samples/loop_sum.js
.venv/bin/python -m seeder.compile --debug seeder/samples/greeting.js
```

`--g0` writes `<name>_g0.hbc` without debug info, `--debug` writes
`<name>_g.hbc` with full debug info. `.ts` samples need `tsc` on your `PATH`;
the compiler is taken from `--hermes` (default `hermes`). `seeder/build-real-bundle.sh`
builds a real open-source React Native app into an `.hbc`.

## Using the REPL

```bash
export PYTHONPATH=$PWD/build/bindings:$PYTHONPATH
.venv/bin/python -m cli.main app.hbc
```

Without a file argument the REPL starts empty; use `open <file.hbc>`. The
prompt shows the HBC version and the file name, with a `+` when there are
unsaved changes: `[hbc v96 | app+] >`. History is kept in `~/.hermit_history`
and commands are tab-completed.

```
> info
> strings --identifiers filter:fetch
> functions
> disasm func:12
> decompile func:isPremium
> xrefs string:"api.example.com"
> edit func:isPremium
> patch patched.hbc
```

Functions are addressed by index or name (`func:12`, `func:isPremium`), strings
by index or value (`string:42`, `string:"hello"`), literal sites by index
(`array:7`).

| Command | What it does |
|---|---|
| `open [--permissive] <file.hbc>` | Opens a file. A string entry whose byte range leaves the string storage is rejected; `--permissive` (also `python -m cli.main --permissive <file>`) opens such a malformed file read-only and `info strings` / `strings` report each bad entry (inside file / outside file / bad overflow index). |
| `info [sections\|strings\|functions\|all]` | Header summary (version, sizes, counts, global function, source hash); `sections` lists every file section with start/end/size/alignment, `strings` breaks the string table down by kind, encoding and overflow, `functions` counts small/overflow headers, flags and shared bodies. |
| `strings [--identifiers\|--strings] [filter:<text>]` | String table with kinds. |
| `arrays [--arrays\|--objects] [filter:<text>] [func:<N\|name>]` | Array and object literal sites, decoded. |
| `functions [--module=<id>]` | All functions with parameters, registers and flags. Every function of a Metro module (its factory and every function nested in it) is tagged `# module N`, the factory `# module N entry`. `--module` lists only the functions of one module. |
| `modules [module:<id>]` | Metro modules (`__d(factory, id, dependencyMap)` in the global function): factory, number of functions the module implements, entry points (`__r`), dependencies. `module:<id>` details one module, with each dependencyMap entry resolved to its module. |
| `disasm func:<N\|name>` | Disassembly with source lines. `s` toggles the debug source table. |
| `disasm module:<id>` | Disassembly of every function of a Metro module in sequence (factory first, then the nested functions by index), each under a `[N] name  # module X` header. `s` toggles the debug source tables. |
| `src [func:<N\|name>]` | Debug source table, for all functions or one. |
| `cfg func:<N\|name> [--compact=true\|false]` | Control-flow graph rendered with graph-easy. |
| `cfg module:<id> [--compact=true\|false]` | A Metro module and its direct dependencies as a graph (graph-easy); above 40 dependencies only the first 40 are drawn unless `--compact=false`. |
| `xrefs` | String cross-reference summary. |
| `xrefs string:<value\|N>` | Every instruction that uses a string. |
| `xrefs func:<N\|name> [--callees]` | Callers of a function (who creates or calls it); `--callees` for what it creates or calls. |
| `xrefs module:<id> [--callees]` | Modules that include a Metro module (with its position in their dependencyMap); `--callees` for the modules it includes. |
| `decompile func:<N\|name> [--nested] [--registers]` | Decompiled JavaScript. `--nested` writes inner functions in place and declares every variable, so the output can be run. `--registers` writes one line per instruction, by register, to know what to patch; the default writes values where they are used and names variables after them. |
| `decompile module:<id> [--registers]` | Decompiled JavaScript of every function of a Metro module in sequence, each under a `[N] name  # module X` header. |
| `decompile all [--output=<dir>] [--registers]` | Decompile every function to `.js` files. |
| `edit func:<N\|name\|new>` | Bytecode editor; `func:new` builds a new function. |
| `edit string:<idx\|value\|new>` | String editor; `string:new` adds a string. On an Identifier it renames the property at every site, or at one chosen site (`O` in the prompt). |
| `edit identifier:new` | Adds an Identifier (a property or global name for `GetById`/`PutById`/...). |
| `edit array:<N>` | Array and object literal editor. |
| `patch [file.hbc]` | Writes the edited image to a new file. |
| `help`, `exit` | Help and quit. |

Long listings open in a scrollable viewer: arrow keys, PgUp/PgDn, `g`/`G` for
top and bottom, `/` to search as you type, `Esc` to clear the search, `q` to
leave. `disasm` and `decompile` open it full screen, where the mouse wheel scrolls too.

## Editing and patching

Edits happen in memory. `edit ...` opens a full-screen editor; confirming with
`Ctrl+X` then `Y` applies the change to the in-memory image after an integrity
check (the file is re-parsed and compared with what was expected). Nothing is
written to disk until `patch`, which never overwrites the original file.

**Instruction editor** (`edit func:`):

| Key | Action |
|---|---|
| Left / Right | Move between the mnemonic and the operands. |
| Up / Down, PgUp / PgDn | Move between instructions. |
| `Enter` | Edit the selected token. A mnemonic can become any opcode with the same operand signature; operands are validated against their type. |
| `o` / `O` | Insert an instruction below / above (opcode picker). For a jump, `Enter` on its address operand lets you choose the target. |
| `Ctrl+K` | Delete the current instruction. |
| `R` | Restore the current line. |
| `Ctrl+Z` / `Ctrl+R` | Undo / redo. |
| `Ctrl+X` | Save and exit (Y applies, N discards, Esc cancels). |

Same-size edits are spliced in place. Inserting or deleting instructions goes
through the structural serializer, which relaxes short jumps to long ones when
needed, remaps exception-handler ranges and rewrites every offset that moved.

**String editor** (`edit string:`): a one-line editor. Same-length values are
written in place; any other length appends the new bytes to the string storage
and re-points the entry, which also detaches strings that share storage.
`Ctrl+N` switches to adding a new string. Identifiers are read-only, because
they are tied to a hash table.

**Literal editor** (`edit array:`): select an element with Up and Down and press
`Enter` to retype it. `Ctrl+T` changes its type (including `null`, `true` and
`false`), `a` appends an element or key-value pair and `d` removes the last one.
The key of a new pair is `string:N` of an Identifier that is not already a key of
that object (`edit identifier:new` creates a new one).

**Shared bytecode.** Metro and Hermes store identical function bodies once, so
several functions can point to the same bytes. The editor warns about it and
asks whether to apply the edit to all of them; editing just one is not
supported.

A typical session patches an in-app check and runs the result with the Hermes VM
of the same version:

```
> edit func:isPremium        # change a LoadConstFalse into LoadConstTrue
> patch isPremium_patched.hbc
```
```bash
hermes isPremium_patched.hbc
```

## Python API

The REPL is a thin layer over the `_libhbc` module, which you can use directly.
[`doc/python-api.md`](doc/python-api.md) is the full method reference (analysis
entry points, return shapes, recipes); a type stub ships next to the built module
so editors autocomplete it.

```python
import _libhbc

f = _libhbc.HBCFile.open("app.hbc")
print(f.version(), len(f.functions()), "functions")

for fn in f.functions()[:5]:
    print(fn.index, fn.name, fn.bytecodeSizeInBytes)

print(f.decompile(3))                    # JavaScript for function 3
for ins in f.disasm(3):
    print(f"{ins.offset:#06x} {ins.mnemonic}")
cfg = f.cfg(3)                           # basic blocks and edges
```

Structural patching goes through `Module`: queue one kind of edit, serialize,
write.

```python
m = _libhbc.Module.from_hbcfile(f)
idx = m.add_string("hello from hermit")  # index of the new string
open("patched.hbc", "wb").write(m.serialize())
```

A `Module` accepts one kind of edit per `serialize()` (`set_function_body`,
`add_string`, `set_string_value`, `set_literal_value`, `resize_literal` or
`add_function`); for several edits, apply them one after the other, re-opening
the result each time.

## MCP server

`hermit_mcp/` provides a [Model Context Protocol](https://modelcontextprotocol.io)
server for reading and patching `.hbc` files. It supports function inspection,
disassembly, decompilation, Metro module, closure and call analysis, and
instruction, string, identifier and literal edits, on every supported HBC
version. The tools return JSON. The editing tools are off unless the server is
started with `--allow-edits`, and files are written only inside `--root`, never over
an existing one. Only open files you trust.

Build `_libhbc` and start the server over stdio:

```bash
.venv/bin/python -m hermit_mcp
```

For local HTTP, pass `--transport http` or set `HERMIT_MCP_TRANSPORT=http`.
From PyPI the server is an extra, `pipx install 'hermit-hbc[mcp]'`, started with
`hermit mcp` or `hermit-mcp`. Elsewhere it ships separately from the plain REPL:
the `hermit-mcp` release archive and Debian package, or
`brew install xV4L3x/tap/hermit-mcp`; the plain `hermit` archive/package/formula
leave the server out.

```json
{
  "mcpServers": {
    "hermit": {
      "command": "/path/to/hermit/.venv/bin/python",
      "args": ["-m", "hermit_mcp"],
      "env": { "PYTHONPATH": "/path/to/hermit" }
    }
  }
}
```

To edit, add `"--allow-edits", "--root", "/path/to/patched-output"` to `args`.

The server provides 24 read tools, 13 edit tools, three `hbc://` resources
and an `analyze_function` prompt. See [`doc/mcp.md`](doc/mcp.md) for client
configuration, tool parameters and write restrictions.

## Tests

```bash
ctest --test-dir build --output-on-failure   # C++ unit tests (Catch2)
.venv/bin/python -m pytest tests/            # integration tests
```

Most tests read files from `seeder/corpus/`, which is generated and not stored
in git. A test whose input is missing is skipped, so generate the corpus first
(see [Building test bundles from source](#building-test-bundles-from-source)).
Some tests also use real bundles under `seeder/real-apps/`.

Many tests patch a file and run it on the Hermes VM to check its output. They
need a `hermes` binary on your `PATH` (HBC 96), and for the multi-version tests
a binary per version: `$HERMES94` / `$HERMES95` / `$HERMES98` / `$HERMES99`, or
`~/.local/share/hermit/hermes/hermes{94,95,98,99}`. Tests whose VM is not
available are skipped. (HBC 98 and 99 are built from the Static Hermes `static_h` branch;
see [`doc/hbc-format/bytecode-versions.md`](doc/hbc-format/bytecode-versions.md).)

## Project layout

| Path | Content |
|---|---|
| `core/` | C++ library `libhbc`: parser, disassembler, CFG, analysis, decompiler, patcher. Public API in `core/include/hbc/hbc.h`. |
| `bindings/` | pybind11 module `_libhbc`. |
| `cli/` | Python REPL (`repl.py`), project state (`project.py`), output formatting, and the editors in `editor/`. |
| `packaging/` | Distribution: PyPI (`pyproject.toml` + `packaging/pypi/`), Homebrew formula, `nfpm` Debian config, PyInstaller `build-release.sh`. |
| `seeder/` | Corpus generation: samples compiled with the Hermes compiler. |
| `tests/` | Catch2 unit tests (`unit/`), pytest integration tests (`integration/`) and the decompiler fuzzer (`fuzz/`). |
| `doc/` | HBC format notes, the [decompiler](doc/decompiler.md), the [Python API](doc/python-api.md). |
| `hermit_mcp/` | MCP server: `serde.py`, `session.py`, `permissions.py`, `tools_read.py`, `tools_edit.py`, `server.py`. |

## Limitations

- Decompiled code keeps the registers of the VM as variables. What can't be turned
  into JavaScript is marked in the output; see the
  [known limits](doc/decompiler.md#known-limits).
- Object-literal *resize* on v94-96 rewrites inline operands; on v98 it appends a
  new object shape entry. Both are supported, but editing the *keys* of an
  existing shared shape is not.
- Functions containing `SwitchImm` or generator state (`SaveGenerator`) cannot
  be edited, and those opcodes cannot be inserted.
- Increasing the register count of a function with an exception handler is
  rejected: it crashes the Hermes runtime.
- So is increasing it on a function with a `Call`, `Construct`, `CallBuiltin`,
  `CallDirect` or `CallWithNewTarget` (or a `Long` form): they take their arguments
  from the top of the frame, and would read the wrong registers. Use registers the
  function already has.
- New strings are ASCII only. A string cannot grow from the small to the
  overflow format, and non-BMP characters cannot be written into UTF-16 strings.
- A new function has fixed metadata: one parameter (`this`), no name, strict
  mode, no exception handlers or debug info.
- Debug source locations are not re-encoded after a structural edit, so stack
  traces may show wrong lines. Compile with `-g0` to avoid that.

## Author

Valerio De Nicola. Released under the [MIT License](LICENSE).
