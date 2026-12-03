// Instances keep their slots just after them unless one grew past the room it was made with (then they move out of
// line, and its header says so: INST_OUT). Optimized code reads and writes inline slots without loading where they are.
// An instance is made with room for the fields its class's methods name, so the first, made before the class's layout
// has them, keeps its slots inline too.
class P { fn init(x) { self.x = x } }
fn sumX(ps) { var s = 0  for p in ps { s += p.x } return s }
fn bump(ps) { for p in ps { p.x += 1 } }
var first = P(100)  // made before P's layout had x: inline all the same
var ps = [first]
for i in 0..20 { ps.push(P(i)) }  // inline
for k in 0..2000 { sumX(ps)  bump(ps) }
print(sumX(ps)) // expect: 42290
print(first.x, ps[20].x) // expect: 2100 2019
// a field added to one instance while optimized code reads another field of it: its slots move out of line
fn grow(p, n) { var s = 0  for i in 0..n { s += p.x  if i == n - 2 { p.extra = i } } return s }
for k in 0..1100 { grow(P(1), 3) }
var g = P(2)
print(grow(g, 10), g.x, g.extra) // expect: 20 2 8
print(sumX([g, P(3), first])) // expect: 2105
var mixed = [g, P(1), P(2)]  // one out of line among inline ones: a way each
for k in 0..2000 { sumX(mixed)  bump(mixed) }
print(sumX(mixed), g.x, g.extra) // expect: 6005 2002 8
// many fields: slots past the first few, inline
class W { fn init() { self.a = 1  self.b = 2  self.c = 3  self.d = 4  self.e = 5  self.f = 6 } }
fn sumW(ws) { var s = 0  for w in ws { s += w.a + w.f * 10  w.c = w.e } return s }
var ws = [W(), W(), W()]
for k in 0..2000 { sumW(ws) }
print(sumW(ws), ws[1].c) // expect: 183 5
