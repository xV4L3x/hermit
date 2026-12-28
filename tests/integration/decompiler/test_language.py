"""One small program per JavaScript construct, decompiled and run like the original.

UNSUPPORTED lists what the decompiler can't do yet: a sample that starts to work
must be taken off the list (the xfail is strict).
"""

import re
import subprocess

import pytest

import _libhbc
from test_decompiled_semantics import VERSIONS, _decompile, _hermes

_RUN = "function run(g) { var r = [], x; for (var i = 0; i < 9; i++) { try { x = g.next(i); r.push([x.value, x.done]);" \
       " if (x.done) break; } catch (e) { r.push('T' + e); break; } } return r; }\n"

# name -> (source, arguments of f)
SAMPLES = {
    'generator': (
        _RUN + 'function f(a){function*g(){var x=yield a;yield x}return run(g())}',
        '1'),
    'generator loop+try': (
        _RUN + "function f(a){function*g(){for(var i=0;i<4;i++){try{if(i==2)throw i;var q=yield i;if(q>50)return}"
        "catch(e){yield 'c'+e}finally{yield 'f'}}}return run(g())}",
        '1'),
    'generator for-of': (
        _RUN + 'function f(a){function*g(){for(var x of a)yield x*2}return run(g())}',
        '[1,2,3]'),
    'throwing builtin before catch': (
        'function f(a){try{({}=a[9])}catch(e){return "caught"}return "no"}', '"caught"'),
    'generator nested loops': (
        _RUN + 'function f(a){function*g(){for(var x of a)for(var y in a){if(y==1)continue;yield x+y}}return run(g())}',
        '[1,2,3]'),
    'yield*': (
        _RUN + 'function f(a){function*g(){var z=yield 1;yield z;return 7}function*k(){yield 0;var r=yield* g();'
        'yield r;yield* [5,6]}return run(k())}',
        '0'),
    'yield* return/throw': (
        "function f(a){var l=[];function*g(){try{yield 1;yield 2}catch(e){l.push('c'+e);yield 3}"
        "finally{l.push('f')}}function*k(){try{yield* g()}finally{l.push('k')}}var i=k();i.next();"
        "l.push(i.throw(8).value);l.push(i.return(9).value);return l}",
        '0'),
    'async': (
        'async function f(a){var x=await a;var y=await Promise.resolve(x+1);return [x,y]}',
        '4'),
    'async try/loop': (
        "async function f(a){var r=[];for(var x of a){try{r.push(await (x>1?Promise.reject(x):x))}"
        "catch(e){r.push('e'+e)}finally{r.push('f')}}return r}",
        '[1,2,3]'),
    'async arrow this': (
        'function f(a){return (function(){return (async()=>{await 1;return this.q})()}).call({q:a})}',
        '5'),
    'class': (
        'function f(a){class A{constructor(x){this.x=x}m(){return this.x}static s(){return 3}'
        'get g(){return this.x+1}}return [new A(a).m(),A.s(),new A(a).g,Object.keys(A.prototype),A.name]}',
        '4'),
    'class extends': (
        'function f(a){class A{constructor(x){this.x=x}m(){return this.x}}'
        'class B extends A{constructor(x){super(x+1);this.y=1}m(){return super.m()*2}}var b=new B(a);'
        'return [b.m(),b.y,b instanceof A]}',
        '4'),
    'class fields/private': (
        'function f(a){class A{x=a;#p=2;static s=3;inc(){this.#p+=this.x;return this.#p}}'
        'return [new A().inc(),A.s]}',
        '4'),
    'class default ctor': (
        'function f(a){class A{constructor(x){this.x=x}}class B extends A{}return new B(a).x}',
        '4'),
    'class new required': (
        "function f(a){class A{}try{A();return 'no'}catch(e){return e instanceof TypeError}}",
        '4'),
    'new.target': (
        'function f(a){function G(){return [new.target===G,new.target===undefined]}var r=[G()];'
        'function K(){this.t=new.target===K}r.push(new K().t);return r}',
        '4'),
    'arrow new': (
        "function f(a){var g=()=>1;try{new g();return 'no'}catch(e){return e instanceof TypeError}}",
        '0'),
    'method new': (
        "function f(a){var o={m(){}};try{new o.m();return 'no'}catch(e){return e instanceof TypeError}}",
        '0'),
    'getter order o.m(p.x)': (
        "function f(){var l=[];var o={get m(){l.push('m');return function(){}}},p={get x(){l.push('x')}};"
        "o.m(p.x);return l}",
        ''),
    'arrow length/name': (
        'function f(a){var g=(x,y=1)=>x;function n(a,b){}return [g.length,g.name,n.length,n.name,'
        '(function(){}).name]}',
        '0'),
    'tagged template': (
        "function f(a){function t(s,...v){return [s.raw.join('|'),s.join('|'),v]}function k(){return t`a${a}"
        "\\n`}return [k(),k()]}",
        '4'),
    'tagged identity': (
        'function f(a){function t(s){return s}function k(){return t`x`}return k()===k()}',
        '4'),
    'regexp': (
        'function f(a){var r=/(?<n>b+)(c)?/gi,m,o=[];while(m=r.exec(a))o.push([m[0],m.index,m.groups.n]);'
        'return o}',
        "'abBcab'"),
    'regexp flags': (
        "function f(a){return [/a.b/s.test('a\\nb'),/^b/m.test(a),/\\u{61}/u.test(a),String(/x\\/y/y)]}",
        "'a\\nb'"),
    'exponent': (
        'function f(a){return [a**3,2**a,Math.pow(a,2)]}',
        '4'),
    'exponent bigint': (
        'function f(a){return String(a**70n)}',
        '3n'),
    'bigint ops': (
        'function f(a){return [String(-a*3n%7n),String(a<<70n),a>2,typeof a,String(~a)]}',
        '5n'),
    'optional': (
        'function f(a){return [a?.b?.c,a?.z?.(1)??5,a.q?.[1]]}',
        '{b:{c:1},q:[1,2]}'),
    'logical assign': (
        'function f(a){a.x??=1;a.y||=2;a.z&&=3;return a}',
        '{z:1}'),
    # Inlined calls of a closure kept in a variable: GetClosureEnvironment on v98+.
    'inlined memoized closure': (
        'function f(a){var lazy=(function(){var done=false,val,dep={n:a};function get(){if(!done){'
        'val={v:dep.n*2};done=true}return val}return get})();function u(p){return lazy()[p]}'
        'function w(p){return p?lazy().v+1:0}return [u("v"),w(1),w(0),u("v"),lazy()===lazy()]}',
        '4'),
    'inlined counter closure': (
        'function f(a){var h,i=0;function make(){var c=a;return function(){c++;return c+i}}h=make();'
        'function x(){return h()}function y(){i=10;return h()*2}return [x(),y(),x(),h()]}',
        '4'),
    'inlined closure makes closures': (
        'function f(a){var h=(function(){var n=a;return function(){n++;return function(){return n++}}})();'
        'function x(){return h()}var p=x(),q=x();return [p(),q(),p(),x()()]}',
        '4'),
    'inlined closure of a closure': (
        'function f(a){var g=(function(){var n=a;return function(){return ++n}})();'
        'var h=(function(){var m=10;return function(){m+=g();return m}})();'
        'function x(){return h()}return [x(),g(),x()]}',
        '4'),
    'inlined closure, outer called twice': (
        'function f(a){function o(k){var h=(function(){var n=k;return function(){return ++n}})();'
        'return [function(){return h()},function(){return h()*2}]}var p=o(a),q=o(a*10);'
        'return [p[0](),q[0](),p[1](),q[1](),p[0]()]}',
        '4'),
    'inlined closure made in a loop': (
        'function f(a){var h,r=[];function x(){return h()}for(let i=0;i<3;i++){let n=i*a;'
        'h=function(){return n+++i};r.push(x,x());}return r.map(v=>typeof v=="function"?v():v)}',
        '4'),
    'inlined closure and readers made in a loop': (
        'function f(a){var h,r=[];for(let i=0;i<3;i++){let n=i*a;h=function(){return ++n};'
        'r.push(function(){return h()})}return r.map(g=>g())}',
        '4'),
    'inlined closure replaced in a loop': (
        'function f(a){var r=[];for(let i=0;i<2;i++){let h;for(var j=0;j<2;j++){let n=i*a+j;h=function(){return ++n};'
        'r.push(function(){return h()})}}return r.concat(r).map(g=>g())}',
        '4'),
    'variables of a turn used by several cases': (
        'function f(a){var r=[];for(var i=0;i<4;i++){switch(i){case 0:case 1:{let v=i*a;r.push(function(){return v++});'
        'if(i)break}case 2:{let w=i+a;r.push(function(){return w++});break}default:r.push(function(){return i})}}'
        'return r.concat(r).map(g=>g())}',
        '4'),
    'labelled switch with variables of a turn': (
        'function f(a){var r=[];for(var i=0;i<4;i++){let v=i;L:switch(a+i){case 4:for(;;){r.push(function(){return v++});break L}'
        'case 5:v=9;case 6:r.push(function(){return v++});if(i==2)break L;v+=a;default:r.push(function(){return v})}}'
        'return r.concat(r).map(g=>g())}',
        '4'),
    'inlined twice: two levels': (
        "function f(a){function mk(k){var s=k;return (function(){var n=k*2;return [function(){return s++ +','+n++},function(){return function(){return s+n++}}]})()}var p=mk(a),q=mk(a*10);return [p[0](),q[0](),p[0](),q[1]()(),p[1]()(),q[0]()]}",
        '4'),
    'inlined twice: consts': (
        'function f(a){function mk(k){var s=k;return function(){return s+a}}var p=mk(1),q=mk(2);return [p(),q(),p()]}',
        '4'),
    'inlined twice: consts closure': (
        'function f(a){function mk(k){var g=(function(){var n=k;return function(){return n}})();return [function(){return g()},function(){return g()+a}]}var p=mk(1),q=mk(2);return [p[0](),q[0](),p[1](),q[1]()]}',
        '4'),
    'inlined twice: fn values': (
        'function f(a){function mk(k){var c=k;return {u:function(){return c(a)},w:function(){return function(){return c(1)}}}}var p=mk(function(x){return x+1}),q=mk(function(x){return x*100});return [p.u(),q.u(),p.w()(),q.w()()]}',
        '4'),
    'inlined twice: kept closure': (
        'function f(a){function mk(k){var g=(function(){var n=k,m=0;return function(){m++;n+=m;return n}})();return [function(){return g()},function(){return function(){return g()}}]}var p=mk(a),q=mk(a*10);return [p[0](),q[0](),p[1]()(),q[1]()(),p[0](),q[0]()]}',
        '4'),
    'inlined twice: kept in kept': (
        'function f(a){function mk(k){var g=(function(){var n=k;return function(){return ++n}})();var h=(function(){var m=k;return function(){m+=g();return m}})();return [function(){return h()},function(){return g()}]}var p=mk(a),q=mk(a*10);return [p[0](),q[0](),p[1](),q[1](),p[0](),q[0]()]}',
        '4'),
    'inlined twice: loop copies': (
        'function f(a){var r=[];function mk(k){var g=(function(){var n=k;return function(){return ++n}})();r.push(function(){return g()},function(){return g()*2})}for(var i=0;i<2;i++)mk(i*a);mk(100);return r.concat(r).map(x=>x())}',
        '4'),
    'inlined closure not set yet': (
        "function f(a){var h;function x(){return h()}var r=[];try{x()}catch(e){r.push(e.name)}"
        "h=(function(){var n=a;return function(){return n++}})();r.push(x(),x());return r}",
        '4'),
    'let closure loop': (
        'function f(a){var r=[];for(let i=0;i<3;i++)r.push(()=>i);return r.map(g=>g())}',
        '0'),
    'let closure mutate': (
        'function f(a){var r=[];for(let i=0;i<3;i++){let k=i*a;r.push(()=>k++ +i)}return r.map(g=>[g(),g()])}',
        '2'),
    'closure in while': (
        'function f(a){var r=[],i=0;while(i<3){const c=i++;r.push(()=>c)}return r.map(g=>g())}',
        '2'),
    'arguments': (
        'function f(a){return [arguments.length,arguments[1],Array.from(arguments),'
        '(function(){return arguments.length})()]}',
        '1,2'),
    'arguments.callee': (
        'function f(a){return arguments.callee===f}',
        '1'),
    'arguments strict': (
        "function f(a){'use strict';a=5;return [arguments[0],this===undefined]}",
        '1'),
    'delete/in/instanceof': (
        "function f(a){var r=[delete a.x,'x' in a,a instanceof Object,void 0,delete a[1]];return r}",
        '{x:1}'),
    'typeof undeclared': (
        'function f(a){return [typeof zzz,typeof f]}',
        '1'),
    'undeclared throws': (
        'function f(a){try{return zzz}catch(e){return e.name}}',
        '1'),
    'global write': (
        'function f(a){gg=a;gg++;return [gg,delete globalThis.gg]}',
        '1'),
    'label loops': (
        'function f(a){var r=0;o:for(var i=0;i<4;i++){for(var j=0;j<4;j++){if(j==2)continue o;'
        'if(i==3)break o;r+=i*j+1}}return r}',
        '1'),
    'do while': (
        'function f(a){var i=0;do{i+=2;if(i==4)continue;if(i>9)break}while(i<a);return i}',
        '20'),
    'finally nested': (
        'function f(a){var r=[];try{try{r.push(1);throw 1}finally{r.push(2)}}catch(e){r.push(e);'
        'try{return r}finally{r.push(9)}}}',
        '1'),
    'int switch': (
        "function f(a){switch(a){case 0:return 0;case 1:return 1;case 2:return 4;case 3:return 9;"
        "case 4:return 16;case 5:return 25;case 6:return 36;case 7:return 49;case 8:return 64;"
        "case 9:return 81;case 10:return 100;case 11:return 121;default:return 'd'}}",
        '7'),
    'string switch': (
        "function f(a){switch(a){case 's0':return 0;case 's1':return 1;case 's2':return 2;"
        "case 's3':return 3;case 's4':return 4;case 's5':return 5;case 's6':return 6;case 's7':return 7;"
        "case 's8':return 8;case 's9':return 9;case 's10':return 10;case 's11':return 11;}}",
        "'s7'"),
    'comma/ternary/update': (
        "function f(a){var x=a++ + ++a,y=(x--,x);return [a,x,y,a?x:y,+'3',-a,!a,~a,a>>>1,a%3]}",
        '-7'),
    'number edge': (
        'function f(a){return [1/-0,0.1+0.2,1e21,Object.is(-0,a*-1),NaN,1e300*1e10,2147483648,'
        '-2147483649].map(String)}',
        '0'),
    'string escapes': (
        'function f(a){return \'q"\\\'\\\\\\n\\u2028\\u00e9\\ud83d\\ude00\\ud800\'+a}',
        '1'),
    'object literal mix': (
        "function f(a){var k='z';return JSON.stringify({a,b:[1,,3],[k+1]:2,'x-y':null,3:4,n:{m:a},"
        "u:undefined,w(){}})}",
        '1'),
    'computed method super': (
        "function f(a){var p={m(){return 'p'}},o={__proto__:p,m(){return super.m()+a}};return o.m()}",
        '1'),
    'destruct params': (
        'function f({a,b:[c,d=4]={}},...[e]){return [a,c,d,e]}',
        '{a:1,b:[3]},9'),
    'destruct swap': (
        'function f(a){var [x,y]=a;[x,y]=[y,x];return [x,y]}',
        '[1,2]'),
    'default uses param': (
        'function f(a,b=a+1,c=()=>a+b){return [a,b,c()]}',
        '1'),
    'spread': (
        'function f(a){return [Math.max(...a,4),[0,...a],{...{q:1},z:2},new Date(...[0]).getTime()]}',
        '[1,9]'),
    'try/catch no binding': (
        "function f(a){try{null.x}catch{return 'c'}}",
        '0'),
    'map/set/json': (
        'function f(a){var m=new Map([[1,a]]);m.set(2,3);var o=[];m.forEach((v,k)=>o.push(k+v));return [o,'
        '[...new Set([1,1,2])],JSON.parse(\'{"a":[1]}\')]}',
        '4'),
    'error subclass es5': (
        'function f(a){function E(m){this.message=m}E.prototype=Object.create(Error.prototype);'
        'try{throw new E(a)}catch(e){return [e instanceof E,e.message]}}',
        '4'),
    'recursion named fn': (
        'function f(a){return (function g(n){return n<2?1:n*g(n-1)})(a)}',
        '5'),
    'sort comparator': (
        'function f(a){return a.sort((x,y)=>y-x).map(String).filter(Boolean).reduce((p,c)=>p+c)}',
        '[3,1,2]'),
    'custom iterator': (
        'function f(a){var it={[Symbol.iterator]:function(){var i=0;return{next:()=>({value:i,done:i++>2})}}'
        '};return [...it,Math.max(...it)]}',
        '0'),
    'numeric keys': (
        "function f(a){var o={3:a,'x':a,7:a+1,b:1};return [JSON.stringify(o),{1.5:a,2:a}]}",
        '4'),
    'minus zero': (
        'function f(a){var z=-0,l=[-0,0,1];return [1/z,1/l[0],1/l[1],1/(z*a)].map(String)}',
        '4'),
    'names': (
        "function f(a){var g=()=>1,o={m(){},h:function(){},'a b':function(){},['c'+a]:function(){},"
        "get q(){return 1},delete(){}},p=function print(){return typeof print},"
        "r=function r5(n){return n?r5(n-1)+1:0};return [g.name,o.m.name,o.h.name,o['a b'].name,o.c4.name,"
        "Object.getOwnPropertyDescriptor(o,'q').get.name,o.delete.name,p.name,p(),r(3),[function(){},()=>{}"
        "].map(x=>x.name),[x=>x].map(x=>x.name)]}",
        '4'),
    'name shadows a global': (
        "function f(a){var o={String:function(x){return 'mine'+x},Math:function(){return Math.max(1,a)}};"
        "return [String(a),o.String(a),o.Math(),o.String.name]}",
        '4'),
    'arrow with outer this': (
        "function f(a){function G(){this.v=a;this.g=()=>[this.v,arguments.length,new.target===G];}"
        "var g=new G(1,2).g;return [g(),g.call({v:9},1),'prototype' in g]}",
        '4'),
    'surrogates': (
        "function f(a){return ['\\ud800'+a,'\\udc00x\\ud83d\\ude00',"
        "'\\0\\x01\\x7f1'].map(s=>s.split('').map(c=>c.charCodeAt(0)))}",
        '4'),
    'surrogate keys': (
        "function f(a){var o={'\\ud800':a,'\\udbff':2};o['\\udc01']=3;"
        "return [Object.keys(o).map(k=>k.charCodeAt(0)),o['\\ud800'],o['\\udbff']]}",
        '4'),
    'template with line breaks': (
        'function f(a){function t(s,...v){return [s.raw,s.slice(),v,Object.isFrozen(s)]}'
        'if(a){return [t`one\n   ${a}\n\\t\\u0041 \\` two`,t``]}}',
        '4'),
    'exponent order': (
        "function f(a){var l=[],p={valueOf(){l.push('p');return 2}},q={valueOf(){l.push('q');return 3}};"
        "return [p**q,(-a)**2,l]}",
        '4'),
    'regexp groups replace': (
        "function f(a){return a.replace(/(?<y>\\d+)-(?<m>\\d+)/u,'$<m>/$<y>')}",
        "'2024-05'"),
    'non-ASCII names': (
        "function f(a){var o={'\\u2aaa':a,'\\u00e9t\\u00e9':2};o['\\u2aaa']++;o.\\u00f9=function \\u00e8(){};return [o,o.\\u00f9.name]}",
        '4'),
    'async forms': (
        "async function f(a, b=a+1, ...c){var l=[];var o={async m(x){return [this===o,x,arguments.length]},k:async function(){throw 'k'},"
        "async 'a b'(){return 1}};l.push(await o.m(1,2),await o.k().catch(e=>'c'+e),f.length,f.name,o.m.name,o['a b'].name,b,c);"
        "try{Reflect.construct(Object,[],o.k);l.push('new')}catch(e){l.push('no new')}return l}",
        '4, undefined, 7, 8'),
    'async default throws': (
        "function f(a){var l=[];async function g(x=(()=>{throw 'p'})()){l.push('body')}"
        "async function h(x=l.push('default')){l.push('body');return x}"
        "var p=[g().catch(e=>'c'+e),h()];l.push('after');return Promise.all(p).then(r=>[r,l])}",
        '4'),
    'async order': (
        "function f(a){var l=[];async function g(n){for(var i=0;i<3;i++){l.push(n+i);await (i==1?{then(r){l.push('t');r()}}:i)}return n}"
        "var p=Promise.all([g('a'),g('b'),Promise.resolve().then(()=>l.push('p1')).then(()=>l.push('p2'))]);l.push('sync');"
        "return p.then(r=>[r,l])}",
        '4'),
    'async finally and return': (
        "function f(a){var l=[];async function g(x){for(var y of [1,2,3]){try{if(y==x)return await Promise.reject('r'+y);await y}"
        "catch(e){l.push(e);if(x==2)return 'left'}finally{await null;l.push('f'+y)}}return 'end'}"
        "return Promise.all([g(1),g(2),g(9)]).then(r=>[r,l])}",
        '4'),
    'async closures': (
        "async function f(a){var n=0;async function g(){n+=a;await null;return n}var r=[];for(let i=0;i<2;i++)r.push(async function(){await g();return i+n});"
        "return Promise.all(r.map(x=>x()))}",
        '4'),
    'this before super': (
        "function f(a){class A{} class B extends A{constructor(){try{this.x=1}catch(e){a=e.name} super()}} new B;return a}",
        '4'),
}

# name -> HBC versions
UNSUPPORTED = {}

# What only some of the compilers accept: name -> HBC versions. No version compiles
# `await` in an async generator.
_CLASSES = ["class", "class extends", "class default ctor", "class new required", "this before super"]
COMPILED_BY = dict.fromkeys(_CLASSES, (96, 98, 99)) | dict.fromkeys(
    ["class fields/private", "computed method super", "async arrow this"], (98, 99))
CASES = [pytest.param(*version.values, name, marks=version.marks, id=f"{version.values[0]}-{name}")
         for version in VERSIONS for name in SAMPLES if version.values[0] in COMPILED_BY.get(name, version.values)]


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version, name", CASES)
def test_construct(version, name, opt, tmp_path, request):
    source, arguments = SAMPLES[name]
    exe = _hermes(version)
    src, hbc = tmp_path / "sample.js", tmp_path / "sample.hbc"
    src.write_text(source + "\nglobalThis.f = f;\n")
    accept = ["-Xes6-class"] if version == 96 and name in _CLASSES else []
    subprocess.run([exe, opt, "-w", *accept, "-emit-binary", "-out", hbc, src], check=True)
    if version in UNSUPPORTED.get(name, ()):
        request.applymarker(pytest.mark.xfail(strict=True, reason="not supported yet"))

    def run(code, *flags):
        path = tmp_path / "run.js"
        # Globals for the bytecode, which reads them as globalThis.f.
        path.write_text(code + "\nglobalThis.f = f; if (typeof run === 'function') globalThis.run = run;"
                        "\n;(function () { var show = function (x) { print(JSON.stringify(x)); };"
                        f" try {{ var r = f({arguments}); if (r && r.then) r.then(show, function (e) {{ print('rejected ' + e); }});"
                        " else show(r); } catch (e) { print('threw ' + e); } })();\n")
        r = subprocess.run([exe, "-O0", "-w", *accept, *flags, path], capture_output=True, text=True, timeout=5)
        return r.stdout or r.stderr

    f = _libhbc.HBCFile.open(str(hbc))
    # The functions of the sample's top level, `f` included.
    top = [i for i, fn in enumerate(f.functions()) if fn.name == "f" or (fn.name == "run" and source.startswith(_RUN))]
    expected = run(source)
    for clean in (True, False):
        code = "\n".join(f.decompile(i, nested=True, clean=clean) for i in top)
        # Decompiled code needs a variable per turn where the bytecode has one.
        assert run(code, *(["-Xes6-block-scoping"] if version >= 98 else [])) == expected, code


@pytest.mark.parametrize("opt", ["-O", "-O0"])
@pytest.mark.parametrize("version", (94, 95, 96, 98, 99))
def test_generators_and_async_functions_are_written_as_such(version, opt, tmp_path):
    """v98+ compiles both to a step(action, value) function with its state outside."""
    exe = _hermes(version)
    if exe is None:
        pytest.skip(f"no hermes for HBC {version}")
    code = _decompile(exe, "function f(a) { return [function* g(x, y) { try { yield x; } catch (e) { return y; } },"
                           " async function h(x, ...y) { for (var i of x) await i; return y; }]; }", opt, tmp_path, nested=True)
    assert "function* g(param_0, param_1) {" in code and "async function h(param_0, ...param_1) {" in code, code
    assert len(re.findall(r"\byield ", code)) == 1 and len(re.findall(r"\bawait ", code)) == 1, code
    assert "(step)" not in code and "Generator functions may not" not in code, code


@pytest.mark.parametrize("version", VERSIONS)
def test_closure_replaced_at_each_turn_is_marked(version, tmp_path):
    """The readers must find the variables of the last closure made, which have no name
    out of its turn: the code says so instead of using those of another turn."""
    exe = _hermes(version)
    if exe is None:
        pytest.skip(f"no hermes for HBC {version}")
    code = _decompile(exe, "function f(a) { var r = []; for (let i = 0; i < 3; i++) { let h = (function () {"
                      " var n = i * a; return function () { return ++n; }; })(); r.push(function () { return h(); }); }"
                      " return r; }", "-O", tmp_path, nested=True)
    assert ("/* GetClosureEnvironment" in code) == ("envSlot_" in code), code


def test_nested_output_has_every_function(tmp_path):
    """However many there are: none is left as a name that nothing declares."""
    exe = _hermes(96)
    if exe is None:
        pytest.skip("no hermes for HBC 96")
    count = 20500
    code = _decompile(exe, "function f() { return [" + ",".join(f"function(){{return {i}}}" for i in range(count)) + "]; }",
                      "-O0", tmp_path, nested=True)
    assert code.count("// func[") == count + 1 and " = func_" not in code
