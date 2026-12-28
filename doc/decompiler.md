# The decompiler

hermit turns the bytecode of a function into JavaScript. The result is
deterministic. The default is the clean view, made to be read. The register view keeps
the registers of the VM (`r0`, `r1`, ...) as variables, one line per instruction, so
each line can be traced back to the instructions it comes from. The aim of both is that
**the output behaves like the bytecode**. Readability comes second.

- [Usage](#usage)
- [What is reconstructed](#what-is-reconstructed)
- [Reading the output](#reading-the-output)
- [How it works](#how-it-works)
- [Fidelity to the VM](#fidelity-to-the-vm)
- [Known limits](#known-limits)
- [How it is tested](#how-it-is-tested)
- [Adding a construct](#adding-a-construct)

## Usage

In the REPL:

```
decompile func:<N|name> [--nested] [--registers]
decompile module:<id> [--registers]
decompile all [--output=<dir>] [--registers]
```

In Python: `HBCFile.decompile(func_index, nested=False, clean=True)`. The
register view is `clean=False`, and `registers=true` in the MCP server.

| Mode | Inner functions | Variables | Use |
|---|---|---|---|
| default | named, not shown | captured variables not declared | reading one function |
| nested | written in place | everything declared | running the code, or reading a function with its closures |

The register view, in either mode, shows one line per instruction, which is what to read
when patching. It declares the registers only if nested. The clean view writes values in the
place where they are used, and leaves out the assignments that nothing reads any more:

```js
r3 = param_1;             // registers
param_0 = 3;
if (r3 > param_0) {

if (param_1 > 3) {        // clean

r5 = param_0.list;        // registers
r3 = g(param_0.a);
r3 = r5.push.call(r5, r3);

param_0.list.push(g(param_0.a));  // clean
```

Hermes uses the same register for values that have nothing to do with each other. The
clean view makes a variable of each: `r5`, then `r5_2`, `r5_3`, so the name still says
which register to look for when patching. Two assignments stay one variable if some
read can get either of them. `param_0` is only what the caller passed.

A variable whose value says what it is takes the name from there: `queue` for
`param_0.queue`, `user` for `getUser()`, `map` for `new Map()`, `error` for what a `catch`
gets, `key` in a `for-in`. If it is assigned more than once, all the assignments have to agree,
except for constants, new objects and `x = x + 1`. A second one is `queue_2`. A name is not
used if it is a parameter or a captured variable, or if the function or the ones inside it
mention something called that. The others keep the name of the register, and so does what comes from
minified properties of one letter.

It declares them too, nested or not: `const` for what is assigned once, `let` for the
rest, in the smallest block that has all the uses and at the first assignment if that is
a statement of the block. A variable that may keep its value from one turn of a
loop to the next is declared outside of the loop. Only a function that could not be put
in blocks has its registers in a `var` at the top.

Constants and copies also go into branches and loops, as long as nothing on the way assigns the
register, or the one it is a copy of. Whether an assignment is needed is decided on the
whole function. If its value does something, such as a call, that stays without
the assignment. A function that nothing uses is kept: it is code that would not be
seen anywhere else.

Any other expression goes into the statement that uses it if that is the only one to
read the register, is in the same block, and the order of what the code does stays the
same. Getters, calls, conversions that can call `valueOf`, exceptions, and reads of
variables that other functions can assign are never swapped, and what a `catch` reads
is there when the exception comes. Nothing moves past a `yield` or an `await`, into
code that may not run, or where the line would get much longer than 100 characters.
`(0, o.f)(x)` is a call of `o.f` without `this`.

Objects and arrays are written with what is put in them right after: `{a: 1, b: g()}`.
Only for instructions that define a property, or if the object already has it. A plain
assignment, as `o.a = 1` in the source, stays: it could call an inherited setter.

The clean view also writes `else if`, and tests without needless negations: `a !== b`
for `!(a === b)`, but `!(a < b)` stays, because `a >= b` is not the same with `NaN`. An
`if` with a negative test and an `else` has its branches swapped. Three or more tests
of one variable with `===` in a row become a `switch`: Hermes compiles a short one to
the same instructions as the `if`s. `[a, b] = o` and the spreads that the register view
spells out, as in `f(...a, ...b)`, are written as in the language.

Nested output can be run when it starts from the outermost function involved. A
function decompiled on its own still refers to the captured variables of the
functions around it (`f0_slot2` is slot 2 of the environment of function 0).

This source, compiled for HBC 99 with `-O`:

```js
async function ping(url) { try { return await send(url); } catch (e) { return null; } }
```

gives, in nested mode:

```js
const ping = async function(param_0) {
  try {
    // line 1
    return await send(param_0);
  } catch (caught) {
    // line 1
    return null;
  }
}
```

## What is reconstructed

On every supported version (94, 95, 96, 98, 99) unless noted.

| Construct | Written as |
|---|---|
| Branches and loops | `if`/`else`, `while`, `do`/`while`, labelled `break` and `continue` |
| `switch` with a jump table | `switch`, fall-through included; over integers, and over strings on v98/v99 |
| Exceptions | `try`/`catch`; a `finally` appears once per way out, as Hermes compiles it |
| `for (k in o)`, `for (x of o)` | the same loops |
| Array destructuring | the iterator calls, spelled out |
| Calls | `o.m(a)`, `f(a)`, or `f.call(o, a)` when `this` is something else |
| `new`, closures, arrows, methods | the same; closures keep their `name` and whether `new` accepts them |
| Default and rest parameters | `param_1 = undefined`, `...param_2`, so that `length` is right |
| Spread | `[x, ...a]`, `f(...a)`, `new C(...a)`, `{...o}` |
| Accessors and computed keys | `Object.defineProperty` |
| Generators | `function*`, `yield`, `yield*` |
| Async functions | `async function`, `await` |
| Classes (v98/v99) | `class A extends B`, `super(...)`, fields, static blocks, private names |
| Regular expressions, BigInt, `**` | the same |
| Tagged templates | the strings object, then the call of the tag with it |

Compilers for v94-v96 have no native classes: bundles for those versions contain
the functions that Babel makes of a class, and that is what hermit shows.

## Reading the output

- `param_N` is parameter N, `rN` a register, `fF_slotS` a captured variable: slot
  S of the environment of function F.
- In a Metro module the parameters are `global`, `require`, `importDefault`,
  `importAll`, `module`, `exports` and `dependencyMap`, and `module_N` is what
  `require` returns for module N. Without `--nested` these names, and paths such as
  `module_2.AppRegistry`, are written in place of the register that holds the
  value, unless the function may have changed that property after reading it. In
  nested mode they are comments (`r4 = require(dependencyMap[1]);  // module_2`)
  and the code uses the value that was read: reading the property again could give another
  value, or run a getter twice.
- A global that the bundle itself declares is read as `globalThis.name`:
  `const f = function...` alone does not make one, so code that calls `f` by name
  needs `globalThis.f = f` first. In nested mode any other global is written as
  `name`, which is an error if there is none, as in the original.
- `// line N` comes from the debug info, when there is any.
- `// func[N] name` after an inner function is its index, for `disasm func:<N>`.
- **A comment with an instruction in it, `/* JmpTrue ... */`, or `// unstructured
  region`, marks code that could not be turned into JavaScript.** That function
  is incomplete and must not be run. Read its disassembly instead.
- In a generator, `[r1, r2] = yield v` also takes whether the caller used
  `.return()`. It appears where the source had a `finally`, whose code runs then.
- Variables captured by a function made in a loop are new at each turn. They are
  declared with `let` in the body of the loop, also when they come from a function
  that the compiler inlined there (the `_loop` of Babel). If the code after the loop
  uses them, they are properties of an object instead (`f1_scope80.slot0`,
  `f1_scope80_last.slot0`). If there is no loop to put them in, a note says that they
  are shown as shared. **To run the output on a Hermes v98 or v99 VM, pass
  `-Xes6-block-scoping`**: without it Hermes makes one variable for the whole loop.
- `Symbol.for("uninitialized")` stands for what the VM keeps in a variable before
  its declaration runs, or in `this` before `super()`. The checks on it are the ones
  in the bytecode; those that can't fail are left out.
- A private name `#p` becomes a small class that adds, reads and tests the field:
  `r3.get(o)` is `o.#p`, `r3.has(o)` is `#p in o`, `new r3(o, v)` adds it.
- A class contains its constructor. Its methods and fields are defined on it by
  the lines that follow, as in the bytecode.

## How it works

1. **Control-flow graph** (`core/src/analysis`): basic blocks, with the edges to
   exception handlers.
2. **Generators and async functions of v98/v99**
   (`decompiler/step_generator.cpp`). Up to v96 the VM itself suspends a
   generator. Static Hermes compiles it to a plain state machine instead: a
   function called at each step, with a switch on a hidden variable. The
   decompiler follows that variable, whose values are constants, and connects each
   `yield` to the code that runs after it, which gives the graph an older version
   would have. `yield*`, a loop in the bytecode of every version, is then folded
   back into one instruction. If anything isn't understood, the function is left
   as it is.
3. **Values and environments** (`analysis/values.cpp`, `environments.cpp`): what
   each register holds, and which captured variable each access means. In v98 and v99
   the compiler can inline a call of a closure kept in a captured variable, and
   `GetClosureEnvironment` then takes the variables of that closure from the closure
   itself. The analysis records which closures are stored in each variable, and
   repeats the walk over the functions until nothing changes.
4. **Annotations** (`decompiler/local_facts.cpp`): facts about single
   instructions, such as "this call takes `this` from the object the method was
   read from", "this array is a spread argument", "this copy is not needed".
5. **Structuring** (`Structurer` in `decompiler/structurer.cpp`): the graph
   becomes nested statements, using its dominator tree.
6. **Emission** (`emitInstruction` in `decompiler/expression.cpp`): each instruction
   becomes a line with one or more statements.
7. **Printing** (`decompiler/ast.cpp`). The two steps before build a tree
   (`decompiler/ast.h`) in which every register read or written is a node, and every
   line keeps the offset of its instruction. The printer adds the parentheses and the
   indentation. With `--nested`, a function inside another one is part of the tree of
   the outer one, and a captured variable is a node that says which variable it is.
   Before printing, `decompiler/loop_scopes.cpp` finds where to declare the variables
   that are new at each turn of a loop. The clean view is one more pass over the
   tree of each function (`decompiler/cleanup.cpp`). It first gives a
   variable to each separate use of a register (`decompiler/split.cpp`), then moves the values, and follows
   every way through the function backwards (jumps, turns of a loop, and exceptions
   from any statement that can throw) to find the assignments that nothing reads. In
   sloppy functions that use `arguments` the parameters are not moved: in JavaScript
   the two are tied, in Hermes they are not. Last, `decompiler/join.cpp` puts the
   expressions together: `Evaluator` lists what a statement does in the order of the
   language, and a value moves only if it can change places with all that is in between. `decompiler/destructuring.cpp` does not look for the shape of the code: it
   runs it on symbols, once for each number of items, and compares what happens with what
   the language says. `decompiler/shapes.cpp` does the rest, and `decompiler/declare.cpp`
   finds where to declare each variable, and
   `decompiler/names.cpp` names them. The first and the step that splits the registers go
   through the code with the same visitor (`decompiler/walk.h`).

Differences between versions belong in the `FormatVersion` modules or in the
opcode tables, not in `if (version >= 98)` checks.

## Fidelity to the VM

The decompiled code follows what the VM does with the bytecode, with one
exception on v98. Two cases where
the VM and the language disagree:

- `super.x = v` that can't store does not always throw. The language wants a
  `TypeError`; Hermes ignores the store when `this` already has a read-only `x`
  or an accessor `x`, or is a primitive. The output does the same, which is why
  the condition written for it is long.
- On v98, a static field with the name of a static method is not made enumerable
  by the VM. The output defines it as enumerable, as the language says and v99
  does.

The text of some error messages also differs, since it depends on how a call is
written. The type of the error doesn't.

## Known limits

- **A call that never returns** (it always throws, or calls itself for ever) is
  not marked in the bytecode, and the code after it can belong to anything. Before a
  `catch` this is recognised. Elsewhere the function can stay unstructured.
- **A `for-of` whose first turn the compiler moved out of the loop** is spelled out
  with the iterator calls. The behaviour is the same.
- **A tagged template in a `finally`** gets one strings object per copy of the
  `finally`, where the source has a single one.
- **A closure replaced at each turn of a loop** (v98/v99): when its call was inlined
  in a function that can find the closure of another turn, its variables have no name
  there. `GetClosureEnvironment` stays in the output as a comment, and the variables
  read through it are written `envSlot_N`. The same goes for a variable that can hold
  closures made in different places.
- **`f.call(o, a)`** is how a call with an explicit `this` is written, even if `f`
  has a `call` property of its own.
- **A setter added to `Object.prototype` or `Array.prototype`**: the register view writes
  `r1.a = r2` for a property of an object literal, which would call it. The clean view
  writes the literal, except for what is added out of order.
- v98 and v99, a class with private methods in a `finally`: Hermes writes the block
  more than once, but makes the private name that marks the instances in only one of the
  copies. The others use a variable that has nothing, which the VM accepts and JavaScript
  does not: `Cannot read property 'has' of undefined`.
- Destructuring and object rest are spelled out rather than written as
  `[a, b] = o` and `{a, ...rest} = o`. The clean view writes the first one, if its
  targets are variables and it has no default values, no `...rest` and no pattern inside.
- Expressions are joined together, and object and array literals written as such, only
  in the clean view. Accessors and computed keys are defined after the literal.

`ROADMAP.md` lists what is planned about them.

## How it is tested

Comparing text can't show that a branch was lost, so the tests **run** the
decompiled code: each sample is compiled, decompiled, and both forms are run on
the Hermes VM of that version. Results, and the order of side effects, must match.

| Where | What |
|---|---|
| `tests/integration/decompiler/test_language.py` | one small program per construct of the language |
| `tests/integration/decompiler/test_decompiled_semantics.py` | the hard cases: iterators that throw, `return` out of loops, accessors that log, classes |
| `tests/fuzz/decompiler_fuzz.py` | random programs; not part of the pytest suite |
| `tests/unit/decompiler/test_cleanup.cpp` | the clean view, on small trees made by hand |

The tests that run code, and the fuzzer, do it with both views.

`UNSUPPORTED` in `test_language.py` lists what doesn't work yet. Those tests are
expected to fail, and one that starts to pass must be taken off the list.

A change that should not alter the output can be checked on real bundles, byte for
byte, with `tests/fuzz/decompiler_snapshot.py`: `save` before it, `check` after. It
compares the register view.

Run the fuzzer after any change to the decompiler, on seeds not used before:

```bash
.venv/bin/python tests/fuzz/decompiler_fuzz.py -n 500           # every version, random seed
.venv/bin/python tests/fuzz/decompiler_fuzz.py -v 99 --opt O --seed 7 --index 59   # one program
```

`WRONG` means a difference between the two runs. `not compared` counts the
programs that hermit itself marks as incomplete, and `original not runnable` those
that the VM can't run in the first place. `stack overflow` counts those where both
forms run out of stack: how much runs before that depends on the size of the frames,
and differs between `-O` and `-O0` of the original too. A `WRONG` program can also be a bug of
Hermes: check what Node does with the source before changing the decompiler.

## Adding a construct

1. Compile a small sample with `-O` and with `-O0`, on every version that has the
   construct, and read the disassembly: the shapes often differ.
2. Look up the instructions in the Hermes source for that version. The behaviour
   in the corner cases is in the interpreter, not in the name of the opcode.
3. Add the sample to `test_language.py`, then the hard cases to
   `test_decompiled_semantics.py`.
4. Teach the fuzzer to generate the construct, and run several seeds before
   committing.
5. Update the tables on this page and `ROADMAP.md`.
