// Deopt feedback: a check that keeps failing in optimized code (4 times at one resume point) retires the code, which
// is compiled again with nothing speculated there; a function recompiled 4 times keeps its last code. Results are the
// same throughout.
class P { fn init(x) { self.x = x } }
fn sumX(ps) { var s = 0  for p in ps { s += p.x * 2 + 1 } return s }
var a = []
for i in 0..100 { a.push(P(i)) }
var b = [{x: 1}]
for i in 0..100 { b.push(P(i)) }
for i in 0..1100 { sumX(a) }
var r = 0
for k in 0..50 { r += sumX(b) }
print(r) // expect: 500150
print(sumX(a)) // expect: 10000
// a callee inlined where its operands stop being numbers
fn add(x, y) { return x + y }
fn adds(xs, y) { var t = []  for x in xs { t.push(add(x, y)) } return t }
for i in 0..1100 { adds([1, 2], 3) }
var out = []
for k in 0..10 { out = adds([1, "a", 4], 2) }
print(out) // expect: [3, "a2", 6]
for k in 0..10 { out = adds(["x", 2.5], "y") }
print(out) // expect: ["xy", "2.5y"]
print(adds([1, 2], 3)) // expect: [4, 5]
