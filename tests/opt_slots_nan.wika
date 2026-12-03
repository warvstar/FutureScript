// The optimizing tier reads a field checked to be a number straight into a floating-point register, and checks it by
// comparing it with itself: a NaN that is a number (0/0) still is one, and a field holding something else, or none
// yet, still leaves the fast path.
class P { fn init(x, y) { self.x = x self.y = y } }
fn sum(ps) {
  var s = 0
  for p in ps { s += p.x * 2 + p.y }
  return s
}
fn nans(ps) {
  var n = 0
  for p in ps { var v = p.x + p.y if v != v { n += 1 } }
  return n
}
fn shift(ps) { for p in ps { p.x = p.x + 1 } return ps }
var ps = []
for i in 0..100 { ps.push(P(i, 1)) }
var t = 0
for r in 0..300 { t += sum(ps) }
print(t)  // expect: 3000000
ps[5].x = 0 / 0
print("{sum(ps) != sum(ps)} {nans(ps)}")  // expect: true 1
for r in 0..300 { nans(ps) }
ps[6].y = "s"
print(nans(ps))  // expect: 1
ps[5].x = 5
ps[6].y = 1
for r in 0..300 { shift(ps) }
print(sum(ps))  // expect: 70000
class Q { fn init() {} fn set() { self.x = 2 } }
fn qx(q) { return q.x + 1 }
var q = Q()
q.set()
var u = 0
for r in 0..300 { u += qx(q) }
print(u)  // expect: 900
try { print(qx(Q())) } catch e { print("no x") }  // expect: no x
