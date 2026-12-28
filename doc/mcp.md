# hermit MCP server

`hermit_mcp` provides a [Model Context Protocol](https://modelcontextprotocol.io)
server to inspect and edit Hermes bytecode (`.hbc`). It sits on the same
`_libhbc` bindings and `HermitProject` as the REPL, and returns JSON.

- [Installation](#installation)
- [Running the server](#running-the-server)
- [Client configuration](#client-configuration)
- [Session model](#session-model)
- [Tool catalogue](#tool-catalogue)
- [Resources](#resources)
- [Prompts](#prompts)
- [Security](#security)
- [Known limitations](#known-limitations)
- [Testing](#testing)

## Installation

The server is an extra of the `hermit-hbc` package:

```bash
pipx install 'hermit-hbc[mcp]'
hermit-mcp            # or: hermit mcp
```

Outside PyPI the server ships separately so the plain REPL stays small:

- the `hermit-mcp-<version>-<platform>` release archive (and the `hermit-mcp`
  Debian package) bundle the server; the plain `hermit` archive/package do not;
- `brew install xV4L3x/tap/hermit-mcp` installs it via Homebrew (the plain
  `hermit` formula leaves the server out).

### From a checkout

Build the `_libhbc` extension and install the Python dependencies, from the
repository root:

```bash
cmake -B build -DHERMIT_BUILD_TESTS=OFF
cmake --build build --target _libhbc -j
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
```

See [Build from source](../README.md#build-from-source) for the compiler and
pybind11 requirements. `requirements.txt` pins the `mcp` SDK to 1.30.0; the
server also runs on 2.2+. Avoid older releases: they have published
vulnerabilities.

The server looks for `_libhbc` in `$HERMIT_LIBHBC` (the directory of the compiled
module), then in `build/bindings/`, then on `sys.path`.

## Running the server

```bash
.venv/bin/python -m hermit_mcp   # from a checkout
hermit-mcp                       # installed package, same as `hermit mcp`
```

### Transport

The default is `stdio`. `--transport http` serves streamable HTTP at
`http://127.0.0.1:8765/mcp`, and `--transport sse` the legacy HTTP + SSE transport
at `/sse`.

### Command-line options

| Option | Default | Description |
|---|---|---|
| `--version` | | Print `hermit-mcp <version>` and exit. |
| `--transport {stdio,http,sse}` | `$HERMIT_MCP_TRANSPORT`, else `stdio` | `stdio`, streamable HTTP, or the legacy HTTP + SSE. |
| `--allow-edits` | off, or `$HERMIT_MCP_ALLOW_EDITS=1` | Enable the editing tools. |
| `--root ROOT` | `$HERMIT_MCP_ROOT`, else none | Directory `write_hbc` may write to. Without it nothing can be written. |
| `--host HOST` | `$HERMIT_MCP_HOST`, else `127.0.0.1` | Local HTTP address: `127.0.0.1`, `localhost` or `::1`; any other value is refused. |
| `--port PORT` | `$HERMIT_MCP_PORT`, else `8765` | HTTP port (only with `--transport http` or `sse`). |

An option takes precedence over its environment variable.

## Client configuration

The examples below run the server from a checkout. `PYTHONPATH` is the root of the
repository: clients start the server from another directory. With an installed
`hermit-hbc`, use `hermit-mcp` as the command, without `PYTHONPATH`. They enable the
editing tools: for analysis only, leave out `HERMIT_MCP_ALLOW_EDITS` and
`HERMIT_MCP_ROOT`, the directory where patched `.hbc` files may be written.

### OpenCode

In `opencode.json` (or `opencode.jsonc`), under the `mcp` key:

```json
{
  "$schema": "https://opencode.ai/config.json",
  "mcp": {
    "hermit": {
      "type": "local",
      "command": [
        "/absolute/path/to/hermit/.venv/bin/python",
        "-m",
        "hermit_mcp"
      ],
      "environment": {
        "PYTHONPATH": "/absolute/path/to/hermit",
        "HERMIT_MCP_ALLOW_EDITS": "1",
        "HERMIT_MCP_ROOT": "/absolute/path/to/patched-output"
      },
      "enabled": true
    }
  }
}
```

### Claude Desktop

In `claude_desktop_config.json`:

```json
{
  "mcpServers": {
    "hermit": {
      "command": "/absolute/path/to/hermit/.venv/bin/python",
      "args": ["-m", "hermit_mcp"],
      "env": {
        "PYTHONPATH": "/absolute/path/to/hermit",
        "HERMIT_MCP_ALLOW_EDITS": "1",
        "HERMIT_MCP_ROOT": "/absolute/path/to/patched-output"
      }
    }
  }
}
```

### HTTP client

For a server started with `--transport http`, in OpenCode:

```json
{
  "$schema": "https://opencode.ai/config.json",
  "mcp": {
    "hermit": {
      "type": "remote",
      "url": "http://127.0.0.1:8765/mcp",
      "enabled": true
    }
  }
}
```

## Session model

`open_hbc` gives each open file a short `hbc_id` (`hbc1`, `hbc2`, …) and makes it the
active one. An `hbc_id` argument can be:

- that id;
- an absolute or relative path to an open file;
- a file name, if only one open file has it;
- omitted, for the active file. Over HTTP it is required, because all the clients
  share one session: they see the same open files, edits included.

Opening the same path again re-selects it and keeps its in-memory edits. The server
works on the content read by `open_hbc`: later changes on disk are ignored until
`discard_edits`, or `close_hbc` and a new `open_hbc`. Tool calls, resource reads and
prompts run one at a time.

Functions, strings and literal sites are addressed with the REPL syntax, or
with a plain index/name:

| Argument | Accepted forms |
|---|---|
| `func` | `12`, `"func:12"`, `"func:isPremium"`, `"isPremium"` |
| `string` | `42`, `"string:42"`, `"string:api.example.com"`, `"api.example.com"` |
| `identifier` | as `string`; a name designates the Identifier even if a plain string has the same text |
| `site` (literal) | `7`, `"array:7"` (the `index` of `list_literal_sites`) |
| `module` | `3`, `"module:3"` (a Metro module id) |

An ambiguous name (several matches) is an error; use an index.

A failed call has `isError` set, with the reason as text. An argument that the tool does
not have is an error, and the reason lists the ones it takes.

Listings take `limit` and `offset` and report the `total`. A response over 200,000
characters is refused, with a request to narrow it: one function of a real bundle can
take tens of MB. The same limit applies to resources and prompts.

## Tool catalogue

There are 24 read tools and 13 editing tools. Each one declares whether it only reads
and whether it discards work (`readOnlyHint`, `destructiveHint`), so that a client can
ask before the others.

### Read-only tools (`hermit_mcp/tools_read.py`)

| Tool | Parameters (defaults) | Description |
|---|---|---|
| `open_hbc` | `path, permissive=False` | Open a Hermes bytecode file, whatever its extension (analysis + in-memory editing). Returns its `hbc_id`, path, name, version and header counts. Reopening the same file re-selects it and keeps its edits. `permissive=true` opens a file whose string table is malformed; every edit on it is refused. |
| `list_open_files` | | List the open files with `hbc_id`, path and a short summary; also reports the active id. |
| `close_hbc` | `hbc_id=None` | Close an open file (active by default). Unsaved in-memory edits are discarded. |
| `hbc_info` | `hbc_id=None` | Summary: header, number of Metro/CJS modules, number of source files and the first 20, debug-info header. |
| `section_map` | `hbc_id=None` | Every section with its absolute offset, size and alignment. |
| `verify_roundtrip` | `hbc_id=None` | Rebuild the current image through the structural serializer and compare it with the in-memory bytes; reports both SHA-1s. |
| `list_functions` | `hbc_id=None, filter=None, limit=100, offset=0, module=None` | Functions with parameters, registers and flags, paginated. `filter` is a case-insensitive substring of the name; `module` keeps the functions of one Metro module. `module_id` is set on every function that belongs to a module. |
| `get_function` | `func, hbc_id=None` | Full metadata of one function (index or name), exception handlers included. |
| `function_ir` | `func, hbc_id=None, limit=500, offset=0` | Current body of a function as an editable IR list, ready to be modified and sent back to `assemble_function`, which needs all of its instructions. |
| `list_strings` | `hbc_id=None, kind=None, filter=None, limit=100, offset=0` | String-table entries (value, kind, encoding), paginated. `kind` is `"string"` or `"identifier"`; `filter` is a case-insensitive substring of the value. |
| `get_string_xrefs` | `string, hbc_id=None, limit=500, offset=0` | Every instruction that references a string (index or exact value): also where a property or global with that name is read or written (`GetById`, `PutById`). Array and object literal elements are included: `kind` is `Operand`, `ArrayElement`, `ObjectKey` or `ObjectValue`. |
| `list_literal_sites` | `hbc_id=None, func=None, kind=None, filter=None, decode=True, limit=100, offset=0` | Array and object literal sites decoded from the SLP buffers. `kind` is `"array"` or `"object"`; `func` restricts to one function; `filter` is a case-insensitive substring of the elements. `index` is the `site` argument of the literal editing tools. |
| `disassemble` | `func, hbc_id=None, limit=500, offset=0` | Disassembly of a function (index or name). Table switches carry their targets and, for strings, the labels. |
| `decompile` | `func, nested=False, registers=False, limit=1500, offset=0, hbc_id=None` | JavaScript of one function, from the built-in [decompiler](decompiler.md). `nested=true` writes the inner functions in place and declares every variable, for code that can be run. `registers=true` writes one line per instruction, by register: read it before patching. `limit`/`offset` count lines. |
| `get_cfg` | `func, dot=False, with_instructions=False, hbc_id=None, limit=200, offset=0` | Control-flow graph: basic blocks and edges. `dot=true` also returns Graphviz DOT. |
| `get_call_graph` | `func=None, direction=None, hbc_id=None, limit=500, offset=0` | Call graph. With `func`, the edges around it (`direction`: `"callers"`, `"callees"` or `"both"`); without it, a whole-graph summary. |
| `get_resolved_calls` | `func, direction="callees", hbc_id=None, limit=500, offset=0` | Calls whose target the value analysis proves, through registers, closure variables and module exports, across modules. `direction` is `"callees"` or `"callers"`. The first `"callers"` request indexes the whole file, which can take tens of seconds on a large bundle. |
| `get_value_flow` | `func, hbc_id=None, limit=500, offset=0` | Values proven for the operands and the result of each instruction (globals, modules, closures, constants); `null` means not known. |
| `get_environments` | `func, hbc_id=None` | Closure environments: those the function creates (slots with variable name, proven value, loads and stores), the one it captures, and its own accesses. |
| `list_modules` | `hbc_id=None, limit=500, offset=0` | Metro modules (`__d` pattern) and native CJS modules; `limit`/`offset` apply to each list. |
| `get_module` | `module, hbc_id=None` | One Metro module: factory, functions, dependencies, exports and the modules that include it. |
| `decompile_module` | `module, nested=False, registers=False, limit=50, offset=0, hbc_id=None` | Decompiled JavaScript of the functions of a Metro module, paginated. `nested=true` returns its factory only, with every inner function in place. `registers=true` as in `decompile`. |
| `get_source_locations` | `func, hbc_id=None, limit=500, offset=0` | Debug source locations (address → line/column) of a function. |
| `opcode_table` | `version=None, hbc_id=None` | Complete opcode table for an HBC version (default: the active project's version, else 96). |

### Editing tools (`hermit_mcp/tools_edit.py`)

Available only with `--allow-edits`. Edits go through `HermitProject`, which re-parses and checks the image after each
one. They stay in memory until `write_hbc`.

| Tool | Parameters (defaults) | Description |
|---|---|---|
| `patch_instruction` | `func, offset, opcode, operands=None, hbc_id=None, edit_all=False` | Same-size, in-place re-encoding of one instruction. `offset` is the instruction's byte offset within the function (as reported by `disassemble`), `opcode` a number or mnemonic, `operands` the numeric operand values. The encoded length must equal the original. For shared bytecode, pass `edit_all=true`. |
| `set_string_value` | `string, value, hbc_id=None` | Change a string's value (any length); the new bytes are appended and the entry re-pointed, detaching strings that share storage. Identifiers are refused: use `rename_identifier`. |
| `add_string` | `value, hbc_id=None` | Append a new string (kind String, ASCII only). Returns its index, for a later `LoadConstString`. |
| `add_identifier` | `value, hbc_id=None` | Append a new Identifier (ASCII only): a property or global name for `GetById`/`PutById`/..., or the key of an object literal. Refused if it exists. Returns its index. |
| `rename_identifier` | `identifier, value, func=None, offset=None, hbc_id=None` | Rename an Identifier at every site that uses it, or only at the instruction `offset` of `func` (the new name is added, or reused if it exists). `warnings` reports a name that already exists and sites that use the text as a string value. |
| `set_literal_element` | `site, index, tag, value, hbc_id=None` | Change one element of an array/object literal site. `tag` is an SLP type (name or number: `Null`, `True`, `False`, `Number`, `LongString`, `ShortString`, `Integer`, `ByteString` up to HBC 96, `Undefined` from HBC 98); for string tags `value` is the string index. Type changes and shared buffers are handled by relocation. |
| `add_literal_element` | `site, tag="Integer", value="0", key_index=0, hbc_id=None` | Append one element (an object key-value pair for objects). `tag`/`value` describe the new value; for objects `key_index` is the string-table index of the new key, an Identifier that is not already a key of the object. |
| `remove_literal_element` | `site, hbc_id=None` | Remove the LAST element of a literal site (last key-value pair for objects). See [refused edits](#known-limitations). |
| `assemble_function` | `func, ir, frame_size=0, edit_all=False, hbc_id=None` | Replace a function's body with a new instruction list (insert/delete, jump relocation, branch relaxation, exception-handler relocation). `ir` entries are the objects from `function_ir`, or the tuple `[opcode, operand_values, jump_target, addr_operand_pos, orig_offset]`. For shared bytecode, pass `edit_all=true`. |
| `add_function` | `ir, frame_size=1, hbc_id=None` | Add a new function at the end of the function table. Fixed metadata: one parameter (`this`), strict mode, no name, no exception handler or debug info. |
| `diff_image` | `hbc_id=None` | Compare the in-memory image with the file on disk (unsaved edits, changed-byte count, SHA-1s). |
| `write_hbc` | `out_path, hbc_id=None` | Write the current in-memory image to `out_path` (a faithful copy if unedited). An existing file is never overwritten and the output must fall inside the authorised root. |
| `discard_edits` | `hbc_id=None` | Drop every in-memory edit and reload the file from disk. |

### `function_ir` ↔ `assemble_function`

`function_ir` returns each instruction as:

```
{index, opcode, mnemonic, operands, operand_values, jump_target, addr_operand_pos, orig_offset}
```

`operand_values` is what `assemble_function` reads; `operands` is the same data
with types and resolved strings. `jump_target` is the index (within the same list) of the target instruction, or
`null` when the operand is not a branch displacement. To rebuild a body, edit
this list and pass it (or the equivalent tuples
`[opcode, operand_values, jump_target, addr_operand_pos, orig_offset]`) to
`assemble_function`.

### Typical workflow

```text
open_hbc("/path/to/app.hbc")        -> hbc_id "hbc1"
list_functions(filter="isPremium")
decompile(func="func:isPremium")
patch_instruction(func=12, offset=0x1a, opcode="LoadConstTrue", operands=[0])
diff_image()
write_hbc("/writable/out/app_patched.hbc")
```

## Resources

Complete views of an open file, refused when it is too large (use the tools instead):

| URI | Content |
|---|---|
| `hbc://{hbc_id}/info` | The payload of `hbc_info`. |
| `hbc://{hbc_id}/functions` | The function table. |
| `hbc://{hbc_id}/strings` | The string table with kinds. |

`{hbc_id}` is the one returned by `open_hbc`, e.g. `hbc://hbc1/functions`.

## Prompts

`analyze_function` asks the model to explain a function from its metadata,
decompiled JavaScript and disassembly.

## Security

Only open files you trust, and use a disposable virtual machine or container for the
others. Names and strings of a file also reach the model: they may contain text
written to influence it.

Reads accept any existing file that starts as Hermes bytecode does. Only `write_hbc` touches the disk:

- it creates a new `.hbc`, `.jsbundle` or `.bundle` file, and refuses an existing path, open or not. A write
  that fails leaves no partial file;
- the file must be inside the write root, `--root` or `$HERMIT_MCP_ROOT`. Without one
  every write is refused.

The editing tools, `write_hbc` included, exist only with `--allow-edits`.

The HTTP transports have no authentication and are for local use: the server only
listens on `127.0.0.1`, `localhost` or `::1`, and rejects requests with a foreign
`Host` or `Origin` header. Any program of the machine can still reach the port.

## Known limitations

See also the [core limitations](../README.md#limitations).

- **Supported versions** are those of the core: HBC 94, 95, 96, 98 and 99.
- **Edits not supported on HBC 98+:** removing
  a pair of an object in a function that stores computed values by slot number, and
  renaming an identifier to an existing one when the file has `{__proto__: ...}`
  literals.
- **Computed values of an object** appear as `Null` placeholders; changing one has no
  effect at run time.
- **Long analyses block the server** for its other clients.
- **Shared bytecode.** Identical function bodies are stored once, so several
  functions can point at the same bytes. `assemble_function` and
  `patch_instruction` require `edit_all=true` to edit the whole group; editing
  just one is not supported.
- **`SwitchImm` and generator state are not editable.** Functions containing
  `SwitchImm` or `SaveGenerator` cannot be edited, and those opcodes cannot be
  inserted.
- **Register count + exception handler.** Increasing the register count of a
  function with an exception handler is rejected: it crashes the Hermes runtime.
- **Register count + calls.** It is also rejected on a function with a `Call`,
  `Construct`, `CallBuiltin`, `CallDirect` or `CallWithNewTarget` (or a `Long` form):
  they take their arguments from the top of the frame, and would read the wrong
  registers. Use registers the function already has.
- **New strings are ASCII only.** A string cannot grow from the small to the
  overflow format, and non-BMP characters cannot be written into UTF-16 strings.
- **New functions have fixed metadata:** one parameter (`this`), strict mode, no
  name, no exception handler or debug info.
- **Debug source locations are not re-encoded** after a structural edit, so stack
  traces may show wrong lines. Compile with `-g0` to avoid that.
- **Large bundles** can have tens of thousands of functions: use `limit`/`offset`
  rather than fetching everything. There is no `decompile all`, only one function
  (`decompile`) or one Metro module (`decompile_module`) at a time.

## Testing

The tests use `tests/fixtures/hello.hbc`, the generated corpus and the Hermes VMs
(see [Tests](../README.md#tests)); those whose input is missing are skipped:

```bash
.venv/bin/python -m pytest tests/integration/mcp/
```
