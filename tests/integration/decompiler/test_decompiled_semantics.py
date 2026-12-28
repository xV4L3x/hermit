"""The decompiled code must behave like the original.

Each sample is compiled to bytecode, decompiled, and both versions are run on
the same inputs by the Hermes VM. Text-only checks can't catch a dropped branch
or a loop test evaluated once.
"""

import hashlib
import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

import _libhbc

_LOCAL = Path.home() / ".local/share/hermit/hermes"


def _hermes(version):
    if version == 96:
        return shutil.which("hermes")
    env = os.environ.get(f"HERMES{version}")
    if env and Path(env).exists():
        return env
    path = _LOCAL / f"hermes{version}"
    return str(path) if path.exists() else None


VERSIONS = [
    pytest.param(v, marks=pytest.mark.skipif(_hermes(v) is None, reason=f"no hermes for HBC {v}"))
    for v in (94, 95, 96, 98, 99)
]

# name -> (source, argument lists).
SAMPLES = {
    "while_early_return": (
        "function f(a, x) { for (var i = 0; i < a.length; i++) { if (a[i] === x) return i; } return -1; }",
        ["[5, 6, 7], 7", "[5], 5", "[5, 6], 9", "[], 1"]),
    "nested_break": (
        "function f(n, m) { var s = 0; for (var i = 0; i < n; i++) for (var j = 0; j < m; j++)"
        " { if (j === 3) break; s += i * j + 1; } return s; }",
        ["3, 5", "0, 2", "4, 2"]),
    "labeled_jumps": (
        "function f(n) { var s = 0; outer: for (var i = 0; i < n; i++) { for (var j = 0; j < 5; j++)"
        " { if (j === i) continue outer; if (i === 4) break outer; s = s * 2 + j + 1; } s += 7; } return s; }",
        ["0", "3", "9"]),
    "while_continue": (
        "function f(n) { var c = 0; while (n > 0) { n--; if (n % 3 === 0) continue; if (n === 1) break;"
        " c += n; } return c; }",
        ["0", "2", "10"]),
    "grouped_cases": (
        'function f(x) { switch (x) { case 1: return "a"; case 2: case 3: return "b"; case 10: return "c";'
        ' default: return "d"; } }',
        ["1", "2", "3", "10", "7"]),
    "case_fall_through": (
        "function f(x) { var r = 0; switch (x) { case 1: r += 1; case 2: r += 10; break; case 3: r += 100;"
        " default: r += 1000; } return r; }",
        ["1", "2", "3", "4"]),
    "switch_in_loop": (
        "function f(n) { var r = 0; loop: for (var i = 0; i < n; i++) { switch (i % 5) { case 0: continue;"
        " case 1: r += 1; break; case 2: r *= 3; case 3: r += 2; break; default: if (r > 40) break loop; } r++; }"
        " return r; }",
        ["0", "4", "30"]),
    "throw_in_loop": (
        "function f(n) { var r = 0; for (var i = 0; i < n; i++) { try { if (i === 2) throw 5; if (i === 6) break;"
        " r += i; } catch (e) { r += e * 100; continue; } r += 1000; } return r; }",
        ["1", "3", "9"]),
    "finally_runs_once": (
        "function f(x) { var r = 1; try { r = r * 3; if (x) return r; r += 4; } finally { r = r * 10; }"
        " return r; }",
        ["0", "1"]),
    "caught_value_used_after_loop": (
        "function f(b) { var a = 0; for (var i = 0; i < 4; i++) { try { throw b; } catch (e) { a = e | 0; }"
        " i = (b ^ i) | 0; if (i < 0) break; } return a + i; }",
        ["3", "-2"]),
    "reused_parameter_register": (
        'function f(a, b) { return "|" + a + "," + b + "," + (a | 0); }',
        ["1, 2", '"x", "y"']),
}

# Ten or more string cases: a StringSwitchImm table from v98 on, comparisons before.
STRING_SWITCH = (
    "function f(x, n) { var r = 0; switch (x) { "
    + " ".join(f"case 'k{i}': r += {i};{' break;' if i % 3 else ''}" for i in range(14))
    + " case 'a\\n\"': return 'esc'; case 'dup': case 'same': r = 50; break; default: r = -1; } return r + n; }",
    [f'"k{i}", 1' for i in range(15)] + ['"a\\n\\"", 1', '"dup", 1', '"same", 1', "3, 1", "undefined, 1"])

# Compiled to a jump table: SwitchImm, or UIntSwitchImm from v98 on.
DENSE_SWITCH = (
    "function f(x, n) { var r = 0; for (var i = 0; i < n; i++) { switch (x + i) { "
    + " ".join(f"case {k}: r = r * 2 + {k};" + (" break;" if k % 3 else "") for k in range(12))
    + " case 12: continue; default: r += 5; } r++; } return r; }",
    ["0, 1", "0, 14", "3, 2", "11, 3", "50, 1"])


# These need nested=True: a closure and the variables it captures share a scope.
NESTED_SAMPLES = {
    "method_calls": (
        'function f(s) { var r = []; for (var i = s.length - 1; i >= 0; i--) r.push(s.charAt(i));'
        ' return r.join("") + "|" + s.replace(/a/g, "b"); }',
        ['"banana"', '""']),
    "this_and_many_arguments": (
        "function f(a) { var o = {v: a, m: function (x, y, z, w, q) { return [this.v, x, y, z, w, q, arguments.length]; }};"
        " var g = o.m; return [o.m(1, 2, 3, 4, 5), o.m(), g.call({v: 9}, a)]; }",
        ["7"]),
    "constructors": (
        "function f(x) { function P(a, b) { this.a = a; this.b = b; } P.prototype.sum = function () { return this.a + this.b; };"
        ' try { if (x < 0) throw new Error("neg" + x); return new P(x, 2).sum(); } catch (e) { return e.message; } }',
        ["4", "-1"]),
    "captured_variables": (
        "function f(n) { var c = n; function inc(d) { c += d; return c; } inc(1); inc(2);"
        " return [c, [1, 2].map(function (v) { c++; return v * c; }), c]; }",
        ["5"]),
    "for_in": (
        "function f(o) { var r = []; for (var k in o) { if (k === 'skip') continue; if (k === 'stop') break; r.push(k + o[k]); }"
        " return r; }",
        ["{a: 1, skip: 2, b: 3, stop: 4, c: 5}", "null", "[7, 8]", "{}"]),
    "for_in_then_code": (
        "function f(o) { var n = 0, last; for (var k in o) { for (var j in o[k]) n += o[k][j]; last = k; } return [n, last, k]; }",
        ["{a: [1, 2], b: {x: 3}}", "undefined"]),
    "object_literals": (
        "function f(a, b) { var o = {k: a, z: [1, 2, b], u: undefined, 'x-y': b, n: 1}; o.w = o.k + o.z[2]; delete o.k;"
        " o[a] = b; return [o, 'u' in o, Object.keys(o)]; }",
        ["1, 2", '"p", null']),
    "arguments_object": (
        "function f(a) { var s = 0; a = 50; for (var i = 0; i < arguments.length; i++) s += arguments[i]; return [s, a]; }",
        ["1, 2, 3", ""]),
    "array_spread_key_order": (
        "function f(a) { var o = {}; o[a] = 'v'; return [o, [a, 1]]; }", ['"key"']),
    "typeof_tests": (
        "function f(x) { if (typeof x === 'object') return 'o'; if (typeof x === 'string' || typeof x === 'number') return 'sn';"
        " return typeof x === 'undefined' ? 'u' : 'other'; }",
        ["null", "{}", '"s"', "1", "undefined", "true"]),
    "generator": (
        "function f(n) { function* g(a) { var x = yield a; for (var i = 0; i < 2; i++) x += yield x * 2; return x; }"
        " var it = g(n), r = [], v = it.next(); while (!v.done) { r.push(v.value); v = it.next(r.length); } return [r, v.value]; }",
        ["3"]),
    "same_closure_twice": (
        "function f(a) { function mk(p) { return function () { return p + a; }; } return [mk(1)(), mk(2)()]; }", ["10"]),
}


# An iterable that logs the calls the engine makes. mode: 1 = return() throws,
# 2 = the third next() throws, 3 = no return().
ITERABLE = """
function It(log, values, mode) {
  var it = {};
  it[Symbol.iterator] = function () {
    log.push('begin');
    var i = 0, r = {next: function () {
      log.push('next');
      if (mode === 2 && i === 2) throw new Error('next' + i);
      return i < values.length ? {value: values[i++], done: false} : {value: 9, done: true};
    }};
    if (mode !== 3) r.return = function () {
      log.push('return');
      if (mode === 1) throw new Error('return');
      return {};
    };
    return r;
  };
  return it;
}
"""
_MODES = ["0", "1", "2", "3"]


def _logged(body):
    """f(mode): runs `body` with a fresh log and returns it with the outcome."""
    return ("function f(mode) { var log = [], end; try { end = (function () { %s })(); }"
            " catch (e) { end = 'threw ' + e.message; } return [log, end]; }" % body)


# Object rest passes the keys to leave out as an object without a prototype.
OBJECT_REST = (
    "function f(o) { var {k, 'a-b': z = 3, toString: t, ...rest} = o; return [k, z, typeof t, rest]; }",
    ["{k: 1, m: 7}", "{'a-b': 2, q: 'x', k: 0}", "[4, 5]"])
OBJECT_PARENT = (
    "function f(p) { var o = {__proto__: p, a: 1, b: 'x'}, e = {__proto__: p};"
    " return [o.a, o.b, o.q, e.q, Object.getPrototypeOf(o) === p, typeof o.toString]; }",
    ["{q: 5}", "null", "7"])

# These compile to a plain loop over the iterator: written as for-of.
FOR_OF_SAMPLES = {
    "break_and_continue": _logged(
        "var r = 0; for (var x of It(log, [1, 2, 3, 9, 1], mode)) {"
        " if (x === 2) continue; if (x > 5) break; r += x; } return r;"),
    "return": _logged("for (var x of It(log, [0, 5, 6], mode)) { if (x) return x; } return 'none';"),
    "throw": _logged("for (var x of It(log, [1, 2], mode)) { if (x > 1) throw new Error('body' + x); }"),
    "code_before_break": _logged(
        "for (var x of It(log, [1, 2, 3], mode)) { log.push(x);"
        " if (x === 2) { log.push('leaving'); break; } } log.push('after');"),
    "nested_labels": _logged(
        "outer: for (var x of It(log, [1, 2, 3], mode)) { for (var y of It(log, [x, 7], mode)) {"
        " if (y === 1) continue outer; if (y === 2) break outer; log.push(y); } }"),
    "try_finally_inside": _logged(
        "for (var x of It(log, [1, 2, 3], mode)) { try { log.push(x); if (x === 1) continue; if (x === 2) throw 0; }"
        " catch (e) { break; } finally { log.push('f'); } }"),
    "arrays_and_strings": (
        "function f(mode) { var r = []; for (var x of [mode, 'q']) for (var c of 'ab') r.push(x + c); return r; }"),
}

# Generators driven from outside: g.return() and g.throw() at every step.
_DRIVE = """
function drive(make) {
  var all = [];
  for (var how of ['next', 'return', 'throw'])
    for (var at = 0; at < 4; at++) {
      var log = [], g = make(log), out = [];
      for (var i = 0; i < 6; i++)
        try { var r = g[i === at ? how : 'next'](i); out.push([r.value, r.done]); } catch (e) { out.push(String(e)); }
      all.push([how, at, out, log, Object.keys(g)]);
    }
  return all;
}
"""
GENERATOR_SAMPLES = {
    # The variables of `f` are used by the generator and by `f` itself.
    "captured_variables": (
        "function f(a, b) { var n = 1; function* g(x) { n += x; var y = yield n + a; n += y; yield n + b; }"
        " var i = g(2); return [i.next().value, i.next(5).value, n, i.next().done]; }",
        ["1, 2", "'s', 3"]),
    "captured_twice": (
        "function f(a) { var n = 0; function outer(b) { var m = b; return function* () { n++; m += a; yield m; yield n; }; }"
        " var p = outer(1), q = outer(10); return [[...p()], [...q()], [...p()], n]; }",
        ["1", "5"]),
    "finally": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " try { log.push('in'); yield a; yield 2; } finally { log.push('fin'); } yield 3; })(); }); }", ["1"]),
    "finally_that_yields": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " try { try { yield a; } finally { log.push('f1'); var s = yield 'mid'; log.push(s); } }"
        " finally { log.push('f2'); } })(); }); }", ["1"]),
    "finally_that_returns_or_throws": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " try { yield 1; } finally { log.push('fin'); if (a) return 'over'; throw 'thrown'; } })(); }); }", ["0", "1"]),
    "catch_only": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " try { yield a; } catch (e) { log.push('caught', e); } yield 2; })(); }); }", ["1"]),
    "yield_in_for_of": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " for (var x of It(log, [1, 2, 3], a)) { yield x; log.push(x); } })(); }); }", ["0", "1", "3"]),
    "yield_in_destructuring": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " var [x = yield 'd', y] = It(log, [undefined, 2, 3], a); log.push(x, y); })(); }); }", ["0", "1"]),
    "yield_star": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " log.push(yield* It(log, [1, 2, 3], a)); return yield* [4]; })(); }); }", ["0", "1", "2", "3"]),
    "yield_star_generator": (
        "function f(a) { return drive(function (log) { function* g() {"
        " try { log.push(yield a); yield 2; } catch (e) { log.push('c', e); yield 3; } finally { log.push('f'); yield 4; }"
        " return 5; } return (function* () { return [yield 0, yield* g()]; })(); }); }", ["1"]),
    # The optimizer moves the start of both copies of the `finally` above a branch.
    "yield_star_in_finally_after_return": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " try { try { log.push('t'); } finally { if (a) return 'fin'; } }"
        " finally { log.push(yield* It(log, [1, 2], a)); try { log.push(yield 3); } catch (e) { log.push('c'); } }"
        " })(); }); }", ["0", "1", "2", "3"]),
    # The optimizer moves the object to after the yields.
    "yield_star_after_captured_object": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " var o = {}; log.push(yield* It(log, [1], a)); var g = function () { return typeof o; };"
        " log.push(g(), g(), arguments.length); })(); }); }", ["0", "1", "2", "3"]),
    "for_of_with_try": (
        "function f(a) { return drive(function (log) { return (function* () { yield a;"
        " for (var v of It(log, [1, 2, 3], a)) { try { if (v === 2) null.x; log.push(v); } catch (e) { log.push('c'); } }"
        " })(); }); }", ["0", "1", "2"]),
    # What is before a `try` that begins with a branch stays outside.
    "throw_before_try": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " log.push(a ? 'x' : 1); if (a !== 2) log.push.call(a > 2 ? log : null, 't'); if (a === 1) null.x;"
        " try { if (a) { try { log.push('i'); if (a) throw 2; } catch (e) { log.push(e); } } yield a; }"
        " finally { log.push('f'); } })(); }); }", ["0", "1", "2", "3"]),
    # Past 256 registers there are copies between the instructions of a pattern.
    "yield_with_many_registers": (
        "function f(a) { return drive(function (log) { return (function* () { try {"
        + "".join(f" log.push({i} + (yield a + {i}), 's{i}');" for i in range(130)) +
        " log.push(yield* It(log, [1, 2], a)); return a; } finally { log.push('f'); } })(); }); }", ["1"]),
    "yield_star_in_finally_and_loop": (
        "function f(a) { return drive(function (log) { return (function* () {"
        " for (var x of It(log, [[1, 2], [3]], a)) { try { log.push(yield* x); }"
        " catch (e) { log.push('c', e.message || e); } finally { log.push('f'); } } })(); }); }", ["0", "1", "3"]),
}

# Classes exist from v98 on. What a constructor and the setters see goes to `log`.
CLASS_BASE = """
var log;
var P = class P {
  constructor(x, y) { log.push('P', x, y, arguments.length, new.target.name); this.x = x; }
  m() { return 'Pm' + this.x; }
  get p() { return 'Pp' + this.x; }
  set p(v) { log.push('Pset', v); }
  set f(v) { log.push('fset', v); }
  static inc(v) { return 'inc' + v + this.name; }
  static set sf(v) { log.push('sfset', v); }
}
function logged(body) {
  log = [];
  var result;
  try { result = String(body()); } catch (e) { result = 'threw ' + e.constructor.name + ' ' + e.message; }
  return [result, log.join()];
}
"""
CLASS_SAMPLES = {
    "spread_in_a_constructor": (
        "var o = {m: function () { return [this === o].concat([].slice.call(arguments)).join(); }}, list = [a, 'z']; "
        "class Z extends P { constructor() { log.push(o.m(1, undefined, ...list)); super(...list, 3); "
        "log.push([0, ...list, 9].join(), new P(...list, 5).x, o.m(...list)); } } return new Z().x"),
    "name_len_desc": (
        "class Z { constructor(a,b=1,c){} m(a,b){} static s(){} get g(){return 1} static m2(){} } return "
        "[Z.name,Z.length,Object.getOwnPropertyNames(Z).join(),Object.getOwnPropertyNames(Z.prototype).join(),JSON.stringify(Object.getOwnPropertyDescriptor(Z,'prototype')),Object.keys(Z).join(),Z.prototype.m.name,typeof "
        "Z]"),
    "no_new": (
        "class Z extends P {} try { Z(1) } catch(e) { return e.constructor.name }"),
    "base_no_new": (
        "class Z { constructor(){ log.push('ran') } } try { Z(1) } catch(e) { return e.constructor.name }"),
    "method_not_ctor": (
        "class Z { m(){} static s(){} } var r=[]; for (var q of [Z.prototype.m, Z.s]) try { new q; "
        "r.push('ok') } catch(e) { r.push(e.constructor.name) } return r"),
    "fields_define": (
        "class Z extends P { f=1; g; static sf=2; ['c'+a]=3; 5=6; 'x y'=7; __proto__ = 8 } var z=new Z(a); "
        "return [JSON.stringify(z),Object.keys(z).join(),Z.sf,Object.keys(Z).join(),'g' in "
        "z,Object.getPrototypeOf(z)===Z.prototype]"),
    "field_order": (
        "class Z extends P { a1=(log.push('a1'),this.x); constructor(q){ log.push('pre'); super(q,2); "
        "log.push('post',this.a1); } b1=log.push('b1'); static s1=log.push('s1'); static { "
        "log.push('blk',this.s1); } static s2=log.push('s2'); } return new Z(a).a1"),
    "arrow_field": (
        "class Z extends P { h=()=>this.x+super.m(); } var z=new Z(3); return z.h.call(null)"),
    "private_all": (
        "class Z { #p=a; #m(v){return [this.#p,v].join()} get #g(){return this.#p*2} set #g(v){this.#p=v} "
        "static #s=9; static #t(){return Z.#s++} t(o){ this.#g=5; this.#p++; return "
        "[this.#p,this.#m(1),this.#g,Z.#t(),Z.#t(),#p in this,#p in o,#m in o] } r(o){return o.#p} "
        "w(o){o.#p=1} c(o){return o.#m()} } var z=new Z,r=[z.t({})]; for (var q of ['r','w','c']) try { "
        "z[q]({}); r.push('ok') } catch(e) { r.push(e.constructor.name) } try { z.t(1) } catch(e) { "
        "r.push(e.constructor.name) } return JSON.stringify(r)"),
    "private_twice": (
        "class R { constructor(o){ return o } } class Z extends R { #p=1; static g(o){return o.#p} } var "
        "o={}; new Z(o); try { new Z(o); return 'ok' } catch(e) { return [e.constructor.name,Z.g(o)] }"),
    "private_frozen": (
        "class R { constructor(o){ return o } } class Z extends R { #p=1; static g(o){return ++o.#p} } var "
        "o=Object.freeze({}); try { new Z(o); return Z.g(o) } catch(e) { return e.constructor.name }"),
    "private_same_name": (
        "class Y { #p=1; g(){return this.#p} } class Z { #p=2; g(){return this.#p} h(o){return #p in o} } "
        "return [new Y().g(),new Z().g(),new Z().h(new Y)]"),
    "super_all": (
        "class Z extends P { t(){ super.p=4; super.zz=5; super['q'+a]=6; return "
        "[super.p,super['m'](),super.nope,this.zz,this['q'+a],Object.keys(this).join()] } static u(){ return "
        "super.inc(2) } get p(){ return 'Z'+super.p } } return JSON.stringify([new Z(1).t(),Z.u(),new "
        "Z(2).p])"),
    "super_arrow": (
        "class Z extends P { constructor(...r){ var g=()=>super(...r); if(a) g(); else super(a,1); "
        "this.q=new.target===Z; } } return JSON.stringify([new Z(1,2,3)])"),
    "super_twice": (
        "class Z extends P { constructor(){ super(1); try { super(2) } catch(e) { "
        "log.push(e.constructor.name) } } } return new Z().x"),
    "super_twice_arrow": (
        "class Z extends P { constructor(){ var g=()=>super(1); g(); try { g() } catch(e) { "
        "log.push(e.constructor.name) } } } return new Z().x"),
    "no_super": (
        "class Z extends P { constructor(){ log.push(1) } } try { new Z; return 'ok' } catch(e) { return "
        "e.constructor.name }"),
    "return_obj": (
        "class Z extends P { constructor(){ if(a) return {k:1}; super(3) } } return JSON.stringify(new Z)"),
    "return_prim": (
        "class Z extends P { constructor(){ super(3); return a } } try { return JSON.stringify(new Z) } "
        "catch(e) { return e.constructor.name }"),
    "base_return": (
        "class Z { constructor(){ this.k=1; return a } } class Y { constructor(){ this.k=1; return {j:a} } } "
        "return JSON.stringify([new Z,new Y])"),
    "extends_null": (
        "class Z extends null { static x=1; } try { new Z } catch(e) { log.push(e.constructor.name) } return "
        "[Object.getPrototypeOf(Z.prototype),Z.x]"),
    "extends_expr": (
        "var K=[P]; class Z extends (log.push('h'),K[0]) { } return [new Z(a) instanceof "
        "P,Object.getPrototypeOf(Z)===P]"),
    "extends_bad": (
        "try { class Z extends a { } } catch(e) { return e.constructor.name }"),
    "extends_Array_Error": (
        "class Z extends Array { constructor(){ super(1,2); this.push(3) } sum(){return "
        "this.reduce((x,y)=>x+y)} } class E extends Error { constructor(m){ super(m); this.name='E' } } var "
        "e=new E('hi'); return [new Z().sum(),new Z().length,new Z().map(x=>x*2) instanceof Z,e instanceof "
        "E,String(e),e.message]"),
    "extends_fn": (
        "function F(q){ this.w=q } F.prototype.r=function(){return this.w}; class Z extends F { "
        "constructor(){ super(a) } } return new Z().r()"),
    "new_target_proto": (
        "class Z { constructor(){ return {__proto__:new.target.prototype, a:1} } m(){return 'm'} } class Y "
        "extends Z {} return [new Y().m(),new Y() instanceof Y]"),
    "expr_names": (
        "var Z=class{static n=this.name}, Y=class Q{z(){return Q}}, X=(0,class{}); return [Z.n,Z.name,new "
        "Y().z()===Y,Y.name,X.name]"),
    "static_name": (
        "class Z { static name(){return 'nm'} } class Y { static name='yy' } return [Z.name(),Y.name]"),
    "computed_methods": (
        "var s=Symbol('sy'); class Z { ['m'+a](){return 1} get ['g'+a](){return 2} [s](){return 3} *gen(){ "
        "yield* [1,2] } async am(){} } var z=new Z; return "
        "[z['m'+a](),z['g'+a],z[s](),Z.prototype[s].name,Z.prototype['m'+a].name,Object.getOwnPropertyDescriptor(Z.prototype,'g'+a).get.name,[...z.gen()].join(),z.am() "
        "instanceof Promise]"),
    "object_super": "var o={ __proto__:P.prototype, x:7, t(){ return [super.m(),super.p].join() } }; return [o.t(),o.p]",
    "object_super_in_a_getter": (
        "var o={ __proto__:P.prototype, x:7, t(){ return [super.m(),super.p].join() }, get p(){return "
        "'o'+super.p} }; return [o.t(),o.p]"),
    "nested_classes": (
        "class Z { #p=a; k(){ var self=this; return class Y { #p=2; both(){ return this.#p } } } } return "
        "new (new Z().k())().both()"),
    "loop_classes": (
        "var r=[]; for (let i=0;i<3;i++) r.push(class Z { static v=i; #q=i; g(){return this.#q} }); return "
        "r.map(k=>[k.v,new k().g()].join('')).join()"),
    "try_finally": (
        "class Z extends P { constructor(){ try { super(1); if(a) return; } finally { log.push('fin') } } } "
        "return new Z().x"),
    "tdz": (
        "try { var r=Z.name; class Z {} return r } catch(e) { return e.constructor.name }"),
    "self_in_static": (
        "class Z { static me=Z; static k=new Z(); v=3 } return [Z.me===Z,Z.k.v]"),
    "many_args": (
        "class Z extends P { constructor(){ super(1,2,3,4,5,...[6,7]) } } class Y extends P { "
        "constructor(a=1,...r){ super(a?r.length:0,a) } } new Z; return new Y(1,2,3).x"),
    "default_ctor_args": (
        "class Z extends P {} class Y extends Z { k=1 } return JSON.stringify(new Y(1,2,3))"),
    "getter_in_proto": (
        "class Z extends P { get p(){return 1} static get q(){return 2} static set q(v){log.push(v)} } "
        "Z.q=5; return [Z.q,new Z(1).p,Object.getOwnPropertyDescriptor(Z,'q').enumerable]"),
    "ctor_closure_this": (
        "class Z { constructor(){ this.f=()=>this; } } class Y extends P { constructor(){ super(1); "
        "this.f=()=>[this.x,new.target===Y] } } var z=new Z; return [z.f()===z,new Y().f()].join()"),
    "cond_super": (
        "class Z extends P { constructor(q){ q ? super(q) : super(0,q); } } return [new Z(1).x,new Z(0).x]"),
    "super_in_loop": (
        "class Z extends P { constructor(){ for (var i=0;i<3;i++) if (i==1) super(i); } } return new Z().x"),
    "async_gen_super": (
        "class Z extends P { *g(){ yield super.m(); yield this.x } async h(){ log.push(await super.m()) } } "
        "var z=new Z(4); z.h(); return [...z.g()]"),
}

# Array destructuring has no loop: the iterator calls are spelled out.
DESTRUCTURING_SAMPLES = {
    "defaults_and_holes": _logged("var [a, , b = 7, c = 8] = It(log, [1, 2, undefined], mode); return [a, b, c];"),
    "stops_early": _logged("var [a] = It(log, [1, 2], mode); return a;"),
    "rest": _logged("var [a, ...b] = It(log, [1, 2, 3], mode); return [a, b];"),
    "default_that_throws": _logged("var [a = null.x] = It(log, [undefined], mode); return a;"),
}


# desc(o, k): what a property is, and what its accessors are called.
DESCRIBE = """
function desc(o, k) {
  var d = Object.getOwnPropertyDescriptor(o, k);
  if (!d) return 'none';
  return [typeof d.get, typeof d.set, d.enumerable, d.configurable, d.writable, 'value' in d ? d.value : '-'];
}
"""

ACCESSOR_SAMPLES = {
    "getter_only": (
        "function f(a) { var o = {n: a, get g() { return this.n * 2; }}; o.n++; o.g = 100;"
        " return [o.g, desc(o, 'g'), Object.keys(o)]; }", ["4"]),
    "setter_only": (
        "function f(a) { var o = {set s(v) { this.n = v + 1; }, n: 0}; o.s = a; return [o.n, o.s, desc(o, 's'), Object.keys(o)]; }",
        ["4"]),
    "pair": (
        "function f(a) { var o = {get p() { return this.v; }, x: 1, set p(v) { this.v = [v]; }}; o.p = a;"
        " return [o.p, desc(o, 'p'), Object.keys(o)]; }", ["4"]),
    "computed_pair": (
        "function f(k) { var o = {get [k]() { return this.v; }, x: 1, set [k](v) { this.v = [v]; }}; o[k] = 3;"
        " return [o[k], desc(o, k), Object.keys(o)]; }", ["'p'", "7", "'x'", "-1.5", "null"]),
    "computed_setter_first": (
        "function f(k) { var o = {set [k](v) { this.v = [v]; }, get [k]() { return this.v; }}; o[k] = 3;"
        " return [o[k], desc(o, k)]; }", ["'p'"]),
    "computed_one_of_two": (
        "function f(k, j) { var o = {get [k]() { return 1; }, set [j](v) { this.v = v; }}; o[j] = 3;"
        " return [o[k], o.v, desc(o, k), desc(o, j)]; }", ["'p', 'q'", "'p', 'p'"]),
    "constant_then_computed": (
        "function f(k) { var o = {get a() { return 1; }, set [k](v) { this.v = v; }}; o.a = 5;"
        " return [o.a, o.v, desc(o, 'a')]; }", ["'a'", "'b'"]),
    "symbol_and_numeric_keys": (
        "function f(k) { var s = Symbol('d'), o = {get [s]() { return k; }, get 1() { return 'one'; }, set 1(v) { this.w = v; },"
        " get [2.5]() { return 'x'; }, get [Symbol.toStringTag]() { return 'Tag' + k; }};"
        " o[1] = 8; return [o[s], o[1], o.w, o[2.5], String(o), desc(o, s), desc(o, 2.5), Object.getOwnPropertySymbols(o).length]; }",
        ["3"]),
    "key_evaluation_order": (
        "function f(m) { var log = []; function K(n) { return {toString: function () { log.push('str' + n);"
        " if (n === m) throw new Error('key' + n); return 'k' + n; }}; }"
        " function k(n) { log.push('key' + n); return K(n); }"
        " try { var o = {get [k(1)]() { return 1; }, [k(2)]: log.push('val'), set [k(3)](v) {}, get [k(1)]() { return 2; }};"
        " return [log, Object.keys(o), o.k1]; } catch (e) { return [log, e.message]; } }", ["0", "1", "2", "3"]),
    "object_key_to_primitive": (
        "function f(a) { var s = Symbol('t'), k = {}; k[Symbol.toPrimitive] = function (hint) { return a ? s : hint; };"
        " var o = {get [k]() { return 'got'; }}; return [o[s], o.string, Object.keys(o)]; }", ["0", "1"]),
    "data_replaces_accessor": (
        "function f(k) { var o = {get a() { return 1; }, [k]: 2, get [k + 1]() { return 3; }, b: 4, 5: 6};"
        " return [desc(o, 'a'), desc(o, k), desc(o, 'b'), desc(o, 'b1'), desc(o, 5), Object.keys(o)]; }",
        ["'a'", "'b'", "'c'", "4"]),
    "accessor_replaces_data": (
        "function f(k) { var o = {a: 1, b: k, [k]: 2, get a() { return 'g'; }, get [k]() { return 'h'; }};"
        " return [o.a, o.b, desc(o, 'a'), desc(o, k), Object.keys(o)]; }", ["'a'", "'b'", "'c'"]),
    "inherited_accessors": (
        "function f(a) { var log = []; var p = {get x() { return 'px'; }, set y(v) { log.push(v); }};"
        " var o = {__proto__: p, x: a, y: a + 1}; var q = {__proto__: p}; q.y = 9;"
        " return [desc(o, 'x'), desc(o, 'y'), q.x, desc(q, 'y'), log]; }", ["4"]),
    "this_and_captures": (
        "function f(a) { var n = 0, o = {get c() { n++; return this === o ? n : 'other'; }, set c(v) { n = v + a; }};"
        " var r = [o.c, o.c]; o.c = 10; r.push(o.c, Object.create(o).c); return [r, n]; }", ["5"]),
    "primitive_receiver": (
        "function f(a) { 'use strict'; var o = {get t() { return typeof this; }};"
        " var g = Object.getOwnPropertyDescriptor(o, 't').get; return [g.call(a), g.call(undefined), o.t]; }", ["5", "'s'"]),
    "sloppy_receiver": (
        "function f(a) { var o = {get t() { return typeof this; }};"
        " var g = Object.getOwnPropertyDescriptor(o, 't').get; return [g.call(a), g.call(undefined) === typeof globalThis]; }", ["5"]),
    "conditional_and_loop": (
        "function f(n) { var r = []; for (var i = 0; i < n; i++) { let j = i; var o = {get [i % 2 ? 'a' : 'b']() { return j; }, a: i, c: 1};"
        " r.push(o); } return r.map(function (o) { return [o.a, o.b, desc(o, 'a'), desc(o, 'b')]; }); }", ["3"]),
    "method_read_from_getter_once": (
        "function f(a) { var n = 0, o = {get m() { n++; return function (x) { return [x, this === o]; }; }};"
        " var r = o.m(a); return [r, o.m(2, 3), n]; }", ["1"]),
    "yield_in_a_key": (
        "function f(a) { function* g() { var o = {get a() { return 1; }, get [yield 'k']() { return this.z; }, z: 3, [yield 'j']: 4};"
        " return [desc(o, 'a'), desc(o, 'x'), Object.keys(o)]; }"
        " var it = g(); return [it.next(), it.next('x'), it.next(a)]; }", ["'a'", "'x'", "'y'"]),
}

REST_SAMPLES = {
    "after_a_parameter": (
        "function f(a, ...args) { return [a, args, args.length, Array.isArray(args), f.length]; }",
        ["", "1", "1, 2", "1, undefined, 3, [4]"]),
    "alone": ("function f(...args) { args.push(0); return [args, f.length]; }", ["", "1, 2"]),
    "with_arguments": (
        "function f(a, b, ...args) { a = 9; args[0] = 'w'; return [a, b, args, arguments.length, arguments[0], arguments[2], [].slice.call(arguments)]; }",
        ["1", "1, 2, 3, 4"]),
    "unused_parameters": ("function f(a, b, c, ...args) { return [args, f.length]; }", ["1, 2", "1, 2, 3, 4"]),
    "reassigned_parameters": (
        "function f(a, ...args) { if (a) { a = args; args = [0]; } return [a, args]; }", ["0, 1", "1, 2, 3"]),
    "default_values": (
        "function f(a, b = a + 1, ...args) { return [a, b, args, f.length, arguments.length]; }",
        ["1", "1, undefined, 3", "1, 5, 6, 7"]),
    "default_values_only": (
        "function f(a) { function g(x, y = 2, z) { return [x, y, z]; } return [g(a), g(a, 1, 0), g.length, g(a, null)]; }", ["1"]),
    "destructured": (
        "function f(a, {b}, ...[c, d = 'dd']) { return [a, b, c, d, f.length]; }", ["1, {b: 2}, 3", "1, {b: 2}, 3, 4"]),
    "strict": (
        "function f(a, ...args) { return (function () { 'use strict'; return [a, args, this === undefined]; })(); }", ["1, 2, 3"]),
    "nested": (
        "function f(a, ...args) { function g(...inner) { return [args, inner, arguments.length, g.length]; }"
        " var h = (x, ...r) => [a, x, r, arguments.length, args, h.length]; return [g(), g(7, 8), h(5, 6, 7), h()]; }",
        ["1", "1, 2, 3"]),
    "in_methods": (
        "function f(a) { var o = {k: a, m(x, ...r) { return [this.k, x, r]; }, get g() { return function (...q) { return q; }; }};"
        " return [o.m(1, 2, 3), o.g(4, 5), o.m.length]; }", ["1"]),
    "generator": (
        "function f(a, b) { function* g(x, ...r) { r.push(x); var y = yield r; yield [y, r, arguments.length, this === undefined]; }"
        " var i = g(a, b, 3), j = g(); return [i.next(), i.next('s'), i.next(), j.next(), j.next(), g.length]; }", ["1, 2"]),
    "generator_with_defaults": (
        "function f(a) { function* g(x, y = x, ...r) { yield [x, y, r]; } return [g(a).next(), g(a, 1, 2, 3).next(), g.length]; }", ["5"]),
}


# reads(log, v, fail): an object that logs what is read from it.
SOURCES = ITERABLE + DESCRIBE + """
var sym = Symbol('sym');
function reads(log, v, fail) {
  var o = {b: v, get a() { log.push('a'); return v; }, 2: 'two',
           get c() { log.push('c'); if (fail) throw new Error('c'); return 3; }};
  o[sym] = 'sym';
  Object.defineProperty(o, 'hidden', {get: function () { log.push('hidden'); }});
  Object.defineProperty(o, '__proto__', {value: {z: 1}, enumerable: true});
  return o;
}
function proxy(log, target) {
  var h = {};
  ['ownKeys', 'getOwnPropertyDescriptor', 'get'].forEach(function (t) {
    h[t] = function (o, k) { log.push(t + String(k)); return Reflect[t](o, k); };
  });
  return new Proxy(target, h);
}
function show(o) {
  return Reflect.ownKeys(o).map(function (k) { return [String(k), desc(o, k)]; })
    .concat(Object.getPrototypeOf(o) === Object.prototype);
}
function args() { return [this === undefined || this === globalThis ? 'none' : this.v, [].slice.call(arguments)]; }
args.apply = args.call = function () { return 'own'; };
function C(a, b) { this.a = a; this.b = b; this.n = arguments.length; this.made = new.target === C; }
"""

# Bodies of f(mode), with a `log`: see _logged().
SPREAD_SAMPLES = {
    "array": "var it = It(log, ['a', 'b'], mode); return [[0, ...it, 1], [...it], [...it, ...it, 2]];",
    "array_with_holes": (
        "var e = [], l = [0, , 2], x = [, ...e], y = [, ...l, , ...l, ,], z = [...e, , ,], w = [1, , ...It(log, [7], mode), ,];"
        " return [x, y, z, w].map(function (v) { return [v.length, Object.keys(v), v]; });"),
    "not_iterable": (
        "return [null, undefined, 5, {}, {length: 1}].map(function (v) {"
        " try { return [1, ...v]; } catch (e) { return e instanceof TypeError; } });"),
    "string_and_arguments": "return (function () { return [...'a\\u{1F600}b', ...arguments, args(...arguments)]; })(1, 2);",
    "array_iterator_is_patched": (
        "var p = Object.getPrototypeOf([][Symbol.iterator]()), next = p.next, v = [1, 2], s = [3];"
        " s[Symbol.iterator] = function () { log.push('own'); return [8, 9].values(); };"
        " p.next = function () { log.push('patched'); return next.call(this); };"
        " try { return [[0, ...v], args(...v), [...s], args(1, ...s), args(...s, 2)]; } finally { p.next = next; }"),
    "call": (
        "var it = It(log, ['a', 'b'], mode);"
        " return [args(...it), args(1, ...it), args(...it, 1), args(...it, ...it), args(...[, 1])];"),
    "call_of_a_local": "var g = args, it = It(log, [1], mode); return (function (h) { return [h(...it), g(0, ...it, h(...it))]; })(g);",
    "method": (
        "var it = It(log, [1, 2], mode), o = {v: 'o', get m() { log.push('m'); return args; }}, k = 'm';"
        " return [o.m(...it), o.m(0, ...it), o.m(...it, 3), o[k](...it), o[(log.push('k'), k)](log.push('arg'), ...it)];"),
    "method_replaced_by_its_arguments": (
        "var o = {v: 'o', m: args}, it = {};"
        " it[Symbol.iterator] = function () { o.m = function () { return 'new'; }; return [1, 2].values(); };"
        " return [o.m(...it), o.m(...it)];"),
    "getter_that_changes_an_argument": (
        "var v = [1], o = {v: 'o', get m() { v = [2, 3]; return args; }};"
        " var r = o.m(...v); v = [4]; return [r, o.m(0, ...v), v];"),
    "iterator_that_changes_a_variable": (
        "var g = args, w = 1, it = {}; it[Symbol.iterator] = function () { g = null; w++; return [w].values(); };"
        " return [g(w, ...it, w), w, [w, ...it, w, ...it]];"),
    "new": (
        "var it = It(log, ['a', 'b'], mode), n = {C: C}, P = function () { return {own: arguments.length}; };"
        " return [new C(...it), new C(0, ...it), new C(...it, 5), new n.C(...it), new P(...it), new C(...[]) instanceof C];"),
    "not_a_function": (
        "var o = {}, u, it = It(log, [1], mode), r = [];"
        " [function () { u(...it); }, function () { o.m(...it); }, function () { new u(...it); },"
        " function () { new o(...it); }, function () { u.m(...it); }].forEach(function (g) {"
        " try { g(); } catch (e) { r.push(e instanceof TypeError); } }); return r;"),
    "caught_half_way": (
        "var x = 'before', it = It(log, [1, 2, 3], mode);"
        " try { x = [0, ...it, log.push('after')]; } catch (e) { log.push(e.message); }"
        " try { x = args(x, ...it); } catch (e) { return ['caught', x]; } return x;"),
    "object": (
        "var o = reads(log, 'v'); return [show({...o}), show({b: 0, ...o}), show({...o, b: 1, a: 2}),"
        " show({...o, x: 1, ...o}), show({b: 1, z: 2, ...{b: 3, c: 4}})];"),
    "object_sources": (
        "return [null, undefined, 'ab', 7, [1, , 3], Object('x'), function () {}, sym].map(function (v) {"
        " return show({x: 1, ...v}); });"),
    "object_getter_throws": "var x = 'before'; try { x = {k: 1, ...reads(log, 1, mode === 1)}; } catch (e) { return [x, e.message]; } return show(x);",
    "object_over_accessors": (
        "var o = reads(log, 'v'); return [show({get a() { return 1; }, set b(v) { log.push('set'); }, ...o}),"
        " show({...o, get a() { return 1; }}), show({a: 1, ...o, set a(v) {}})];"),
    "object_with_a_parent": (
        "var p = {set a(v) { log.push('set'); }, set x(v) { log.push('set x'); }}, o = reads(log, 'v');"
        " return [show({__proto__: p, ...o, x: 1}), show({...o, __proto__: p, x: 1}), show({y: 1, __proto__: 5, ...o}),"
        " show({y: 1, __proto__: null, ...o}), Object.getPrototypeOf({y: 1, __proto__: p}) === p];"),
    "proto_as_a_key": (
        "var k = '__proto__'; return [show({['__proto__']: 1, ...null}), show({[k]: 2}), show({a: 1, [k]: 3, ...{b: 1}}),"
        " show({[k + '']: 4, [mode]: 5})];"),
    "object_kept_elsewhere": "var a, b = a = {x: 1, ...{y: 2}}, c = {...a}; a.z = 3; return [a === b, a, b, c];",
    "object_proxy": (
        "var p = proxy(log, {a: 1, b: 2, 3: 4}), {a, ...r} = p; return [{...p}, a, r];"),
    "object_rest": (
        "var o = reads(log, 'v'), k = ['a', 2, sym, '__proto__'][mode], {b, [k]: w, ...r} = o, {...all} = o;"
        " return [b, w, show(r), show(all)];"),
    "object_rest_with_defaults": (
        "var {a = 1, toString: t, zz = log.push('zz'), ...r} = reads(log, undefined, mode === 1); return [a, typeof t, zz, show(r)];"),
    "object_rest_sources": (
        "return [null, undefined, 'ab', 7, [1, , 3]].map(function (v) {"
        " try { var {0: x, ...r} = v; return [x, show(r)]; } catch (e) { return e instanceof TypeError; } });"),
    "object_rest_of_null": (
        "var {...r} = [null, undefined, 'ab', 7][mode]; return show(r);"),
    "rest_as_a_parameter": "return (function ({a, ...r}, [x, ...y]) { return [a, show(r), x, y]; })(reads(log, 1), It(log, [1, 2], mode));",
    "generator": (
        "function* g(log, it) { var x = [yield 1, ...it, yield 2]; var o = {a: yield 3, ...reads(log, 1), b: yield 4};"
        " return [x, show(o), args(yield 5, ...it)]; }"
        " var i = g(log, It(log, ['i'], mode)), r = [], s; do { s = i.next(r.length); r.push(s.value); } while (!s.done); return r;"),
}


def _run_js(exe, code, calls, path):
    # Warnings about undeclared registers go to stderr; stdout is what matters.
    # `f` is a global for the bytecode, which reads it as globalThis.f.
    path.write_text(code + "\nglobalThis.f = f;\n" + "\n".join(f"print(JSON.stringify(f({c})));" for c in calls))
    r = subprocess.run([exe, str(path)], capture_output=True, text=True, timeout=5)
    assert r.returncode == 0, r.stderr + "\n" + code
    return r.stdout.splitlines()


def _decompile(exe, source, opt, tmp_path, nested=False, flags=(), clean=False):
    src, hbc = tmp_path / "sample.js", tmp_path / "sample.hbc"
    src.write_text(source + "\nglobalThis.f = f;\n")
    subprocess.run([exe, opt, *flags, "-emit-binary", "-out", str(hbc), str(src)], check=True, timeout=60)
    f = _libhbc.HBCFile.open(str(hbc))
    index = next(i for i, fn in enumerate(f.functions()) if fn.name == "f")
    return f.decompile(index, nested=nested, clean=clean)


def _check(version, opt, source, calls, tmp_path, nested=False, prelude="", flags=()):
    exe = _hermes(version)
    code = _decompile(exe, source, opt, tmp_path, nested, flags)
    assert "unstructured region" not in code, code
    expected = _run_js(exe, prelude + source, calls, tmp_path / "original.js")
    assert len(expected) == len(calls)
    assert _run_js(exe, prelude + code, calls, tmp_path / "decompiled.js") == expected, code
    clean = _decompile(exe, source, opt, tmp_path, nested, flags, clean=True)
    assert _run_js(exe, prelude + clean, calls, tmp_path / "clean.js") == expected, clean
    return code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_same_behaviour(version, sample, opt, tmp_path):
    _check(version, opt, *SAMPLES[sample], tmp_path)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", NESTED_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_same_behaviour_nested(version, sample, opt, tmp_path):
    _check(version, opt, *NESTED_SAMPLES[sample], tmp_path, nested=True)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", FOR_OF_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_for_of(version, sample, opt, tmp_path):
    code = _check(version, opt, FOR_OF_SAMPLES[sample], _MODES, tmp_path, nested=True, prelude=ITERABLE)
    assert re.search(r"for \(\w+ of \w+\)", code) and "Symbol.iterator" not in code, code


# Bodies of a generator over an iterator that logs: it must be closed as often.
GENERATOR_FOR_OF_SAMPLES = {
    "yield_each": "for (var x of It(log, [1, 2, 3], a)) { yield x; }",
    "break": "for (var x of It(log, [1, 2, 3], a)) { if (x > 1) break; log.push(yield x); } yield 9;",
    "stores_what_is_sent": "var y; for (var x of It(log, [1, 2, 3], a)) { y = yield x; if (y !== 1) break; } yield y;",
    "copies_in_the_header": (
        "var d = 'q'; for (let x of It(log, [9, 2, 'z'], a)) { log.push(x); if (log.length > 6) break;"
        " d = String(yield [d, x]); } yield d;"),
    "value_kept_across_turns": (
        "var p, q = 'q'; for (var x of It(log, [1, 2, 'z'], a)) { if (a) continue; p = String(x); if (x === 2) q = p; }"
        " q = yield [q, p]; return q;"),
    "nested": (
        "outer: for (var x of It(log, [1, 2], a)) { for (var y of It(log, ['p', 'q'], a)) {"
        " if (x === 2) continue outer; yield [x, y]; } }"),
    "inside_try": (
        "try { for (var x of It(log, [1, 2, 3], a)) { yield x; if (x === 2) throw new Error('b'); } }"
        " catch (e) { log.push(e.message); yield 'c'; }"),
}


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", GENERATOR_FOR_OF_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_for_of_in_a_generator(version, sample, opt, tmp_path):
    body = GENERATOR_FOR_OF_SAMPLES[sample]
    source = f"function f(a) {{ return drive(function (log) {{ return (function* () {{ {body} }})(); }}); }}"
    code = _check(version, opt, source, _MODES, tmp_path, nested=True, prelude=ITERABLE + _DRIVE)
    assert len(re.findall(r"for \(\w+ of \w+\)", code)) == body.count(" of "), code
    assert "Symbol.iterator" not in code, code


# Constructors that may read `this` before super(), or not call it, or twice.
UNINITIALIZED_THIS = {
    "only_sometimes": "if (a) super(1); this.y = 2;",
    "never_read": "if (a) super(1);",
    "through_an_arrow": "var h = () => this; if (a) log.push(h().x); super(1); log.push(h().x);",
    "caught": "try { this.x = 1; } catch (e) { log.push(e.name); } super(2); log.push(this.x);",
    "twice": "super(1); try { if (a) super(2); } catch (e) { log.push(e.name); } log.push(this.x);",
    "undefined_is_a_value": "var v; if (a) v = 1; super(v); log.push(this.x === undefined);",
}


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", UNINITIALIZED_THIS)
@pytest.mark.parametrize("version", VERSIONS[3:])
def test_this_before_super(version, sample, opt, tmp_path):
    source = f"""function f(a) {{
      var log = [];
      class A {{ constructor(x) {{ log.push('A'); this.x = x; }} }}
      class B extends A {{ constructor() {{ {UNINITIALIZED_THIS[sample]} }} }}
      try {{ log.push(new B()); }} catch (e) {{ log.push(e.name + ': ' + e.message); }}
      return log;
    }}"""
    code = _check(version, opt, source, ["0", "1"], tmp_path, nested=True)
    assert "/* " not in code, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS[3:])
def test_let_before_its_declaration(version, opt, tmp_path):
    """Hermes checks it only when asked to, and refuses to compile the obvious cases."""
    source = """function f(a) {
      var log = [], h = () => y, set = () => { z = 7; };
      try { if (a) log.push(h()); } catch (e) { log.push(e.message); }
      try { if (a === 1) set(); } catch (e) { log.push(e.message); }
      let y = 5, z;
      log.push(h(), z); set(); log.push(z);
      return log;
    }"""
    flags = ["-Xes6-block-scoping", "-Xenable-tdz"]
    out, code = _run_both(version, opt, source, ["f(0)", "f(1)", "f(9)"], tmp_path, flags, flags)
    assert "uninitialized" in out[0] and out[0] == out[1], code


def _run_both(version, opt, source, calls, tmp_path, flags, run_flags):
    """Output of the original, compiled with `flags`, and of the decompiled code."""
    exe = _hermes(version)
    js, hbc = tmp_path / "a.js", tmp_path / "a.hbc"
    js.write_text(source + "\nglobalThis.f = f;\n")
    subprocess.run([exe, opt, *flags, "-emit-binary", "-out", str(hbc), str(js)], check=True)
    f = _libhbc.HBCFile.open(str(hbc))
    index = next(i for i, fn in enumerate(f.functions()) if fn.name == "f")
    code, clean = f.decompile(index, nested=True, clean=False), f.decompile(index, nested=True, clean=True)
    out = []
    for text, how in ((source, flags), (code, run_flags), (clean, run_flags)):
        js.write_text(text + f"\nglobalThis.f = f; print(JSON.stringify([{', '.join(calls)}]));")
        out.append(subprocess.run([exe, "-O0", *how, str(js)], capture_output=True, text=True, timeout=5).stdout)
    assert out[0]
    assert out[2] == out[1], clean
    return out[:2], code


# Functions made in a loop that keep the variables of their own turn.
LOOP_SCOPES = {
    "let": "for (let i = 0; i < 3; i++) { let v = i * 2; made.push(() => [i, v++]); }",
    "changed_by_the_closure": "for (let i = 0; i < 3; i++) { made.push(() => i++); }",
    "for_in": "for (const k in {x: 1, y: 2}) { let v = k + a; made.push(() => k + v); }",
    "for_of": "for (const k of [1, 'z']) { if (a) continue; made.push(() => k); }",
    "nested": "for (let i = 0; i < 2; i++) for (let j = 0; j < 2; j++) { let v = i + j; made.push(() => [i, j, v++]); }",
    "nested_functions": "for (let i = 0; i < 3; i++) { made.push(function () { return (() => i++)(); }); }",
    "switch_and_try": (
        "for (let i = 0; i < 4; i++) { let v; try { switch (i) { case 0: v = 'a'; break; case 1: throw 5;"
        " default: v = i; } } catch (e) { v = 'c' + e; } made.push(() => v); }"),
    "used_after_the_loop": (
        "for (let i = 0; i < 3; i++) { let v = i; made.push(() => v++); if (i > a) { made[0]();"
        " return [v, made.map(q => q()), v]; } }"),
    "babel_loop": (
        "var one = function (i) { var v = i * 2; made.push(function () { return v++; }); if (i > a) return 1; };"
        " for (var i = 0; i < 4; i++) { if (one(i)) break; }"),
    "called_in_place": "for (var i = 0; i < 3; i++) (function (v) { made.push(function () { return v++; }); })(i);",
}


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("flags", [[], ["-Xes6-block-scoping"]], ids=["default", "block-scoping"])
@pytest.mark.parametrize("sample", LOOP_SCOPES)
@pytest.mark.parametrize("version", VERSIONS[3:])
def test_loop_scopes(version, sample, flags, opt, tmp_path):
    source = f"""function f(a) {{
      var made = [];
      {LOOP_SCOPES[sample]}
      return [made.map(q => q()), made.map(q => q())];
    }}"""
    out, code = _run_both(version, opt, source, ["f(0)", "f(1)"], tmp_path, flags, ["-Xes6-block-scoping"])
    assert out[0] == out[1] and "shown here as shared" not in code, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS[3:])
def test_loop_scopes_in_a_generator(version, opt, tmp_path):
    """The scope of each turn is reached through the ones the generator keeps in slots."""
    source = """function f(a) {
      function* g() {
        var b = a, made = [];
        for (const k of [1, 2]) { let v = k; made.push(() => [k, v++, b]); yield v; b++; }
        for (let i in {x: 1, y: 2}) { made.push({get p() { return [i, b]; }}); b = yield i; }
        return made.map(q => typeof q === 'function' ? q() : q.p);
      }
      var it = g(), out = [], r;
      do { r = it.next(out.length); out.push(r.value); } while (!r.done);
      return out;
    }"""
    flags = ["-Xes6-block-scoping"]
    out, code = _run_both(version, opt, source, ["f(3)"], tmp_path, flags, flags)
    assert out[0] == out[1] and "envSlot_" not in code, code


@pytest.mark.parametrize("version", VERSIONS[3:])
def test_call_that_never_returns(version, tmp_path):
    """The compiler puts a catch right after the call: the call doesn't run into it."""
    source = """function f(a) {
      var log = [];
      class A { constructor(x) { this.x = x; } }
      class C extends A {
        #m(n) { log.push(n); return this.#m(n + 1); }
        constructor(w) { try { super(w); } finally { log.push('fin'); } this.#m(a); }
      }
      try { new C(3); } catch (e) { return [log[0], log[1], log.length > 9, e instanceof RangeError]; }
    }"""
    _check(version, "-O", source, ["1"], tmp_path, nested=True)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", GENERATOR_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_generator(version, sample, opt, tmp_path):
    code = _check(version, opt, *GENERATOR_SAMPLES[sample], tmp_path, nested=True, prelude=ITERABLE + _DRIVE)
    # Not as the state machine v98+ compiles it to.
    assert "function*" in code and "yield" in code and "(step)" not in code, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version, sample", [
    pytest.param(*version.values, sample, marks=version.marks, id=f"{version.values[0]}-{sample}")
    for version in VERSIONS[3:] for sample in CLASS_SAMPLES
    if (*version.values, sample) != (98, "object_super_in_a_getter")])  # crashes the compiler
def test_class(version, sample, opt, tmp_path):
    source = f"function f(a) {{ return logged(function () {{ {CLASS_SAMPLES[sample]} }}); }}"
    code = _check(version, opt, source, ["0", "1", "2"], tmp_path, nested=True, prelude=CLASS_BASE)
    _no_vm_helpers(code)
    raw = r"/\* (Create|LoadParent|CallWith|Private|\w+PrivateBySym|\w+WithReceiver|ThrowIf)\w*"
    assert not re.search(raw, code), code


@pytest.mark.parametrize("version", VERSIONS[3:])
def test_yield_star_after_a_folded_test(version, tmp_path):
    """v98 -O moves what is left of `n instanceof K` ahead of the dispatch of the generator."""
    source = """function f(a) { return drive(function (log) { return (function* () {
      try {
        var C = class C extends (log.push('h'), Object) { constructor() { return 'x'; } };
        var n = new C();
        log.push(n instanceof C);
      } catch (e) { log.push(yield* It(log, [1], a)); }
    })(); }); }"""
    code = _check(version, "-O", source, ["0", "1"], tmp_path, nested=True, prelude=ITERABLE + _DRIVE)
    assert "yield*" in code and "HermesBuiltin" not in code, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS[3:])
def test_failed_store_through_super(version, opt, tmp_path):
    """The VM ignores some of the stores that the language says must throw."""
    source = """function f(parent, own, how) {
      var kinds = {none: null, data: {value: 1, writable: true, configurable: true}, fixed: {value: 1},
                   setter: {set(v) {}, configurable: true}, getter: {get() { return 1; }, configurable: true}};
      function make(kind) { var o = {}; if (kinds[kind]) Object.defineProperty(o, 'k', kinds[kind]); return o; }
      class K { named(v) { super.k = v; } computed(v, k) { super[k] = v; } }
      Object.setPrototypeOf(K.prototype, make(parent));
      return ['named', 'computed'].map(function (method) {
        var self = how === 'primitive' ? 5 : make(own);
        if (how === 'frozen') Object.freeze(self);
        if (how === 'proxy') self = new Proxy(self, {});
        var result = 'ok';
        try { K.prototype[method].call(self, 7, 'k'); } catch (e) { result = e.name; }
        return result + JSON.stringify(Object.getOwnPropertyDescriptor(Object(self), 'k'));
      });
    }"""
    kinds = ["none", "data", "fixed", "setter", "getter"]
    calls = [f"'{parent}', '{own}', '{how}'" for parent in kinds for own in kinds
             for how in ("plain", "frozen", "primitive", "proxy")]
    _check(version, opt, source, calls, tmp_path, nested=True)


@pytest.mark.skipif(_hermes(99) is None, reason="no hermes for HBC 99")
def test_class_is_written_as_one(tmp_path):
    source = """function f(a) {
      class A { constructor(x) { this.x = x; } }
      class B extends A { #p = 1; constructor(...r) { super(...r, 2); this.y = this.#p; } }
      return new B(a);
    }"""
    exe = _hermes(99)
    code = _decompile(exe, source, "-O", tmp_path, nested=True)
    assert re.search(r"= class A \{\s+constructor\(param_0\)", code), code
    assert re.search(r"= class B extends r\d+ \{\s+constructor\(\.\.\.param_0\)", code), code
    assert "super(..." in code and "#p" in code and "new.target" not in code, code

    f = _libhbc.HBCFile.open(str(tmp_path / "sample.hbc"))
    names = [fn.name for fn in f.functions()]
    created = {names[site.callee_index] for site in f.call_graph() if site.mnemonic.endswith("Class")}
    assert created == {"A", "B"}


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", DESTRUCTURING_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_array_destructuring(version, sample, opt, tmp_path):
    _check(version, opt, DESTRUCTURING_SAMPLES[sample], _MODES, tmp_path, nested=True, prelude=ITERABLE)


def _no_vm_helpers(code):
    """No raw instruction, and no call to a builtin that JS can't reach."""
    assert "HermesBuiltin" not in code, code
    assert "copyRestArgs" not in code and "setFunctionName" not in code, code
    assert "GetterSetter" not in code and "ToPropertyKey" not in code, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", ACCESSOR_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_accessors(version, sample, opt, tmp_path):
    _no_vm_helpers(_check(version, opt, *ACCESSOR_SAMPLES[sample], tmp_path, nested=True, prelude=DESCRIBE))


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", REST_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_rest_parameters(version, sample, opt, tmp_path):
    code = _check(version, opt, *REST_SAMPLES[sample], tmp_path, nested=True)
    _no_vm_helpers(code)
    assert sample == "default_values_only" or re.search(r"\.\.\.param_\d+\) \{", code), code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_strict_function_with_a_rest_parameter(version, opt, tmp_path):
    """Such a function can't contain "use strict" itself."""
    source = '"use strict"; function f(a, b = 2, ...args) { return [a, b, args, f.length, this === undefined]; }'
    code = _check(version, opt, source, ["1", "1, undefined, 3, 4"], tmp_path, nested=True)
    assert '"use strict"' in code and "...param_2" in code, code


@pytest.mark.skipif(_hermes(99) is None, reason="no hermes for HBC 99")
@pytest.mark.parametrize("opt", ["-O", "-O0"])
def test_names_of_computed_accessors(opt, tmp_path):
    """v99 names them at run time, through HermesBuiltin.setFunctionName."""
    source = ("function f(k) { var s = Symbol('d'), n = Symbol(), o = {get [k]() {}, set [k](v) {}, get [s]() {}, set [n](v) {}};"
              " var d = Object.getOwnPropertyDescriptor; return [d(o, k).get.name, d(o, k).set.name, d(o, s).get.name,"
              " d(o, n).set.name, d(d(o, k).get, 'name')]; }")
    _no_vm_helpers(_check(99, opt, source, ["'p'", "4"], tmp_path, nested=True))


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_rest_that_overlaps_a_parameter(version, opt, tmp_path):
    """No `...args` can express it (only a patched file does this): `arguments` can."""
    exe, calls = _hermes(version), ["1, 2, 3, 4", "1", ""]
    source = "function f(a, b, ...args) { a = [a]; return [a, b, args]; }"
    prints = "".join(f"print(JSON.stringify(f({c})));" for c in calls)
    _decompile(exe, source + prints, opt, tmp_path)
    path = tmp_path / "sample.hbc"
    f = _libhbc.HBCFile.open(str(path))
    index = next(i for i, fn in enumerate(f.functions()) if fn.name == "f")
    load = [i for i in f.disasm(index) if i.mnemonic == "LoadConstUInt8" and i.operands[1].u32 == 2]
    assert len(load) == 1
    data = bytearray(path.read_bytes())
    at = f.functions()[index].offset + load[0].offset + 2
    assert data[at] == 2
    data[at] = 1  # copy from the second argument on
    data[-20:] = hashlib.sha1(data[:-20]).digest()
    path.write_bytes(data)
    r = subprocess.run([exe, str(path)], capture_output=True, text=True, timeout=5)
    assert r.returncode == 0 and r.stdout.splitlines()[0] == "[[1],2,[2,3,4]]", r
    code = _libhbc.HBCFile.open(str(path)).decompile(index, nested=True)
    assert _run_js(exe, code, calls, tmp_path / "decompiled.js") == r.stdout.splitlines(), code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_object_rest(version, opt, tmp_path):
    _check(version, opt, *OBJECT_REST, tmp_path, nested=True)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("sample", SPREAD_SAMPLES)
@pytest.mark.parametrize("version", VERSIONS)
def test_spread(version, sample, opt, tmp_path):
    _no_vm_helpers(_check(version, opt, _logged(SPREAD_SAMPLES[sample]), _MODES, tmp_path, nested=True, prelude=SOURCES))


@pytest.mark.parametrize("version", VERSIONS)
@pytest.mark.parametrize("body,shown", [
    ("return [0, x, ...a];", r"= \[0, \w+, \.\.\.\w+\]"),
    ("return x(1, ...a);", r"= \w+\(1, \.\.\.\w+\)"),
    ("return x.m(...a);", r"= \w+\.m\(\.\.\.\w+\)"),
    ("return new x(...a);", r"= new \w+\(\.\.\.\w+\)"),
    ("return {...a};", r"= \{\.\.\.\w+\}"),
])
def test_readable_spread(version, body, shown, tmp_path):
    code = _decompile(_hermes(version), "function f(x, a) { %s }" % body, "-O", tmp_path, nested=True)
    assert re.search(shown, code) and "Reflect" not in code and "reduce" not in code, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_arguments_passed_on(version, opt, tmp_path):
    """v98+ -O calls HermesBuiltin.applyArguments when `apply` is the usual one."""
    source = "function f(g, a) { g = g || args; a = 0; return g.apply(this, arguments); }"
    calls = ["", "args", "function () { return [].slice.call(arguments); }, 2, 3", "Math.max, 2"]
    _no_vm_helpers(_check(version, opt, source, calls, tmp_path, nested=True, prelude=SOURCES))


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_object_literal_with_a_parent(version, opt, tmp_path):
    _check(version, opt, *OBJECT_PARENT, tmp_path, nested=True)


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_dense_switch(version, opt, tmp_path):
    _check(version, opt, *DENSE_SWITCH, tmp_path)


def test_yield_keeps_the_sent_value(tmp_path):
    exe = _hermes(96)
    if exe is None:
        pytest.skip("no hermes for HBC 96")
    src, hbc = tmp_path / "gen.js", tmp_path / "gen.hbc"
    src.write_text("function* g(a) { var x = yield a; var y = yield x * 2; return x + y; }\nglobalThis.g = g;\n")
    subprocess.run([exe, "-O", "-emit-binary", "-out", str(hbc), str(src)], check=True, timeout=60)
    f = _libhbc.HBCFile.open(str(hbc))
    code = next(c for c in (f.decompile(i, clean=False) for i in range(len(f.functions()))) if "function*" in c)
    assert len(re.findall(r"^\s*\S+ = yield \S+;$", code, re.M)) == 2, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_string_switch(version, opt, tmp_path):
    _check(version, opt, *STRING_SWITCH, tmp_path)


@pytest.mark.skipif(_hermes(98) is None, reason="no hermes for HBC 98")
def test_undefined_in_a_v98_literal_does_not_shift_the_rest(tmp_path):
    """Tag 6 of a literal buffer is `undefined` from v98 on, not a string."""
    code = _decompile(_hermes(98), "function f() { return {a: 1, b: undefined, c: 'end'}; }", "-O", tmp_path)
    assert '{"a": 1, "b": undefined, "c": "end"}' in code


@pytest.mark.skipif(_hermes(98) is None, reason="no hermes for HBC 98")
@pytest.mark.parametrize("sample,opcode", [(DENSE_SWITCH, "UIntSwitchImm"), (STRING_SWITCH, "StringSwitchImm")])
def test_patcher_refuses_a_v98_jump_table(sample, opcode, tmp_path):
    """Module can't relocate a jump table, whatever the opcode is called."""
    exe, (source, _) = _hermes(98), sample
    _decompile(exe, source, "-O", tmp_path)
    f = _libhbc.HBCFile.open(str(tmp_path / "sample.hbc"))
    index = next(i for i, fn in enumerate(f.functions()) if fn.name == "f")
    assert any(i.mnemonic == opcode for i in f.disasm(index))
    from cli.project import _ir_from_disasm
    by_mn = {d.mnemonic: d for d in _libhbc.opcode_table(98)}
    with pytest.raises(ValueError, match="SwitchImm"):
        _ir_from_disasm(f.disasm(index), by_mn)


@pytest.mark.parametrize("name", ["returnCode", "breakAt", "continueFrom"])
@pytest.mark.parametrize("version", VERSIONS[:3])  # v98+ debug info has no names of variables
def test_variable_named_like_a_jump(version, name, tmp_path):
    """`returnCode = 1` at the end of a branch was taken for a `return`: the other
    branch, written without `else`, then ran too."""
    source = f"""function f(a) {{ var {name} = 0;
      (function (x) {{ if (x) {{ fill(1); {name} = 1; }} else {{ fill(2); {name} = 2; }} }})(a);
      return (function () {{ return {name}; }})(); }}"""
    code = _check(version, "-O0", source, ["0", "1"], tmp_path, nested=True,
                  prelude="function fill(x) { return x; }\n", flags=["-g"])
    assert f"{name} = " in code, code


@pytest.mark.parametrize("nested", [False, True])
@pytest.mark.parametrize("version", VERSIONS)
def test_control_character_in_a_regexp(version, nested, tmp_path):
    """U+0001 used to stand for a line break of a template literal, and became one."""
    source = "function f(a) { return /^\x01$/.test(a); }"
    assert "\x01" in source
    _check(version, "-O", source, ['"\\x01"', '"1"'], tmp_path, nested=nested)


# What the clean view must not get wrong: values that change between the place where
# a register gets them and the one where it is used.
CLEAN_SAMPLES = {
    "swapped": ("function f(a, b) { var t = a; a = b; b = t; return [a, b, t]; }", ["1, 2"]),
    "changed_by_the_loop": (
        "function f(n) { var last = 0, all = []; while (n > 0) { var old = last; last = n; n--; all.push(old, last); }"
        " return all; }", ["0", "3"]),
    "used_in_the_catch": (
        "function f(g) { var at = 'start'; try { at = 'one'; g && g.x.y; at = 'two'; null.z; at = 'three'; }"
        " catch (e) { return at; } return at; }", ["0", "{}", "{x: 1}"]),
    "sloppy_arguments": (
        "function f(a) { var before = a; arguments[0] = 'new'; var x = a; a = 'last'; return [before, arguments[0], a]; }",
        ["1", ""]),
    "constant_operands": (
        "function f(a) { var n = -5, s = 'x-y', z = 0; return [a - n, -n, (7).toFixed(1), s.length, s[z], 2 ** n,"
        " typeof s, a[s], [n][z], `${z}`, void z]; }", ["1", "{'x-y': 3}"]),
    "unused_results": (
        "function f(a) { var log = [], o = {get x() { log.push('x'); return 1; }}, p = o.x; p = log.push('call');"
        " p = new (function () { log.push('new'); })(); p = {}; p = `${{toString() { log.push('text'); return ''; }}}`;"
        " if (a) { p = o.x; } else { p = 3; } return log; }", ["0", "1"]),
    "read_by_a_later_turn": (
        "function f(n) { var a = 1, b = 2, c = 3, out = []; for (var i = 0; i < n; i++) { out.push(c); c = b; b = a; a = i * 7;"
        " if (i === 3) { a = 'skipped'; continue; } if (i === 6) { b = 'left'; break; } } return [out, b]; }", ["0", "2", "9"]),
    "written_before_a_throw": (
        "function f(g) { var at = 'start', n = 0; for (var i = 0; i < 4; i++) { try { at = 'a' + i; if (i === 1) g.x.y;"
        " try { at = 'b' + i; null.z; } catch (e) { at = 'c' + i; if (i === 2) throw e; at = 'd' + i; } }"
        " catch (e) { n += at.length; g = {x: at}; } } return [at, n, g]; }", ["0", "{}", "{x: 1}"]),
    "constants_around_loops": (
        "function f(n) { var k = 'k', step = 2, seen = [], x = n; do { if (x === 5) { x = 1; step = 3; continue; }"
        " var y = x; x -= step; seen.push(k + y); if (x < -4) { k = 'end'; break; } } while (x > 0);"
        " for (var p in {a: 1, b: 2}) { var q = p; p = k; seen.push(q, p, step); } return [seen, k, x, y]; }",
        ["0", "5", "8", "-9"]),
    "copies_in_a_switch": (
        "function f(a, b) { var x = b, y = 'y'; switch (a) { case 0: x = 'zero'; case 1: y = x; b = 1; break;"
        " case 2: return [x, y]; case 3: y = 3; default: x = y; } return [a, b, x, y]; }",
        ["0, 9", "1, 9", "2, 9", "3, 9", "4, 9"]),
    "order_of_effects": (
        "function f(t) { var log = [], o = {}, n = 0; ['a', 'b', 'c'].forEach((k) => Object.defineProperty(o, k,"
        " {get() { log.push(k); if (k === t) throw k; return {valueOf() { log.push('v' + k); return n++; }}; }, set(v) { log.push('=' + k); }}));"
        " var id = (x) => { log.push(x); return x; };"
        " try { var x = o.a, y = o.b; log.push(y + x); o.c = o.b - o.a; var z = o.c; id('call'); log.push(z < x, [id(1), o.a * 1, id(2)]);"
        " var k = id('key'), w = id('value'); o[k] = w; ({[o.b]: id('p')})[id('q')]; } catch (e) { log.push('caught ' + e); }"
        " return log; }", ["0", "'a'", "'b'", "'c'"]),
    "changed_by_a_call": (
        "function f(a) { var n = a, bump = () => ++n, t = n; bump(); var u = n, v = bump(), w = n; return [t, u, v, w, n + bump() + n]; }",
        ["1", "'s'"]),
    "callees": (
        "function f(o) { 'use strict'; var log = [], arg = (x) => { log.push(x); return x; };"
        " var p = {n: 'p', m(x) { return [this === undefined ? 'none' : this.n, x]; }, k: {n: 'k', m(x) { return this.n + x; }}};"
        " log.push((0, p.m)(arg(1)), p.m(arg(2)), p.m.call({n: 'other'}, arg(3)), p.k.m(arg(4)), p[arg('m')](arg(5)));"
        " for (var g of [() => o.gone(arg(6)), () => (0, o.gone)(arg(7)), () => o.gone.call(p, arg(8)), () => new o.C(arg(9)),"
        " () => typeof missing_global, () => missing_global, () => (0, eval)('typeof log')])"
        " try { log.push(g()); } catch (e) { log.push(e.name); } return log; }", ["{}", "{C: function (x) { this.x = x; }}"]),
    "names_of_functions": (
        "function f() { var a = function () {}, o = {b: function () {}, c: () => 1}, l = [function () {}, () => 2];"
        " o.d = function () {}; var e; e = () => a; return [a, o.b, o.c, o.d, e, l[0], l[1], (() => function () {})()].map((g) => g.name); }",
        [""]),
    "seen_by_the_catch": (
        "function f(o) { var a = 'a', b = 'b'; try { var t = o.x; a = 'a2'; var u = o.y.z; b = 'b2'; t(u); a = t; b = o.w.w; }"
        " catch (e) { return [a, b, typeof t, u]; } return [a, b]; }",
        ["null", "{}", "{x: 1, y: {z: 2}}", "{x() {}, y: 1}", "{x() {}, y: 1, w: 1}"]),
    "literals": (
        "function f(t) { var log = [], g = (x) => { log.push(x); if (x === t) throw x; return x; }, o, all = [];"
        " try { o = {a: 1, b: g(1), c: null, d: {e: g(2), f: [g(3), , g(4), [5]]}, 7: g(5), 'x-y': g(6), a: g(7), ['k' + t]: g(8), last: [...'ab', g(9)]};"
        " all.push(o); var p = {}; p.z = o; p.y = g(10); p.y = p.z.a; all.push(p, {o, p: [o.b, p.y]});"
        " var q = {n: function () {}, m() {}, a: () => 1, get w() { return g(11); }, i: (0, function () {}), __proto__: {up: 1}};"
        " all.push(q.w, q.up, [q.n, q.m, q.a, q.i].map((x) => x.name), Object.keys(q)); } catch (e) { log.push('caught', o === undefined); }"
        " return [log, all]; }", ["0", "3", "7", "9", "11"]),
    "short_switches": (
        "function f(a) { var out = []; for (var i = 0; i < 6; i++) { switch (i) { case 0: out.push('zero'); break; case 1: out.push('one');"
        " case 2: if (a === 2) break; out.push('two'); break; case '3': out.push('text'); break; case 4: continue; default: out.push(i); }"
        " if (a === 0) { out.push('A'); } else if (a === 1) { out.push('B'); if (i === 3) break; } else if (a === null) { out.push('C'); }"
        " else if (a === undefined) out.push('U'); else if (a === NaN) out.push('N'); else if (a === 'x') return out; else out.push('D'); }"
        " return out; }", ["0", "1", "2", "null", "", "NaN", "'x'", "-0"]),
    "names": (
        "function f(o) { var log = [], next = o.next, map = new Map(o.pairs), keys = Object.keys(o); log.push(typeof next, map.size, keys.length, next, keys);"
        " var tick = o.tick; log.push(String(tick), tick, typeof print, typeof JSON); var JSON_ = o.JSON, print_ = o.print; log.push(JSON_, print_, JSON.stringify([JSON_, print_]));"
        " var inner = function (q) { var next = q.next, size = q.size; log.push(next, size, map.size, keys[0], String(size), typeof size_2, typeof length); return next; };"
        " var size = o.size, length = o.length; log.push(size, length, size, inner({next: 7, size: 8}), size, length); try { o.fail(); } catch (e) { var error = o.error; log.push(error, String(e.name), error); }"
        " for (var key in o) { var key2 = o[key]; log.push(key, typeof key2, key); } return log; }",
        ["{next: 1, tick: 2, JSON: 3, print: 4, size: 5, length: 6, error: 7, pairs: [[1, 2]]}", "{pairs: [], size: [1], length: 'l'}"]),
    "register_reuse": (
        "function f(n, a, b) { var log = [], g = (x) => { log.push(x); return x + 1; }, h = (x) => { if (x === n) throw x; return g(x); }, last;"
        " var x = g(1); log.push(x, x); x = g(a); log.push(x, x); if (a > 3) { a = g(3); log.push(a); } b = b || g(4); log.push(a, b);"
        " out: for (var i = 0; i < 4; i++) { var y = g(i); if (y === 2) continue; log.push(y, last); try { last = y; y = h(y + 5); log.push(y, y); if (i === n - 20) break out; }"
        " catch (e) { log.push(e, y, last); e = g(9); log.push(e); if (i === 2) break; } finally { log.push(i, y); } last = g(i * 2); }"
        " switch (n) { case 5: x = g(20); case 6: log.push(x); x = 7; break; case 7: x = 8; default: log.push(x); } do { var z = i; i = g(z); if (i > 6) break; } while (z < 5);"
        " return [log, x, y, z, i, last, a, b]; }",
        ["0, 5", "3, 5, 2", "5, 1", "6, 9, 0", "7, 2", "8, 4", "20, 4", "22, 4", "undefined"]),
    "destructuring": (
        "function f(n, bad) { var log = [], seen; var o = {[Symbol.iterator]() { log.push('start'); var i = 0; return {next() { log.push('next', seen);"
        " if (i === bad) throw 'bad'; return {done: i >= n, value: i++}; }, return() { log.push('return'); return {}; }}; }};"
        " try { var [a, b] = o; log.push(a, b); var [, c, , d] = o; log.push(c, d); [a, b] = [b, a]; log.push(a, b); [seen, c] = o; log.push(seen, c);"
        " [] = o; [,] = o; [a, , ] = o; log.push(a); var t = {}; [t.x, t[log.length]] = o; log.push(Object.values(t));"
        " var [p, [q, r] = [8, 9], s = 5] = [1, , undefined]; log.push(p, q, r, s); var [h, ...rest] = o; log.push(h, rest);"
        " for (var [k, v] of [[1, 2], [3]]) log.push(k, v); } catch (e) { log.push('caught', e, a, b, c); } (() => seen)(); return log; }",
        ["0", "1", "2", "3", "9", "3, 1", "3, 0", "0, 0"]),
    "spreads": (
        "function f(t) { var log = [], n = 0, it = (k) => ({*[Symbol.iterator]() { log.push('it' + k); if (k === t) throw k; for (var i = 0; i < k; i++) yield ++n; }});"
        " var o = {k: 1, m() { return [this && this.k, arguments.length, ...arguments]; }}; function C() { this.a = [...arguments]; }"
        " try { log.push([...it(1), ...it(2), 'x'], [0, ...it(0), ...it(2)], o.m(...it(1), ...it(2)), (0, o.m).call(null, ...it(1), ...it(3)).length,"
        " new C(...it(1), 'y', ...it(2)), Math.max(...it(3), ...it(1)), ((...z) => z)(...it(2), ...it(2)), [1, ...(t ? it(4) : [])]); o.gone(...it(1), ...it(5)); }"
        " catch (e) { log.push(typeof e === 'number' ? e : e.name); } return log; }", ["0", "1", "2", "3", "4", "5"]),
    "loop_tests": (
        "function f(n) { var out = [], fs = [], i = 0; do { let j = i * 2; fs.push(() => j++); out.push(i); i += 1; } while (fs[i - 1]() < n);"
        " do { i--; if (i === 2) continue; out.push(-i); } while (out[out.length - 1] < 0 && i > 0);"
        " return [out, fs.map((g) => g())]; }", ["0", "5"]),
    "conditional": ("function f(a) { var r = 1; if (a) r = 2; var s = r; r = 3; return [r, s]; }", ["0", "1"]),
}


# Only the nested mode writes inner functions.
@pytest.mark.parametrize("sample, nested", [
    (sample, nested) for sample, (source, _) in CLEAN_SAMPLES.items() for nested in (False, True)
    if nested or not any(w in source for w in ("=>", "function ("))])
@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_clean_view(version, opt, sample, nested, tmp_path):
    source, calls = CLEAN_SAMPLES[sample]
    if sample == "sloppy_arguments":  # Hermes never ties `arguments` to the parameters
        source = source.replace("{", "{ 'use strict';", 1)
    _check(version, opt, source, calls, tmp_path, nested=nested)


# In a literal a property is defined; an assignment calls the setter. The register view
# writes both as assignments.
INHERITED_SETTERS = (
    "function f() { var log = ''; Object.defineProperty(Object.prototype, 'trap', {configurable: true, set(v) { log += 'set ' + v; }});"
    " Object.defineProperty(Array.prototype, '1', {configurable: true, set(v) { log += 'at 1 ' + v; }});"
    " try { var a = {trap: log.length}, b = {}, c = [0, log], d = []; b.trap = 2; d[1] = 3;"
    " return log + Object.keys(a) + '|' + Object.keys(b) + '|' + c.length + d.length; }"
    " finally { delete Object.prototype.trap; delete Array.prototype[1]; } }")


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", VERSIONS)
def test_literals_run_no_setter(version, opt, tmp_path):
    exe = _hermes(version)
    clean = _decompile(exe, INHERITED_SETTERS, opt, tmp_path, nested=True, clean=True)
    expected = _run_js(exe, INHERITED_SETTERS, [""], tmp_path / "original.js")
    assert _run_js(exe, clean, [""], tmp_path / "clean.js") == expected, clean
