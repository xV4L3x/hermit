# hermit — Roadmap

Planned and in-progress features, grouped by area. This is a feature backlog, not a
schedule. Short IDs (e.g. `B30`) are stable internal tracking tags used by commit
messages and detailed notes.

Status legend: **[done]** shipped · **[wip]** partially implemented · **[planned]** not started.

## Recently shipped

- **[done]** Identifier strings: add and rename (`B3`) — delete still planned.
- **[done]** Closure variable names for outer scopes via `GetEnvironment` (`B19`).
- **[done]** BigInt table decoding (`B20`, RegExp table still planned).
- **[done]** Cross-references of strings used inside array/object literal buffers (`B28`).
- **[done]** Metro module reconstruction, steps 1–2: module recovery and
  module-aware analysis (`B30`, more steps planned).
- **[done]** Full English translation of code and output (`B7`).
- **[done]** `function_callers()` O(1) via a memoized whole-file reverse call
  index (`B42`) — first call builds it once, later calls are map lookups.
  `build_caller_index(progress)` pays that build up front with a progress
  callback; the REPL's `xrefs ... callers` shows a determinate bar during it.
- **[done]** Indexed/bulk analysis accessors (`B45`): `string_xrefs(string_index=N)`
  (memoized per-string lookup) and `function_modules()` (whole function-to-module
  map in one call).
- **[done]** Python API reference (`B44`): `doc/python-api.md` (methods, return
  shapes, recipes) and a generated `_libhbc.pyi` type stub (`bindings/genstub.py`),
  copied next to the built module for editor autocomplete.
- **[done]** Python API ergonomics (`B43`): `AbstractValue.func_index` /
  `ModuleExport.function_index` to get a function index without parsing repr, and
  `__repr__` on the bound analysis objects (CallSite, CallerSite, ResolvedCall,
  StringXRef, XRefSite, MetroModule, ModuleExport).

## Parser & format

- **[wip]** `B20` RegExp table contents (BigInt side done).
- **[planned]** `B16` interpret header fields left unparsed: native CommonJS, `segmentID`.
- **[planned]** `B17` multi-source-file debug info (`StringTableEntry` / `FileRegion`).
- **[planned]** `B18` determine the Scope Descriptor `flags` byte semantics.
- **[done]** `B27` HBC v98 support (Static Hermes / Hermes V1, default from RN
  0.84): parser, byte-identical round-trip and the structural patcher, dispatched
  through a per-version `FormatVersion` module. See
  [`doc/hbc-format/v98-format.md`](doc/hbc-format/v98-format.md).
- **[done]** `B50` HBC v99 support (Static Hermes, `static_h`): a small delta over
  v98 — a 36-byte overflow function header (`CacheNewObject` removed) and a
  renumbered 220-opcode table (`+NewTypedObjectWithBuffer`, `+ToUint32`,
  `-CacheNewObject`, `NewFastArray` arity 3). `FormatV99` subclasses `FormatV98`
  and overrides only `largeHeaderSize()`. Parser, disasm, decompiler,
  byte-identical round-trip and the full structural patcher validated on a real
  production v99 bundle and on the v99 VM. See
  [`doc/hbc-format/v99-format.md`](doc/hbc-format/v99-format.md).
- **[planned]** `B51` recognise `NewTypedObjectWithBuffer` (v99) as an
  object-literal producer, so the literal xref / resize paths resolve and edit its
  typed-object literals. Currently skipped (emitted only by Static Hermes typed
  classes, absent from the bundles observed).
- **[planned]** `B34` dump of additional sections (object shapes, regexp, cjs-modules).
- **[planned]** `B37` read legacy HBC versions (40–93).

## Decompiler

How it works, what it covers and its limits: [`doc/decompiler.md`](doc/decompiler.md).

- **[done]** `B48` general natural-loop reconstruction from CFG back-edges:
  `while`/`for`/`do-while` with the test on top or at the latch, plus
  `break`/`continue` and nesting. Previously only self-loops and top-test
  `while` were structured; the rest fell into `// unstructured region` with raw
  `/* Jmp* */`. Complementary to `B23`, which adds the `for (x in/of y)` sugar on
  top of this skeleton. The structurer works on the dominator tree and emits
  labeled, multi-level `break`/`continue` where needed; its output is run against
  the original in `tests/integration/decompiler`.
- **[done]** `B21` reconstruct structured `switch` from `SwitchImm`:
  `switch (d) { case K: ...; default: ... }` from the jump table, with grouped
  labels, JS fall-through, empty cases (`case K: break;`), a `default` body, and
  `break` to the follow block — or no follow block when every case returns.
  Dense integer switches (Hermes' `LowerSwitchIntoJumpTables`, ≥10 contiguous
  cases) are the only `SwitchImm` shape; sparse switches are `JStrictEqual`
  chains handled by the `if/else` path. v98/v99 `UIntSwitchImm` and
  `StringSwitchImm` are handled the same way. Remaining: the labels of
  `StringSwitchImm` are not in the string xrefs yet; and the discriminant as a full expression rather than
  a register name (`B40`).
- **[wip]** `B23` generators and the iteration protocol. Done: generator bodies
  reconstruct `function*` and `yield` from the `SaveGenerator`/`ResumeGenerator`
  skeleton and the synthetic `GeneratorResume` edges, dropping the
  `.return()/.throw()` completion scaffolding, and keep the value sent to
  `.next()` (`r = yield v`); a generator that runs code on `.return()` (`finally`)
  gets it as a flag, `[r, returning] = yield v`, instead of a `finally` block;
  `for (k in o)` from `GetPNameList`/`GetNextPName` (a loop whose header also merges registers falls back to an explicit key list).
  `for (x of o)` from
  `IteratorBegin`/`IteratorNext`/`IteratorClose`; array destructuring, and the
  loops that don't fit, spell out the iterator calls. Async functions:
  `async function` and `await`, with the functions Hermes makes of one put back
  together. On v98/v99 the state machine that generators and async functions are
  compiled to is undone first (`core/src/decompiler/step_generator.cpp`); one that
  isn't understood is written as the state machine it is.
  `yield*`, a loop in the bytecode, is recognised on every version.
  Remaining: `[a, b] = o` sugar, a `for-of` whose first turn the compiler moved out
  of the loop, and a tagged template in a `finally`: Hermes compiles the `finally`
  once per way out, and each copy written out gets a strings object of its own, where
  the source has one.
- **[done]** Runnable output: `decompile(f, nested=True)` and `decompile func:<N>
  --nested` write inner functions in place and declare registers and captured
  variables, so the result can be executed. Calls carry the right `this`
  (`o.m(a)`, `f.call(o, a)`), `CreateThis`/`Construct`/`SelectObject` become `new`.
  Closures keep their `name`, and arrows and methods refuse `new` as they did.
  `tests/integration/decompiler/test_language.py` runs one program per language
  construct; its `UNSUPPORTED` list is what is left to do.
- **[done]** Classes (v98/v99): `class A extends B`, `super(...)`, `super.x`, fields,
  static blocks and private names. The constructor is written in the class; methods and
  fields are defined on it afterwards, as the bytecode does. `super.x` outside a class
  body becomes `Reflect.get` / `Reflect.set`, and a private name a small class that
  adds, reads and tests it. Remaining: members in the class body.
- **[done]** `B24` object literal accessors, computed keys included
  (`PutOwnGetterSetterByVal`, `DefineOwnGetterSetterByVal`, `ToPropertyKey`), as
  `Object.defineProperty` calls that set only the accessor being defined. Own
  properties that can land on an accessor, or on an inherited one, are defined the
  same way instead of assigned. Remaining: the `{get [k]() {...}}` sugar.
- **[done]** Rest parameters: `copyRestArgs` becomes `...param_N`, and parameters
  from the first default value on get `= undefined`, so that `length` is kept.
- **[done]** Spread and object rest: `[x, ...a]`, `f(...a)`, `o.m(...a)`,
  `new C(...a)`, `{...o}` when the array or object is built in one basic block;
  otherwise `Reflect.apply` / `Reflect.construct` and explicit stores. Remaining:
  object rest is spelled out instead of `{a, ...rest} = o`.
- **[wip]** `B53` build a JavaScript AST instead of text, to clean the code up
  before it is printed. Today each instruction becomes a string and the structurer
  concatenates strings, so nothing can be simplified afterwards. The AST is built
  straight from the bytecode, not by parsing the emitted JS: that would lose the
  registers each instruction reads and writes and what can throw or have side
  effects. Steps:
  1. nodes and printer, with the output unchanged byte for byte (done, inner
     closures and captured variables included);
  2. pruning, with `--clean` until step 5: constants and copies moved to where
     they are used, dead stores removed, expressions with side effects joined
     (done);
  3. shapes: `else if`, object literals, short `switch`, `[a, b] = o`, `f(...a)` (done);
  4. names and declarations: `const status = order.status` instead of `r2`. A variable
     for each use of a register, `const` and `let`, names from the context (done).
  5. `--clean` as the default view, the current one with `--registers`.

  An expression is moved only when the order of getters, calls and exceptions
  provably stays the same (`tests/fuzz` checks it). The register-level view stays
  available for patching.
- **[planned]** `B54` disassembly and clean view side by side in an interactive editor,
  with a map from each line to the offsets and registers it comes from. Computed only
  there, so that decompiling costs nothing more.
- **[planned]** `B25` recognise and suppress the `ThrowIfHasRestrictedGlobalProperty`
  engine guard paired with `DeclareGlobalVar`.
- **[planned]** `B22` JS semantics for the WASM/asm.js opcodes (`0xC0`–`0xCD`).
- **[planned]** `B29` deeper, stable deterministic name recovery
  (inter-procedural / closure-aware).
- **[planned]** `B4` JavaScript-level editor: edit the decompiled JS and recompile,
  instead of editing raw bytecode.

## Patcher & assembler

- **[wip]** `B3` Identifier strings: delete (add and rename done).
- **[planned]** `B1` quick patching macro commands composing the insert / same-size /
  string-rebuild primitives into one-shot actions.
- **[planned]** `B2` removal of a whole function (reclaim + relocation).
- **[planned]** `B8` edit and add non-ASCII (UTF-16) string entries.
- **[planned]** `B9` promote a non-overflow string entry into the overflow table.
- **[planned]** `B10` literal edit on a function whose bytecode body is shared.
- **[planned]** `B11` insert/remove at an arbitrary position inside a literal
  (currently append-only).
- **[planned]** `B12` clone-on-edit of a shared bytecode body so siblings are unaffected.
- **[planned]** `B13` editable metadata for `add_function` (paramCount, etc.).
- **[planned]** `B5` array/object buffer promotion to the `*Long` opcodes
  (`bufferIdx` past 65535).
- **[planned]** `B38` route new string storage past the 8 MB / 23-bit offset limit.
- **[planned]** `B39` preserve isolated UTF-16 surrogates when editing strings.
- **[wip]** `B26` let `frameSize` grow in a function with calls. `Call`, `Construct`
  and the others that take their arguments from the top of the frame look for them
  relative to `frameSize`: with a larger one they read the wrong registers, and the
  function silently gives wrong results. Done: such an edit is refused. Remaining:
  move the registers of the arguments, so that it can be accepted.
- **[planned]** `B36` `create` / `inject-stub`: build an HBC from scratch or inject a stub.
- **[planned]** `B6` persist patches across sessions (currently in-memory only).

## Static analysis

- **[wip]** `B30` Metro module reconstruction, further steps: per-module split with
  dependencies (`extract` / `modules` / `deps`).
- **[planned]** `B40` track call return values inter-procedurally (e.g. Babel classes).
- **[planned]** `B41` recognise the namespace-import / `export *`
  (`_interopRequireWildcard`) interop pattern.
- **[planned]** `B35` dedicated inter-procedural call-graph export (graphviz/DOT).
- **[planned]** `B31` secrets scanner: auto-detect API keys/tokens in bytecode.
- **[planned]** `B33` diff between two bundles (compare two app versions).
- **[planned]** `B52` taint-analysis (source→sink) engine for security review on
  minified release bytecode — _design under study, scope may change._ A pure-Python
  subpackage `hermit/analysis/taint/` built only on existing `_libhbc` primitives
  (so it ships with `hermit-hbc`, needs no C++ rebuild, and is version-agnostic —
  runs on any version the parser accepts, v99 included), with two surfaces over one
  core: a Python API (`TaintEngine(hbc, cfg).run() -> list[TaintFlow]`) and a REPL
  `taint` command (`cli/commands/taint.py`, `source:`/`sink:`/`func:` filters,
  `--catalog`/`--min-confidence`/`--max-depth`, `--json|--sarif|--md` output).
  Interprocedural, best-effort, confidence-ranked (not sound/complete): seed from a
  catalog of sources, propagate intra-function via `value_flow` (following
  `AbstractValue.base()`), across closures via `env_accesses`/`env_slot_uses`, and
  across calls via the memoized caller index (`build_caller_index` +
  `resolved_calls`), with a depth cap, sanitizer clearing, and a confidence score
  that decays on unresolved calls / depth / dynamic names. Ships a default React
  Native catalog (TOML: deeplink/WebView-`onMessage`/network/storage sources;
  `eval`/`Function`, WebView nav, `NativeModules.*`, request-URL SSRF, SQL/file
  sinks; `encodeURIComponent`/allowlist sanitizers), user-overridable by `id`.
  Matching keys off resolved names (property/`require`/builtin names survive Hermes
  minification) via `resolved_calls`/`textified_callees`/`Operand.resolved_string`.
  Golden-flow fixtures compiled with the seeder (true/false positives); C++ side
  untouched for the MVP, with a possible C++ fast path only if profiling demands it.

## Integration & tooling

- **[wip]** `B14` MCP server + AI-assisted symbol renaming on top of the
  deterministic decompiler. Done: the MCP server (`hermit mcp`, shipped in 0.5.0) to
  read and patch `.hbc` files from an MCP client, see [`doc/mcp.md`](doc/mcp.md).
  Remaining: AI-assisted renaming of the symbols in the decompiled code
  (`rename_identifier` renames identifiers in the bytecode, one at a time).
- **[planned]** `B15` validation on real shipped apps as case studies.
- **[planned]** `B32` generate ready-to-use Frida instrumentation scripts.
- **[planned]** `B46` submit the formula to homebrew-core once the project clears
  notability, so `brew install hermit` works without the tap.
- **[planned]** `B47` hosted, GPG-signed apt repository (reprepro on GitHub Pages)
  for `apt update && apt install hermit` with automatic upgrades, instead of the
  per-release `.deb` download.
- **[planned]** `B49` pure-Python CFG/graph renderer to replace the external
  `graph-easy` (Perl) dependency. Lay the graph out with a Sugiyama engine (e.g.
  `grandalf`) or our own layered layout and draw the boxart ourselves, so every
  edge attaches at the target block's **entry** instruction and leaves from the
  source's branch (instruction-precise endpoints — `graph-easy` routes to nodes,
  not offsets, so arrowheads land on the wrong instruction row), self-loops and
  nested back-edges render correctly, and the Perl runtime dependency
  (`cpanm Graph::Easy`) is dropped. Enables in-REPL CFG navigation on top (see
  `cli/viewer.py`). **When this lands,
  delete the `graph-easy` workaround in `cli/cfg_dot.py` (`_flip_self_loop_arrows`
  and its helpers, `cfg_to_dot` if DOT export is not a standalone feature, and the
  `graph-easy` subprocess plumbing) — no dead code.**
