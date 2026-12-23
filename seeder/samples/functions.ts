// functions.ts - sample: named, anonymous, arrow and callback functions
// Used to check that:
//   - named functions show their name
//   - anonymous functions show "anonymous_func_N"
//   - paramCount includes this (js_params = paramCount - 1)

// Named function with 2 JS parameters -> paramCount = 3 (this + a + b)
function add(a: number, b: number): number {
    return a + b;
}

// Named function with 0 JS parameters -> paramCount = 1 (only this)
function getVersion(): string {
    return "1.0";
}

// Anonymous arrow function assigned to a variable -> "anonymous_func_N"
const double = (x: number) => x * 2;

// Anonymous callback passed directly -> "anonymous_func_N"
const numbers = [1, 2, 3];
const squared = numbers.map(function(n: number) { return n * n; });

// Named function that takes a callback
function applyTwice(f: (x: number) => number, x: number): number {
    return f(f(x));
}

// Anonymous IIFE
const result = (function() {
    const a = add(1, 2);
    const b = add(3, 4);
    return add(a, b);
})();

console.log(result);
console.log(double(21));
console.log(getVersion());
console.log(applyTwice(double, 3));
