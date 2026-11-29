// Lambdas in the tiers: a hot function that makes lambdas reuses each one tier 1 compiled (its Fn and captures) and
// parses on past its body; a hot lambda tiers up itself, its captures read and written in its closure (fut -v).
fn adder(n) { var k = n * 2  return fn(x) { return x + k + n } }
fn applyAll(xs, d) {
  var scale = d + 1
  var out = 0
  for x in xs { out += (fn(v) { return v * scale })(x) }
  var nested = fn(a) { return fn(b) { return a + b + scale } }
  return out + nested(1)(2)
}
import "std/lists"
fn sorter(xs) { var key = "w"  return lists.map(lists.sortBy(xs, fn(p) { return p[key] }), fn(p) { return p[key] * 10 }) }
var t = 0
for i in 0..300 { t += adder(i)(1) + applyAll([1, 2, 3], i % 3) }
print(t) // expect: 139950
for i in 0..200 { sorter([{w: 3}, {w: 1}, {w: 2}]) }
print(sorter([{w: 3}, {w: 1}, {w: 2}])) // expect: [10, 20, 30]
fn counter() { var n = 0  return fn() { n += 1  return n } }
var c = counter()
var s = 0
for i in 0..500 { s += c() }
print(s, c()) // expect: 125250 501
class Acc {
  fn init() { self.total = 0 self.k = 2 }
  fn run(xs) { var f = fn(x) { self.total += x * self.k  return self.total }  var r = 0  for x in xs { r = f(x) } return r }
}
var a = Acc()
for i in 0..200 { a.run([1, 2, 3]) }
print(a.total) // expect: 2400
fn mk() { fn fib(n) { if n < 2 { return n } return fib(n - 1) + fib(n - 2) } return fib }
var fib = mk()
print(fib(20)) // expect: 6765
fn typed() { var t: num = 1  var g = fn(x) { t = t + x  return t }  var r = 0  for i in 0..300 { r = g(i) } return r }
print(typed()) // expect: 44851
fn bad() { var t: num = 1  var g = fn(x) { t = x  return t }  for i in 0..300 { g(i) } return g("str") }
try { print(bad()) } catch e { print(e) } // expect: var 't' must be num, got the string "str"
fn outer(k) { return fn(x) { var inner = fn(y) { return x * y + k }  var r = 0  for j in 0..10 { r += inner(j) } return r } }
var o = outer(3)
var tot = 0
for i in 0..300 { tot += o(i) }
print(tot) // expect: 2027250
fn txn() { var n = 0  var inc = fn() { n += 1 }  for i in 0..100 { inc() } try { atomic { inc() inc() throw "x" } } catch e { } inc() return fn() { return n } }
print(txn()()) // expect: 0
