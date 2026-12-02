// in wasm: a JavaScript module (data copied, functions as callbacks, JS objects as handles, Promises suspending the caller,
// exceptions as fut errors) and a wasm module
extern util fn info(any): any
extern util fn mapWith(any, fn): any
extern util fn later(any): any
extern util fn boom(): void
extern util fn counter(): any
extern util fn bump(any): num
extern m fn add(int, int): int
extern m fn dbl(long): long
print(info({"n": 21, "s": "x"}))
print(mapWith([1, 2], fn(x) { return x * 10 }))
print(later([true, nil]))
try { boom() } catch e { print(e) }
var c = counter()
bump(c)
print(bump(c))
print(c)
print(add(2, 3))
print(dbl(4000000000))
