// Hot functions compiled again (tier 2, or the optimizing tier under FUT_OPT=1): each runs past the tier-up
// threshold, then must still give tier 1's answers, including when a value speculated to be a number isn't one.
class P { fn init(x, v) { self.x = x self.v = v } }
fn step(ps, dt) {  // nested loops over fields, as nbody
  var n = len(ps)
  for i in 0..n {
    var p = ps[i]
    var j = i + 1
    while j < n {
      var q = ps[j]
      var d = p.x - q.x
      p.v -= d * dt
      q.v += d * dt
      j += 1
    }
  }
  for o in ps { o.x += dt * o.v }
}
var ps = [P(1, 0), P(2, 0.5), P(4, -1)]
for s in 0..3000 { step(ps, 0.001) }
var sum = 0
for o in ps { sum += o.x * 1000 + o.v }
print(sum > 0) // expect: true
fn pairs(xs) {  // a helper's result live across another helper call
  var n = len(xs)
  var t = 0
  for i in 0..n {
    var j = i + 1
    while j < n { t += xs[j] j += 1 }
  }
  return t
}
var t = 0
for s in 0..3000 { t = pairs([1, 2, 4]) }
print(t) // expect: 10
fn add(a, b) { return a + b }  // numbers while it gets hot, then strings: the guard fails
for s in 0..3000 { add(s, 1) }
print(add(2, 3)) // expect: 5
print(add("a", "b")) // expect: ab
fn acc(xs) {  // a loop whose guard fails midway: the rest runs in the generic copy
  var t = 0
  for x in xs { t = t + x }
  return t
}
for s in 0..3000 { acc([1, 2, 3]) }
print(acc([1, 2, 3])) // expect: 6
print(acc(["a", "b", "c"])) // expect: 0abc
fn mixed(a, b) {  // a compare speculated on numbers, then given strings
  if a < b { return "lt" }
  return "ge"
}
for s in 0..3000 { mixed(s, 5) }
print(mixed("a", "b")) // expect: lt
print(mixed(9, 5)) // expect: ge
fn neg(x) { return -x }
for s in 0..3000 { neg(s) }
print(neg(4)) // expect: -4
fn many(a, b, c, d, e, f, g, h, i, j) { return a + b + c + d + e + f + g + h + i + j }  // past x7: the window
var m = 0
for s in 0..3000 { m = many(1, 2, 3, 4, 5, 6, 7, 8, 9, s) }
print(m) // expect: 3044
fn lits(n) { return [n, n + 1, {k: n}] }  // list and map literals
var l = nil
for s in 0..3000 { l = lits(s) }
print(l) // expect: [2999, 3000, {k: 2999}]
fn fib(n) { if n < 2 { return n } return fib(n - 1) + fib(n - 2) }
print(fib(25)) // expect: 75025
class A { fn init() { self.x = 1 self.y = 2 } }
class B { fn init() { self.y = 20 self.x = 10 } }
fn gety(o) { return o.y + o.y }  // a field read from one class's slot while hot, then another class: the guard fails
for s in 0..3000 { gety(A()) }
print(gety(A())) // expect: 4
print(gety(B())) // expect: 40
fn bump(o, n) { o.y = n return o.y }  // a store to a cached slot, then inside a transaction (which saves o first)
var a = A()
for s in 0..3000 { bump(a, s) }
try { atomic { bump(a, 7) throw "undo" } } catch e { print(e) } // expect: undo
print(a.y) // expect: 2999
fn sumxy(o) { return o.x * 2 - o.y }  // fields read as numbers while hot; then one holds a string (rt_binop raises)
for s in 0..3000 { sumxy(A()) }
print(sumxy(A())) // expect: 0
var sa = A()
sa.y = "s"
try { sumxy(sa) } catch e { print("raised") } // expect: raised
fn catxy(o) { return o.x + o.y }
for s in 0..3000 { catxy(A()) }
sa.x = "a"
print(catxy(sa)) // expect: as
fn at(xs, i) { return xs[i] }  // a list while hot; then a map, a string index, an index out of range
var xs = [1, 2, 3]
for s in 0..3000 { at(xs, s % 3) }
print(at(xs, 2)) // expect: 3
print(at({a: 5}, "a")) // expect: 5
try { at(xs, 3) } catch e { print("range") } // expect: range
fn put(xs, i, v) { xs[i] = v return xs }  // stores, then inside a transaction (which saves the list first)
for s in 0..3000 { put(xs, s % 3, s) }
try { atomic { put(xs, 0, 99) throw "undo" } } catch e { print(e) } // expect: undo
print(xs) // expect: [2997, 2998, 2999]
fn mark(n) {  // sieve's loops
  var f = []
  for i in 0..n { f.push(true) }
  var c = 0
  for i in 2..n { if f[i] { c += 1 var j = i * i while j < n { f[j] = false j += i } } }
  return c
}
for s in 0..50 { mark(100) }
print(mark(1000)) // expect: 168
fn sumy(o, n) {  // o's checks made once before the loop; then o of another class: the loop runs generically
  var t = 0
  for i in 0..n { t += o.y }
  return t
}
for s in 0..300 { sumy(A(), 10) }
print(sumy(A(), 10)) // expect: 20
print(sumy(B(), 10)) // expect: 200
