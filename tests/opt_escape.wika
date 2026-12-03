// Instances that go nowhere (gen_ir.h inlineConstruct, Passes::scalarize): a construction inlined, its init's body
// with self the new instance, whose slots become values where nothing else sees it; made only on a way that needs it.
class P {
  var x = 0
  var y = 0
  fn init(x, y) { self.x = x  self.y = y }
  fn dot(o) { return self.x * o.x + self.y * o.y }
  fn len2() { return self.dot(self) }
  fn scale(k) { self.x *= k  self.y *= k }
}
fn sum(a, b) { var p = P(a, b)  var q = P(b, a)  return p.dot(q) + p.len2() }
var s = 0
for i in 0..3000 { s += sum(i, 2) }
print(s)  // expect: 9013506500

// changed on some ways and in a loop: each slot's value where ways meet
fn walk(n, flip) {
  var p = P(1, 0)
  if flip { p.x = -p.x } else { p.y = 5 }
  for i in 0..n { p.scale(2)  if i % 2 == 0 { p.y += 1 } }
  return p.x * 1000 + p.y
}
var w = 0
for i in 0..3000 { w += walk(4, i % 3 == 0) }
print(w)  // expect: 16190000

// a field never set reads its default; a class with no init
class E { var n = 3  var tag = "e" }
fn d(a) { var e = E()  return e.n + a }
var dd = 0
for i in 0..3000 { dd += d(i) }
print(dd, E().tag)  // expect: 4507500 e

// where it goes somewhere (returned, kept, passed, compared), it is made, and is the same one everywhere
var kept = []
fn keep(a) { var p = P(a, a)  kept.push(p)  p.x = 7  return p }
fn passes(a) { var p = P(a, 1)  bump(p)  return p.x }
fn bump(p) { p.x += 100 }
fn same(a) { var p = P(a, 1)  var q = p  q.y = 9  return p.y + (p == q ? 1 : 0) }
var r = 0
for i in 0..3000 { r += keep(i).x + passes(i) + same(i) }
print(r, kept[5].x, len(kept))  // expect: 4849500 7 3000

// a check failing after it was made and changed: what pass 2 goes on with is the instance as it was then
fn late(a, b) {
  var p = P(a, 0)
  p.y = a * 2
  var t = p.x + b  // (b a string at the end: the number check fails here)
  return [p.x, p.y, t]
}
for i in 0..3000 { late(i, 1) }
print(late(5, "z"))  // expect: [5, 10, "5z"]

// a check failing inside init, then in a method inlined on it
class Q {
  var a = 0
  var b = nil
  fn init(a, b) { self.a = a + 1  self.b = b * 2 }
  fn total() { return self.a + self.b }
}
fn mk(a, b) { var q = Q(a, b)  return q.total() }
var m = 0
for i in 0..3000 { m += mk(i, 1) }
print(m)  // expect: 4507500
try { mk(1, "s") } catch e { print(e) }  // expect: bad operands for '*': string and number

// typed fields, invariants and a subclass's super.init: as before
class T {
  var n: num = 0
  fn init(n) { self.n = n }
}
fn tn(a) { var t = T(a)  return t.n * 2 }
var tt = 0
for i in 0..3000 { tt += tn(i) }
print(tt)  // expect: 8997000
try { T("x") } catch e { print(e) }  // expect: field 'n' of T must be num, got the string "x"
class Base { var v = 0  fn init(v) { self.v = v } }
class Sub: Base { var w = 0  fn init(v) { super.init(v)  self.w = v + 1 } }
fn sb(a) { var o = Sub(a)  return o.v + o.w }
var ss = 0
for i in 0..3000 { ss += sb(i) }
print(ss)  // expect: 9000000

// a class with a collection field: constructed as before
class L { var items = []  fn init(n) { self.items.push(n) } }
fn ll(a) { var l = L(a)  return l.items[0] }
var lsum = 0
for i in 0..3000 { lsum += ll(i) }
print(lsum)  // expect: 4498500

// made in a loop, each time round
fn many(n) { var t = 0  for i in 0..n { var p = P(i, 1)  t += p.len2() } return t }
var mm = 0
for i in 0..300 { mm = many(100) }
print(mm)  // expect: 328450
