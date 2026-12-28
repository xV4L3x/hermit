# Changelog

The release workflow publishes the section of the version being released.

## Unreleased

### Decompiler

- **The output of `decompile` is new, in the REPL, in Python and in the MCP server.** Values are
  written where they are used (`param_0.list.push(g(1))` instead of a register for each
  step), and assignments that nothing in the function reads are left out. Calls, getters
  and exceptions stay in the same order. A register that Hermes uses for
  different things becomes a variable for each (`r5`, `r5_2`), declared with `const` or
  `let` where it is first needed, and named after its value when that says what it is:
  `const queue = param_0.queue`. It also writes `else if`, `switch`, object and
  array literals, `[a, b] = o` and `f(...a, ...b)`.
  The previous output, one line per instruction, is the one to read before patching:
  `decompile --registers`, `decompile(..., clean=False)` in Python and
  `registers=true` in the MCP server.
- HBC 94 to 96: an `else` was lost when the branch before it ended with an assignment to a variable
  whose name begins with `return`, `break` or `continue`, such as `returnCode`: the
  code of both branches ran. Such names come from the debug info.
- `decompile --nested` of a large bundle takes about half the time: for each function it
  went through the captured variables of all the others.
- `build_caller_index` takes almost 20% less time, and decompiling with `--registers` about
  15% less. The new default output takes about 10% more than the previous one did.
- A regular expression with the character U+0001 in it was written with a line break
  instead, which is not valid code.

### MCP server and REPL

- Files open whatever their extension, such as `main.jsbundle` and `index.android.bundle`: what
  counts is that they start as Hermes bytecode does. `write_hbc` also takes these two extensions.
- A tool refuses an argument that it does not have, and lists the ones it takes. It was
  ignored: `list_strings(contains=...)` gave every string, and `id=` instead of
  `hbc_id=` worked on the active file, editing tools included.
- `open_hbc` and the other tools return `hbc_id`, the name of the argument, instead of `id`. The
  resources too.

### Patcher

- An edit that needs more registers is refused in a function with a `Call`,
  `Construct`, `CallBuiltin`, `CallDirect` or `CallWithNewTarget`. These take their
  arguments from the top of the frame: the edit was accepted, and the calls then got
  the wrong arguments without any error.

## 0.5.0

### Decompiler

- HBC 98 and 99: functions with an inlined call of a closure kept in a captured
  variable are complete. `GetClosureEnvironment` was left as a comment, and the
  variables of that closure were written `envSlot_N` and never declared. The cases
  that still can't be named are marked as before: see `doc/decompiler.md`.
- HBC 98 and 99, `decompile --nested`: when the compiler inlined a function in several
  places, the closures of each copy use the variables of that copy. If there were
  variables of more than one scope, they could be those of another copy.
- HBC 98 and 99: captured variables have names in recursive functions that the
  compiler inlined in themselves.
- `decompile --nested`: variables of a loop turn that several cases of a `switch` use
  are declared before the `switch`. They were declared between it and its first case,
  which is a syntax error.
- `decompile --nested` no longer stops at 20,000 functions. In larger bundles the
  others were left out without notice.

### MCP server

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
