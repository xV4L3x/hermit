#!/usr/bin/env python3
"""Differential fuzzer for the decompiler.

Generates random JS functions, compiles them, decompiles the bytecode and runs
both forms on the Hermes VM of that version: the results and the log of side
effects must be equal. The decompiled code is run in its two views, by register and
clean. Not part of the pytest suite.

    .venv/bin/python tests/fuzz/decompiler_fuzz.py                  # every version
    .venv/bin/python tests/fuzz/decompiler_fuzz.py -v 94 -n 2000 --seed 7
    .venv/bin/python tests/fuzz/decompiler_fuzz.py -v 94 --opt O0 --seed 7 --index 59

A program depends only on the seed and its index, so the last form reproduces
one failure and prints both sources. Exit status: 0 if all agree, 1 if some
differ, 2 if nothing could run.
"""

import argparse
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

try:
    import _libhbc
except ImportError:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "build" / "bindings"))
    import _libhbc

VERSIONS = [94, 95, 96, 98, 99]
OPTS = ["O", "O0"]
BATCH = 50      # programs per VM run
TIMEOUT = 20    # seconds per VM run
STACK_OVERFLOW = "Maximum call stack size exceeded"

# Shared by both forms. `tick` bounds every loop. Hermes words the error for a
# value that isn't iterable in two ways, so J makes them equal before cutting.
# The one for calling something that isn't a function depends on how the call is
# written: `new f(...a)`, Reflect.apply, Reflect.construct, f.call(o).
PRELUDE = r"""
var steps = 0, shared = 0;
function tick() { if (++steps > 25) throw new Error('fuel'); }
function same(s) {
  s = s.replace(/ \(native stack depth\)/g, '').replace(/Cannot convert (null|undefined) value to object|target is not an object/g, 'NOT-AN-OBJECT');
  return s.replace(/iterator method is not callable|Cannot read property 'call' of (undefined|null)|target is not (callable|constructible)|('[^']*'|\\*"[^"\\]*\\*"|[^\s"\\,]+|This function) (is not a (function|constructor)|cannot be used as a constructor\.?)/g, 'NOT-CALLABLE');
}
function J(v) {
  try {
    var s = JSON.stringify(v);
    return s === undefined ? same(String(v)).slice(0, 80) : same(s).slice(0, 300);
  } catch (e) { return 'cyc'; }
}
// Own properties: order, flags and accessors.
function shape(o) {
  return Reflect.ownKeys(o).map(function (k) {
    var d = Object.getOwnPropertyDescriptor(o, k);
    return String(k) + (d.enumerable ? 'e' : '') + (d.configurable ? 'c' : '') + (d.writable ? 'w' : '')
      + (d.get ? 'G' + d.get.length : '') + (d.set ? 'S' + d.set.length : '');
  }).join();
}
function P(a, b) { this.a = a; this.b = b; }
P.prototype.sum = function (c) { return J(this.a) + J(this.b) + J(c); };
var fn = function () {
  return J(Array.prototype.slice.call(arguments)) + (this === undefined || this === globalThis ? 'g' : J(this));
};
function Base(a, b) { this.x = a; this.n = arguments.length; this.t = new.target === undefined ? 'u' : new.target.name; }
Base.prototype = {
  constructor: Base, m: function (w) { return [J(this.x), J(w)]; },
  get g() { return 'Bg' + J(this.x); }, set s(v) { this.sv = J(v); }
};
Base.m = function (w) { return 'Bm' + J(w); };
// Logs what the engine calls. mode: 1 = return() throws, 2 = the third next()
// throws, 3 = no return().
function It(log, values, mode) {
  var it = {};
  it[Symbol.iterator] = function () {
    log.push('I');
    var i = 0, r = {next: function () {
      log.push('n');
      if (mode === 2 && i === 2) throw new Error('nx');
      return i < values.length ? {value: values[i++], done: false} : {value: 9, done: true};
    }};
    if (mode !== 3) r.return = function () { log.push('r'); if (mode === 1) throw new Error('rt'); return {}; };
    return r;
  };
  return it;
}
// Object whose reads are logged. mode: 1 = a getter throws, 2 = also an own
// "__proto__" and a hidden property, 3 = proxy.
var sym = Symbol('s');
function Src(log, v, mode) {
  var s = {z: v, get x() { log.push('gx'); return v; }, 3: 't', get y() {
    log.push('gy'); if (mode === 1) throw new Error('gy'); return 5; }};
  s[sym] = v;
  if (mode === 2) {
    Object.defineProperty(s, '__proto__', {value: {x: 'p'}, enumerable: true});
    Object.defineProperty(s, 'w', {value: 1});
  }
  return mode !== 3 ? s : new Proxy(s, {
    ownKeys: function (t) { log.push('ks'); return Reflect.ownKeys(t); },
    getOwnPropertyDescriptor: function (t, k) { log.push('d' + String(k)); return Reflect.getOwnPropertyDescriptor(t, k); },
    get: function (t, k) { log.push('g' + String(k)); return t[k]; }});
}
// A function with an `apply` and a `call` of its own, and one behind a getter.
function own(x, y) { return J([this && this.v, x, y, arguments.length]); }
own.apply = own.call = function () { return 'own apply'; };
function Box(log, v) {
  return {v: v, get m() { log.push('gm'); return own; }, get n() { log.push('gn'); }};
}
// The last log made, to see what ran when a function doesn't return it.
var lastLog;
function Log() { return lastLog = []; }
// Runs a generator to its end. mode: 1, 2 = .return() after that many steps,
// 3, 4 = .throw() after 1 or 2, 5 = .return() before it starts, 6 = twice.
function drive(g, mode) {
  var out = [], leave = {1: 1, 2: 2, 3: 1, 4: 2, 5: 0, 6: 1}[mode];
  for (var i = 0; i < 9; i++) {
    try {
      var how = i === leave || (mode === 6 && i === 2) ? (mode === 3 || mode === 4 ? 'throw' : 'return') : 'next';
      var x = g[how](how === 'throw' ? new Error('sent') : i);
      out.push(J(x.value) + (x.done ? '!' : ''));
      if (x.done && i > 2) break;
    } catch (e) { out.push('T' + same(String(e.message))); }
  }
  return out.join('~');
}
// Shows whether the strings are the same object each time (per place in the source:
// Hermes compiles big files in pieces, which don't share them).
function tag(s) {
  var again = tag.seen[s[0]] === s;
  tag.seen[s[0]] = s;
  return [s.join('|'), s.raw.join('|'), again].concat([].slice.call(arguments, 1)).join();
}
var named = {tick: 1, shape: 2, same: 3, JSON: 4, String: 5, named: 6, drive: 7, tick_2: 8};
function constructs(f) { try { Reflect.construct(Object, [], f); return true; } catch (e) { return false; } }
// What an async function does goes on after the program ends: its log is compared
// once more when nothing is left to run.
var pending;
function later(log, p) {
  if (pending.indexOf(log) < 0) pending.push(log);
  p.then(function (v) { log.push('done ' + J(v)); }, function (e) { log.push('failed ' + J(e && e.message || e)); });
}
function check(name, f) {
  var out;
  // One task per program: they must not affect each other.
  setTimeout(function () { tag.seen = {}; pending = []; out = results(f); }, 0);
  setTimeout(function () { print(name + ' ' + (out + pending.map(function (log) { return same(log.join()); }).join('&')).replace(/[\r\n]/g, ' ')); }, 0);
}
function results(f) {
  return [[0, 0], [1, 2], ['s', null], [[3, 4], {q: 1}]].map(function (a) {
    steps = 0;
    try {
      var r = f(a[0], a[1], 9);
      if (!r || !r.next) return String(r);
      var out = [drive(r, 0) + J(lastLog)];
      for (var mode = 1; mode < 7; mode++) { steps = 0; out.push(drive(f(a[0], a[1], 9), mode) + J(lastLog)); }
      return out.join('|') + J(Object.keys(r)) + J(f(1, 2).next());
    } catch (e) { return 'THROW ' + same(String(e.message)); }
  }).join(' ; ');
}
"""


NAMED = ["tick", "shape", "same", "JSON", "String", "named", "drive", "tick_2"]  # properties of `named`


class Generator:
    """One random function `t<index>(a, b)`, maybe a generator."""

    def __init__(self, seed, index, classes=False):
        self.classes = classes  # native classes: v98+
        self.rnd = random.Random(f"{seed}/{index}")
        self.index = index
        self.no_arguments = False  # in a class field or static block, where it is a syntax error
        self.count = 0  # suffix of the names declared so far
        self.in_generator = "yield" if self.rnd.random() < .25 else ""

    def function(self):
        star = "*" if self.in_generator else ""
        body = " ".join(self.statement(["a", "b", "c", "d"]) for _ in range(self.rnd.randint(2, 5)))
        return (f"function{star} t{self.index}(a, b) {{ var c = 1, d = 'q', log = Log(), o2 = {{k: 1, z: 2}}; "
                "var o = {v: 7, m: function (x, y) { return J([this.v, x, y, arguments.length]); }, "
                "get g() { log.push('get g'); return function (z) { return {get z() { log.push('z'); return z; }}; }; }}; "
                f"{body} return J([log, a, b, c, d]); }}")

    def expr(self, names, depth=0):
        rnd = self.rnd
        k = rnd.random()

        def sub():
            return self.expr(names, depth + 1)

        def args(most):
            return ", ".join(sub() for _ in range(rnd.randint(0, most)))

        if k < .35 or depth > 2:
            return rnd.choice(names)
        if k < .45:
            return str(rnd.randint(0, 9))
        if k < .50:
            return rnd.choice(["'x'", "'ab'", "null", "undefined", "true"])
        if k < .60:
            return f"({sub()} {rnd.choice(['+', '-', '*', '===', '<'])} {sub()})"
        if k < .605:
            return f"(({sub()}) ** {rnd.choice(['2', sub()])})"
        if k < .61:
            return "(1 / -0)"
        if k < .62:
            self.count += 1
            return f"tag`a{self.count}${{{sub()}}}\\n${{{sub()}}}`"
        if k < .625:
            return f"o.g({sub()}).z"
        if k < .66:
            return f"o.m({args(5)})"
        if k < .70:
            return f"fn({args(6)})"
        if k < .74:
            return f"new P({args(3)}).sum(({sub()}))"
        if k < .78:
            return f"J({{k: {sub()}, z: [1, {sub()}, 3], 'a-b': {sub()}, n: 5}})"
        if k < .81:
            return f"J([{sub()}, {sub()}])"
        if k < .84:
            return "o.v"
        if k < .87:
            return f"fn.call({sub()}, {sub()}, {sub()})"
        if k < .90:
            return f"('' + {sub()}).slice({rnd.randint(0, 2)}).concat({sub()}, '|')"
        if k < .93:
            return f"typeof {sub()}"
        if k < .97:
            return f"({sub()} ? {sub()} : {sub()})"
        if self.no_arguments:
            return "o.v"
        return f"(arguments.length + J(arguments[{rnd.randint(0, 3)}]))"

    def block(self, names, depth):
        return "{ " + " ".join(self.statement(names, depth + 1) for _ in range(self.rnd.randint(1, 3))) + " }"

    def target(self, names):
        """A variable to assign, for-in keys excluded."""
        return self.rnd.choice([n for n in names if n[0] != "k"])

    def statement(self, names, depth=0):
        rnd = self.rnd
        self.count += 1
        i = self.count
        if self.in_generator and rnd.random() < .3:
            if depth < 3 and rnd.random() < .35:
                return self.guarded_yield(names, depth, i)
            return f"{self.target(names)} = {self.suspend(names)};"
        if rnd.random() < .06:
            return self.read_then_change(names, i)
        if rnd.random() < .06:
            return self.same_name(i)
        if depth < 3 and rnd.random() < .08:
            return self.loop_scope(names, depth, i)
        if depth < 3 and rnd.random() < .05:
            return self.kept_closure(names, i)
        if self.classes and depth < 3 and rnd.random() < .12:
            return self.class_(names, depth, i)
        k = rnd.random()
        if depth > 3 or k < .2:
            return f"{self.target(names)} = {self.expr(names)};"
        if depth < 3 and k < .4:
            return self.iteration(names, depth)
        if depth < 3 and k < .46:
            return self.switch(names, depth)
        if depth < 3 and k < .54:
            return self.accessors(names, depth)
        if depth < 3 and k < .66:
            return self.spread(names)
        k = rnd.random()
        if k < .16:
            return f"log.push(J({self.expr(names)}));"
        if k < .31:
            other = f" else {self.block(names, depth)}" if rnd.random() < .5 else ""
            return f"if ({self.expr(names)}) {self.block(names, depth)}{other}"
        if k < .49:
            key = f"k{i}"
            source = rnd.choice(["{k: 1, z: 2, y: 3}", "[4, 5]", "null", "o2", rnd.choice(names)])
            leave = rnd.choice(["", f"if ({key} === 'z') break;", f"if ({key} === 'k') continue;"])
            return (f"for (var {key} in {source}) {{ tick(); log.push({key}); {leave} "
                    f"{self.block(names + [key], depth)} }}")
        if k < .58:
            n = f"i{i}"
            return (f"for (var {n} = 0; {n} < {rnd.randint(1, 3)}; {n}++) "
                    f"{{ tick(); {self.block(names + [n], depth)} }}")
        if k < .78:
            return self.closure(names, depth, i)
        if k < .87:
            return (f"try {{ {self.statement(names, depth + 2)} "
                    f"if ({self.expr(names)}) throw new Error({self.expr(names)}); "
                    f"{self.statement(names, depth + 2)} }} "
                    f"catch (e) {{ log.push(e.message); {self.statement(names, depth + 2)} }}")
        if k < .92:
            return f"delete o2.{rnd.choice('kzh')}; o2.w = {self.expr(names)}; log.push(J(o2));"
        if k < .96:
            return f"o2[{self.expr(names)}] = {self.expr(names)};"
        return "log.push(J(this === undefined), J(o.m(1)));"

    def same_name(self, i):
        """Properties called like a global: the clean view names the variables after them."""
        first, second = self.rnd.choices(NAMED, k=2)
        look = self.rnd.choice(["typeof {0}", "(() => typeof {0})()", "(() => {{ var z = named.{0}; return J([z, typeof {1}, z]); }})()"])
        return (f"var m{i} = named.{first}, n{i} = named.{second}; tick(); "
                f"log.push(m{i}, n{i}, {look.format(first, second)}, m{i}, n{i}, typeof {second});")

    def loop_scope(self, names, depth, i):
        """Functions made in a loop that keep variables of their own turn."""
        rnd = self.rnd
        k, v, w, made = f"k{i}", f"v{i}", f"w{i}", f"m{i}"
        inner = names + [k, v]
        loop = rnd.choice([f"for (let {k} = 0; {k} < {rnd.randint(1, 3)}; {k}++)", f"for (let {k} in {{a: 1, b: 2, c: 3}})",
                           f"for (const {k} of [1, 'z', 3])", f"for (var {k} = 0; {k} < 3; {k}++)"])
        makes = rnd.sample([f"{made}.push(() => {v});", f"{made}.push(() => [{k}, {self.expr(names)}]);",
                            f"{made}.push(() => {{ {v} = {self.expr(names)}; return {v}; }});",
                            f"{made}.push(function () {{ return () => [{v}, {k}]; }}());"], rnd.randint(1, 3))
        leave = rnd.choice(["", "", "break;", "continue;"])
        if leave:
            leave = f"if ({self.expr(inner)}) {leave}"
        keep = f"{{ let {w} = {self.expr(inner)}; {made}.push(() => {w}); }}" if rnd.random() < .4 else ""
        if rnd.random() < .3 and not self.in_generator:  # as Babel writes it
            loop = f"for (var {k} = 0; {k} < 3; {k}++)"
            last = f"if ({self.expr(inner)}) return 1;"
            body = (f"tick(); var {v} = {self.expr(names + [k])}; {' '.join(makes)} {keep} {last} log.push(J({v}));")
            text = f"var loop{i} = function ({k}) {{ {body} }}; {loop} {{ if (loop{i}({k})) break; }}"
        else:
            body = [f"tick(); let {v} = {self.expr(names + [k])};", *makes, keep, leave]
            if depth < 2:
                body.insert(rnd.randint(1, len(body)), self.statement(names + [v], depth + 2))
            text = f"{loop} {{ {' '.join(body)} }}"
        return f"var {made} = []; {text} log.push(J({made}.map(q => q()).map(q => typeof q === 'function' ? q() : q)));"

    def kept_closure(self, names, i):
        """A closure with variables of its own, kept in a variable and called by other
        functions. v98+ inlines those calls and takes the variables from the closure."""
        rnd = self.rnd
        g, n, m, other = f"g{i}", f"n{i}", f"m{i}", f"h{i}"
        make = (f"(function () {{ var {n} = {self.expr(names)}, {m} = 0; return function () {{ {m}++; "
                f"{rnd.choice(['', f'{n} = [{n}, {m}];', f'{rnd.choice(names[:4])} = {m};'])} return [{n}, {m}]; }}; }})()")
        call = f"log.push(J({g}()));"
        users = [f"function () {{ return {g}(); }}", f"function () {{ {call} return {g}()[1]; }}",
                 f"function () {{ return function () {{ return {g}(); }}; }}"]
        copy = ""
        if rnd.random() < .3:  # the same closure in a second variable
            copy = f"var {other} = {g};"
            users.append(f"function () {{ return {other}(); }}")
        body = f"{copy} us{i}.push({', '.join(rnd.sample(users, rnd.randint(1, 3)))});"
        if rnd.random() < .3:
            kind = rnd.choice(["let", "var"])
            text = f"for (var j{i} = 0; j{i} < 2; j{i}++) {{ tick(); {kind} {g} = {make}; {body} }}"
        else:
            text = f"var {g} = {make}; {body}"
        return (f"var us{i} = []; {text} log.push(J(us{i}.concat(us{i}).map(q => q())"
                ".map(q => typeof q === 'function' ? q() : q)));")

    def read_then_change(self, names, i):
        """A global or a property used after having been read and then replaced."""
        rnd = self.rnd
        place = rnd.choice(["globalThis.shared", "shared", "o2.q", "globalThis.shared"])
        old, new = self.expr(names), self.expr(names)
        if rnd.random() < .4:
            return (f"{place} = function (x) {{ return [{old}, x]; }}; var q{i} = {place}; {place} = function () {{ return {new}; }}; "
                    f"log.push(J(q{i}({place}(1)))); {place} = 0;")
        return f"{place} = {old}; var q{i} = {place}; {place} = {new}; log.push(J([q{i}, {place}])); {place} = q{i};"

    def closure(self, names, depth, i):
        rnd = self.rnd
        outer, self.in_generator = self.in_generator, ""
        params = [f"p{i}", f"q{i}"]
        declared = rnd.choice(["p{0}, q{0}"] * 3 + ["p{0}, ...q{0}", "...p{0}", "p{0}, q{0} = 7", "p{0} = tick(), q{0}",
                                                    "p{0} = 3, ...q{0}"]).format(i)
        if f"q{i}" not in declared:
            params.pop()
        generator = rnd.choice(["yield", "await", "", "", "", ""])
        self.in_generator = generator
        body = " ".join(self.statement(names + params, depth + 2) for _ in range(rnd.randint(1, 2)))
        if generator:
            body += f" {self.target(names)} = {self.suspend(names + params)}; " + self.statement(names + params, 4)
        rest = f"({declared}) {{ tick(); {body} return {self.expr(names + params)}; }}"
        self.in_generator = outer
        if generator == "await":
            call = " ".join(f"later(log, f{i}({self.expr(names)}));" for _ in range(rnd.randint(1, 2)))
            if rnd.random() < .3:
                return f"var {{ m{i}: f{i} }} = {{ async m{i}{rest} }}; {call}"
            return (f"async function f{i}{rest} " if depth == 0 else f"var f{i} = async function{rest}; ") + call
        if generator:
            call = rnd.choice([
                f"log.push(drive(f{i}({self.expr(names)}, {self.expr(names)}), {rnd.randint(0, 6)}));",
                f"for (var y{i} of f{i}({self.expr(names)})) {{ tick(); log.push(J(y{i})); if ({self.expr(names)}) break; }}"])
            return (f"function* f{i}{rest} " if depth == 0 else f"var f{i} = function*{rest}; ") + call
        call = rnd.choice([
            f"log.push(J(f{i}({self.expr(names)}, {self.expr(names)})));",
            f"o2 = {{h: f{i}}}; log.push(J(o2.h({self.expr(names)})));",
            f"log.push(J([1, 2].map(f{i})));",
            f"log.push(f{i}.name, constructs(f{i}));",
            f"log.push(J(f{i}(1)), J(f{i}(2, 3)));",
            f"log.push(f{i}.length, J(f{i}()), J(f{i}(undefined, 1, 2, 3)));"])
        form = rnd.random()
        if form < .2:
            return f"var f{i} = {rest.replace(') {', ') => {', 1)}; {call}"
        if form < .3:
            return f"var {{ m{i}: f{i} }} = {{ m{i}{rest} }}; {call}"
        return (f"function f{i}{rest} " if depth == 0 else f"var f{i} = function{rest}; ") + call

    def class_(self, names, depth, i):
        """A class, maybe derived, and some uses of it."""
        rnd = self.rnd
        outer, self.in_generator = self.in_generator, ""
        c, v = f"C{i}", f"n{i}"
        base = rnd.choice(["", "", "P", "P", "Base", "Base", "Base", "Array", "Error", "null", rnd.choice(names),
                           "(log.push('h'), Base)"])
        private = [f"#{p}" for p in "pq" if rnd.random() < .45]
        method = rnd.random() < .3
        used = names + ["this.x"]

        def value(inside=True):
            k = rnd.random()
            if inside and private and k < .3:
                return f"this.{rnd.choice(private)}"
            if inside and method and k < .4:
                return f"this.#m({self.expr(names)})"
            if inside and base and k < .6:
                return rnd.choice([f"super.m({self.expr(names)})", "super.x", "super.g", f"super[{self.expr(names)}]",
                                   "(() => super.g)()"])
            return self.expr(used if inside else names)

        def body():
            out = []
            for _ in range(rnd.randint(1, 2)):
                k = rnd.random()
                if private and k < .3:
                    p = rnd.choice(private)
                    out.append(rnd.choice([f"this.{p} = {value()};", f"this.{p} += {value()};",
                                           f"log.push({p} in o, {p} in this);", f"log.push(J(o.{p}));",
                                           f"o.{p} = {value()};"]))
                elif base and k < .4:
                    out.append(rnd.choice([f"super.x = {value()};", f"super.s = {value()};",
                                           f"super[{self.expr(names)}] = {value()};"]))
                elif k < .75:
                    out.append(rnd.choice([f"this.x = {value()};", f"log.push(J({value()}));",
                                           f"this[{self.expr(names)}] = {value()};"]))
                else:
                    out.append(self.statement(used[:-1], depth + 2))
            return " ".join(out)

        def outside(make):
            """Code that isn't in a function of the class."""
            before, self.no_arguments = self.no_arguments, True
            text = make()
            self.no_arguments = before
            return text

        members = [f"{p}{rnd.choice(['', ' = ' + outside(value)])};" for p in private]
        if method:
            members.append(rnd.choice([f"#m(w) {{ tick(); log.push('#m'); return {value()}; }}",
                                       f"#m = (w) => {outside(value)};"]))
        # A static field with the name of a static method is not made enumerable by
        # the VM of v98, so static keys are not repeated.
        free = ["x", "s", "m", "g", "'a-b'", "3"]
        for _ in range(rnd.randint(0, 4)):
            key = rnd.choice(["x", "s", "m", "m", "g", "'a-b'", "3", f"[{self.expr(names)}]"])
            static = rnd.choice(["", "", "static "])
            if static:
                key = free.pop(rnd.randrange(len(free)))
            members.append(static + rnd.choice([
                f"{key} = {outside(value)};", f"{key};",
                f"{key}(w) {{ tick(); {body()} return {value()}; }}",
                f"{key}(w) {{ tick(); {body()} return {value()}; }}",
                f"*{key}(w) {{ tick(); {body()} yield {value()}; }}",
                f"get {key}() {{ log.push('get'); return {value()}; }}",
                f"set {key}(w) {{ log.push('set'); {body()} }}"]))
        if rnd.random() < .2:
            members.append(f"static {{ (() => {{ {outside(body)} }})(); log.push(J(this.s)); }}")  # no `return` in the block itself
        k = rnd.random()
        if k < .6 and not base:
            leave = rnd.choice(["", "", f"return {self.expr(names)};", f"if ({self.expr(names)}) return o2;"])
            members.append(f"constructor(w, z = {self.expr(names)}) {{ tick(); {body()} {leave} }}")
        elif k > .4 and base:
            args = rnd.choice(["", "w", f"w, {self.expr(names)}", "...z", f"1, ...z, {self.expr(names)}", "...arguments"])
            sup = f"super({args});"
            how = rnd.choice([sup] * 5 + [f"if ({self.expr(names)}) {sup} else super(2);",
                                          f"var f = () => {{ {sup} }}; f();", f"(() => super({args}))();",
                                          f"try {{ {sup} }} finally {{ log.push('fin'); }}",
                                          f"{sup} try {{ super(1); }} catch (e) {{ log.push(e.name); }}",
                                          f"if ({self.expr(names)}) return o2; {sup}",
                                          f"if ({self.expr(names)}) {sup}",
                                          f"try {{ log.push(J(this.x)); }} catch (e) {{ log.push(e.name); }} {sup}",
                                          f"var h = () => this.x; if ({self.expr(names)}) log.push(J(h())); {sup} log.push(J(h()));"])
            before = rnd.choice(["", "", f"log.push(J({self.expr(names)}), new.target === {c});"])
            leave = rnd.choice(["", "", "", f"return {self.expr(names)};", f"if ({self.expr(names)}) return {{x: 5}};"])
            members.append(f"constructor(w, ...z) {{ tick(); {before} {how} {body()} {leave} }}")
        rnd.shuffle(members)
        heritage = f" extends {base}" if base else ""
        text = f"class {c}{heritage} {{ {' '.join(members)} }}"
        new = f"new {c}({', '.join(self.expr(names) for _ in range(rnd.randint(0, 3)))})"
        uses = [f"log.push(shape({c}), shape({c}.prototype), {c}.length, constructs({c}));", f"var {v} = {new};"]
        uses += rnd.sample([f"log.push(shape({v}), J({v}), {v} instanceof {c});",
                            f"log.push(J({v}.m({self.expr(names)})));", f"log.push(J({c}.m({self.expr(names)})));",
                            f"{v}.x = {self.expr(names)};", f"{c}.s = {self.expr(names)};",
                            f"log.push(J({v}.g), J({v}[3]), J({v}['a-b']));", f"{c}();",
                            f"log.push(J({c}.prototype.m.call({{x: 4}}, 1)));",
                            f"class D{i} extends {c} {{ m() {{ return [super.m(1), this.x]; }} }} "
                            f"var e{i} = new D{i}(1, 2); log.push(shape(e{i}), J(e{i}.m()));"], rnd.randint(1, 4))
        self.in_generator = outer
        return " ".join([f"try {{ {rnd.choice([text, f'var {c} = {text};'])} {uses[0]} {uses[1]}"] + uses[2:]
                        + ["} catch (e) { log.push(same(String(e))); }"])

    def suspend(self, names):
        """A yield or an await."""
        value = self.expr(names)
        if self.in_generator == "await":
            value = self.rnd.choice(["{}"] * 5 + ["Promise.reject({})", "Promise.resolve({})",
                                                  "{{then: function (r) {{ log.push('then'); r({}); }}}}"]).format(value)
        elif self.rnd.random() < .3:
            mode = self.rnd.randint(0, 3)
            return "yield* " + self.rnd.choice([f"It(log, [{value}, 2], {mode})", f"[{value}]", "''", value,
                                                "(function* () { try { log.push(J(yield %s)); return 5; } "
                                                "finally { log.push('inner'); } })()" % value])
        return f"{self.in_generator} {value}"

    def guarded_yield(self, names, depth, i):
        """A yield left through a `finally` or a `catch`."""
        rnd = self.rnd
        body = (f"{self.statement(names, depth + 2)} {self.target(names)} = {self.suspend(names)}; "
                f"{self.statement(names, depth + 2)}")
        last = rnd.choice(["", "", "", f"{self.suspend(names)};", f"if ({self.expr(names)}) return 'fin';",
                           "throw new Error('fin');"])
        final = f"finally {{ log.push('f{i}'); {self.statement(names, depth + 2)} {last} }}"
        return f"try {{ {body} }} " + rnd.choice([
            final, final, f"catch (e) {{ log.push(e.message); }} {final}", "catch (e) { log.push(e.message); }"])

    def accessors(self, names, depth):
        """An object literal whose getters and setters log when they run, mixed
        with plain properties of the same names."""
        rnd = self.rnd
        o = f"g{self.count}x"
        outer, self.in_generator = self.in_generator, ""
        members = []
        for _ in range(rnd.randint(1, 4)):
            key = rnd.choice(["x", "x", "y", "'a-b'", "3", f"[{self.expr(names)}]", "['x']", "[Symbol.iterator]"])
            members.append(rnd.choice([
                f"get {key}() {{ log.push('get'); return {self.expr(names)}; }}",
                f"get {key}() {{ log.push('get'); return this.z; }}",
                f"set {key}(v) {{ log.push('set', J(v)); {self.target(names)} = v; }}",
                f"{key}: {self.expr(names)}"]))
        self.in_generator = outer
        members.insert(rnd.randint(0, len(members)), f"z: {self.expr(names)}")
        if rnd.random() < .2:
            members.insert(0, "__proto__: {get x() { return 'px'; }, set y(v) { log.push('py'); }}")
        use = " ".join(rnd.choice([
            f"{o}.x = {self.expr(names)};", f"{o}.y = {self.expr(names)};", f"log.push(J({o}.x));",
            f"log.push(J({o}['a-b']), J({o}[3]));", f"{o}.x += 1;", f"delete {o}.x;",
            f"log.push(J({o}));"]) for _ in range(rnd.randint(1, 3)))
        return f"var {o} = {{{', '.join(members)}}}; {use} log.push(shape({o}));"

    def spread_list(self, names, holes=False):
        rnd = self.rnd
        items = [self.expr(names) for _ in range(rnd.randint(0, 2))]
        for _ in range(rnd.choice([1, 1, 1, 2])):
            source = rnd.choice([self.iterable(names)] * 4 + [rnd.choice(names), rnd.choice(names) if self.no_arguments else "arguments"])
            items.insert(rnd.randint(0, len(items)), f"...{source}")
        if holes and rnd.random() < .3:
            items.insert(rnd.randint(0, len(items)), "")
        return ", ".join(items) + (", ," if holes and rnd.random() < .2 else "")

    def source(self, names):
        if self.rnd.random() < .3:
            return self.rnd.choice(["null", "undefined", "'ab'", "[4, 5]", "o2", self.rnd.choice(names)])
        return f"Src(log, {self.expr(names)}, {self.rnd.randint(0, 3)})"

    def spread(self, names):
        """Spread in arrays, calls, `new` and objects, and object rest, over
        sources that log their reads."""
        rnd = self.rnd
        v, w = f"s{self.count}x", f"u{self.count}x"
        k = rnd.random()
        if k < .22:
            out = (f"var {v} = [{self.spread_list(names, True)}]; "
                   f"log.push(J({v}), {v}.length, Object.keys({v}).join());")
        elif k < .34:
            out = f"log.push({rnd.choice(['fn', 'fn', 'own', 'o.v'])}({self.spread_list(names)}));"
        elif k < .52:
            box = f"Box(log, {self.expr(names)})"
            args = self.spread_list(names)
            out = rnd.choice([f"log.push(o.m({args}));",
                              f"log.push({box}.m({args}));",
                              f"var {v} = {box}; log.push({v}.m({args}));",
                              f"var {v} = {box}; log.push({v}[{rnd.choice(names)} ? 'm' : 'n']({args}));",
                              f"log.push({box}.n({args}));"])
        elif k < .62:
            callee = rnd.choice(["P", "P", "P", "o.v"])
            out = f"log.push(new {callee}({self.spread_list(names)}).sum({self.expr(names)}));"
        elif k < .84:
            members = []
            for _ in range(rnd.randint(0, 3)):
                key = rnd.choice(["x", "y", "z", "3", f"[{self.expr(names)}]", "['__proto__']", "__proto__"])
                if key == "__proto__" and any(m.startswith(key) for m in members):
                    key = "x"  # twice is a syntax error
                members.append(rnd.choice([f"{key}: {self.expr(names)}"] * 3 +
                                          ["get x() { return 1; }", "set y(q) { log.push('set'); }"]))
            for _ in range(rnd.choice([1, 1, 2])):
                members.insert(rnd.randint(0, len(members)), f"...{self.source(names)}")
            out = (f"var {v} = {{{', '.join(members)}}}; "
                   f"log.push(shape({v}), J({v}), J(Object.getPrototypeOf({v}) === Object.prototype));")
        else:
            taken = rnd.sample([f"x: {v}", f"z: {v} = {self.expr(names)}", f"'a-b': {v}", f"3: {v}",
                                f"[{self.expr(names)}]: {v}", f"['__proto__']: {v}", f"[sym]: {v}"],
                               rnd.randint(0, 2))
            out = (f"var {v}, {w}; ({{{', '.join(taken + ['...' + w])}}} = {self.source(names)}); "
                   f"log.push(J({v}), shape({w}), J({w}));")
        return out if rnd.random() < .5 else f"try {{ {out} }} catch (e) {{ log.push(same(String(e.message))); }}"

    def switch(self, names, depth):
        """Enough cases for a jump table, or for StringSwitchImm on v98+."""
        rnd = self.rnd
        strings = rnd.random() < .6
        cases = []
        for i in range(rnd.randint(10, 14)):
            label = f"'{'abxqkzwhvm'[i % 10]}{i if i > 9 else ''}'" if strings else str(i)
            body = ""
            if rnd.random() < .8:
                body = self.statement(names, depth + 2) + (" break;" if rnd.random() < .8 else "")
            cases.append(f"case {label}: {body}")
        if rnd.random() < .7:
            cases.append(f"default: {self.statement(names, depth + 2)}")
        return f"switch ({self.expr(names)}) {{ {' '.join(cases)} }}"

    def iterable(self, names):
        if self.rnd.random() < .35:
            return self.rnd.choice(["[1, 'q', 3]", "'ab'", "[]", "[c, d, 5]"])
        return f"It(log, [{self.expr(names)}, 2, 'z'], {self.rnd.randint(0, 3)})"

    def iteration(self, names, depth):
        """Destructuring or for-of over an iterator that logs its calls."""
        rnd = self.rnd
        v, w, label = f"v{self.count}x", f"w{self.count}x", f"L{self.count}x"
        k = rnd.random()
        if k < .22:
            pattern = rnd.choice([f"[{v}]", f"[{v}, , {w} = {self.expr(names)}]", f"[{v} = 4, {w}]",
                                  f"[{v}, ...{w}]", f"[, {v}, [{w}] = 'k']", f"[...{v}]"])
            shown = f"[{v}, {w}]" if w in pattern else v
            return f"var {pattern} = {self.iterable(names)}; log.push(J({shown}));"
        inner = names + [v]
        loop = (f"{label}: for ({rnd.choice(['var', 'let'])} {v} of {self.iterable(names)}) "
                f"{{ tick(); log.push(J({v})); {self.leave(inner, w, label, depth)} "
                f"{self.statement(inner, depth + 1)} {self.leave(inner, w, label, depth)} }}")
        return loop if rnd.random() < .5 else f"try {{ {loop} }} catch (e) {{ log.push(e.message); }}"

    def leave(self, names, w, label, depth):
        """A way out of a for-of: each one closes the iterator differently."""
        rnd = self.rnd
        k = rnd.random()
        when = self.expr(names)
        out = rnd.choice(["break", "continue"])
        if k < .45:
            return f"if ({when}) {out};"
        if k < .55:
            return f"if ({when}) {{ {self.statement(names, depth + 2)} break; }}"
        if k < .65:
            return f"if ({when}) return J([log, {self.expr(names)}]);"
        if k < .75:
            return f"if ({when}) throw new Error(J({self.expr(names)}));"
        if k < .85:
            nested = names + [w]
            return (f"for (var {w} of {self.iterable(names)}) {{ tick(); log.push({w}); "
                    f"if ({self.expr(nested)}) {out} {label}; {self.statement(nested, depth + 2)} }}")
        if k < .93:
            return (f"try {{ {self.statement(names, depth + 2)} if ({when}) {out}; }} "
                    "catch (e) { log.push(e.message); } finally { log.push('f'); }")
        return ""


def find_hermes(version):
    if version == 96:
        return shutil.which("hermes")
    env = os.environ.get(f"HERMES{version}")
    if env and Path(env).exists():
        return env
    path = Path.home() / ".local/share/hermit/hermes" / f"hermes{version}"
    return str(path) if path.exists() else None


def incomplete(code):
    """What the decompiler itself says it left out, None if nothing."""
    if "unstructured region" in code:
        return "unstructured"
    # Never run: up to where the function that contains it ends.
    code = re.sub(r"(?m)^( *)// unreachable code.*\n(?:\1.*\n)*", "", code)
    m = re.search(r"not resolved|shown here as shared|envSlot_|/\* [A-Z]\w*", code)
    return m.group(0).lstrip("/* ") if m else None


def run(exe, opt, sources, path, flags=()):
    """{index: output} of `sources` ({index: code}). A batch that fails is rerun
    one program at a time, so that only the guilty one is lost."""
    results = {}
    indices = list(sources)
    batches = [indices[i:i + BATCH] for i in range(0, len(indices), BATCH)]
    while batches:
        batch = batches.pop()
        path.write_text(PRELUDE + "\n".join(sources[i] for i in batch) + "\n"
                        + "\n".join(f"check({i}, t{i});" for i in batch), encoding="utf-8")
        try:
            # Not lazily: compiled that way, `arguments` in an arrow is wrong in v98+.
            r = subprocess.run([exe, f"-{opt}", "-w", "-eager", *flags, str(path)], capture_output=True,
                               encoding="utf-8", errors="replace", timeout=TIMEOUT)
            error = None if r.returncode == 0 else f"VM ERROR {r.stderr[:300]}"
        except subprocess.TimeoutExpired:
            error = "VM TIMEOUT"
        if error is None:
            for line in r.stdout.split("\n"):
                index, sep, text = line.partition(" ")
                if sep:
                    results[int(index)] = text
        elif len(batch) > 1:
            batches += [[i] for i in batch]
        else:
            results[batch[0]] = error
    return results


# A `let` is new at each turn of a loop only with this, for the VMs that have it.
BLOCK_SCOPING = ["-Xes6-block-scoping"]


def fuzz(version, opt, seed, indices):
    """Half of the programs are compiled with block scoping."""
    if version < 98:
        return fuzz_with([], version, opt, seed, indices)
    a = fuzz_with([], version, opt, seed, [i for i in indices if i % 2 == 0])
    b = fuzz_with(BLOCK_SCOPING, version, opt, seed, [i for i in indices if i % 2])
    return {k: a[k] if k in ("version", "opt") else a[k] | b[k] if isinstance(a[k], dict) and k != "left_out"
            else a[k] + b[k] for k in a}


def fuzz_with(flags, version, opt, seed, indices):
    exe = find_hermes(version)
    sources = {i: Generator(seed, i, version >= 98).function() for i in indices}
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        js, hbc = tmp / "in.js", tmp / "in.hbc"
        js.write_text("\n".join(sources.values()) + "\n"
                      + "\n".join(f"globalThis.t{i} = t{i};" for i in sources), encoding="utf-8")
        subprocess.run([exe, f"-{opt}", "-w", *flags, "-emit-binary", "-out", str(hbc), str(js)], check=True)
        f = _libhbc.HBCFile.open(str(hbc))
        decompiled, clean = {}, {}
        for n, function in enumerate(f.functions()):
            m = re.fullmatch(r"t(\d+)", function.name)
            if m and int(m[1]) not in decompiled:  # a generator's body has the same name
                decompiled[int(m[1])] = f.decompile(n, nested=True, clean=False)
                clean[int(m[1])] = f.decompile(n, nested=True, clean=True)
        left_out = {i: why for i, code in decompiled.items() if (why := incomplete(code))}
        expected = run(exe, opt, {i: s for i, s in sources.items() if i not in left_out}, tmp / "original.js", flags)
        no_reference = [i for i, out in expected.items() if out.startswith("VM ")]
        for i in no_reference:
            del expected[i]
        # Always -O0: the optimizer of Hermes 94/95 miscompiles some decompiled code.
        wrong = {}  # by index: the clean view only if the other one is right
        for view, codes in (("clean", clean), ("by register", decompiled)):
            actual = run(exe, "O0", {i: codes[i] for i in expected if i in codes}, tmp / "decompiled.js",
                         BLOCK_SCOPING if version >= 98 else [])
            wrong |= {i: (i, out, actual.get(i, "MISSING"), view) for i, out in expected.items() if actual.get(i) != out}
    wrong = [wrong[i] for i in sorted(wrong)]
    # How much runs before the stack ends depends on the size of the frames, which is
    # not the same (nor is it between -O and -O0 of the original).
    overflow = [i for i, out, got, _ in wrong if STACK_OVERFLOW in out and STACK_OVERFLOW in got]
    wrong = [w for w in wrong if w[0] not in overflow]
    return {"version": version, "opt": opt, "equal": len(expected) - len(wrong) - len(overflow), "wrong": wrong,
            "overflow": len(overflow),
            "left_out": Counter(left_out.values()), "no_reference": len(no_reference),
            "sources": sources, "decompiled": decompiled, "clean": clean}


def excerpt(a, b):
    """Both outputs around the first difference."""
    n = len(os.path.commonprefix([a, b]))
    return "\n".join(f"      {name} {s[max(0, n - 40):n + 80]!r}" for name, s in (("original  ", a), ("decompiled", b)))


def main():
    ap = argparse.ArgumentParser(description="Differential fuzzer for the decompiler.")
    ap.add_argument("-v", "--version", type=int, action="append", choices=VERSIONS, help="HBC version (repeatable)")
    ap.add_argument("--opt", action="append", choices=OPTS, help="how the sample is compiled (repeatable)")
    ap.add_argument("-n", type=int, default=400, help="programs per version and level (default 400)")
    ap.add_argument("--seed", type=int, help="default: random, printed")
    ap.add_argument("--index", type=int, help="run this program only, and print it")
    ap.add_argument("-j", "--jobs", type=int, default=min(4, os.cpu_count() or 1))
    args = ap.parse_args()
    seed = args.seed if args.seed is not None else random.randrange(10**6)
    indices = range(args.n) if args.index is None else [args.index]

    targets = []
    for version in args.version or VERSIONS:
        if find_hermes(version):
            targets += [(version, opt) for opt in args.opt or OPTS]
        else:
            print(f"v{version}: skipped, no Hermes VM")
    if not targets:
        return 2
    print(f"seed {seed}", flush=True)
    failed = False
    with ProcessPoolExecutor(args.jobs) as pool:
        for job in [pool.submit(fuzz, version, opt, seed, indices) for version, opt in targets]:
            r = job.result()
            name = f"-v {r['version']} --opt {r['opt']}"
            notes = "".join(f", {n} not compared ({why})" for why, n in r["left_out"].most_common())
            if r["no_reference"]:
                notes += f", {r['no_reference']} original not runnable"
            if r["overflow"]:
                notes += f", {r['overflow']} not compared (stack overflow)"
            print(f"v{r['version']} -{r['opt']}: {r['equal']} equal, {len(r['wrong'])} WRONG{notes}", flush=True)
            failed |= bool(r["wrong"])
            for i, expected, actual, view in r["wrong"][:5]:
                print(f"   {name} --seed {seed} --index {i}  ({view})\n{excerpt(expected, actual)}")
            if args.index is not None:
                print(r["sources"][args.index], r["decompiled"].get(args.index, "not found"),
                      r["clean"].get(args.index, ""), sep="\n\n")
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
