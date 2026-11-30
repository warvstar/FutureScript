// Polymorphic field sites: one whose cache in tier 1 has held 2 to 4 classes tests the object's header against each
// and reads or writes that class's slot (classes whose field shares a slot, one way); anything else resumes generically.
// Polymorphic method calls likewise inline each class's method (classes sharing one, one way).
class A { fn init(x) { self.x = x } }
class B { fn init(y, x) { self.y = y  self.x = x } }
class C { fn init(x) { self.x = x  self.z = 0 } }
class D: A { fn init(x) { super.init(x)  self.w = 1 } }
fn sumX(ps) { var s = 0  for p in ps { s += p.x } return s }
fn setX(ps, v) { for p in ps { p.x = v } }
var ps = [A(1), B(0, 2), C(3), D(4)]
for k in 0..2000 { sumX(ps)  setX(ps, k) }
setX(ps, 1)
var t = 0
for k in 0..1000 { t += sumX(ps) }
print(t) // expect: 4000
print(sumX([A(1), B(2, 3), {x: 5}])) // expect: 9
setX(ps, 2)
print(ps[0].x, ps[1].x, ps[2].x, ps[3].x, ps[1].y) // expect: 2 2 2 2 0
class E { fn init() { self.q = 0  self.x = 9 } }
print(sumX([E(), A(1)])) // expect: 10
try { sumX([A(1), 7]) } catch e { print(e) } // expect: number has no field 'x'
// a megamorphic site (five classes): generic, still right
class F1 { fn init() { self.x = 1 } }
class F2 { fn init() { self.a = 0  self.x = 2 } }
class F3 { fn init() { self.a = 0  self.b = 0  self.x = 3 } }
class F4 { fn init() { self.a = 0  self.b = 0  self.c = 0  self.x = 4 } }
class F5 { fn init() { self.a = 0  self.b = 0  self.c = 0  self.d = 0  self.x = 5 } }
var fs = [F1(), F2(), F3(), F4(), F5()]
fn sumF(xs) { var s = 0  for p in xs { s += p.x } return s }
for k in 0..2000 { sumF(fs) }
print(sumF(fs)) // expect: 15
// a store of a `num` field among others
class N { var x: num = 0 }
fn setAll(xs, v) { for p in xs { p.x = v } }
var ns = [N(), A(0)]
for k in 0..2000 { setAll(ns, k) }
try { setAll(ns, "s") } catch e { print(e) } // expect: field 'x' of N must be num, got the string "s"
print(ns[0].x, ns[1].x) // expect: 1999 1999
// polymorphic method calls: each class's method inlined behind its header test
class Ci { fn init(r) { self.r = r } fn area() { return 3 * self.r * self.r } }
class Sq { fn init(s) { self.s = s } fn area() { return self.s * self.s } }
class Re { fn init(w, h) { self.w = w  self.h = h } fn area() { return self.w * self.h } }
class Bg: Sq { fn init(s) { self.s = s * 2 } }
fn areas(xs) { var t = 0  for x in xs { t += x.area() } return t }
var sh = [Ci(1), Sq(2), Re(1, 3), Bg(1)]
for k in 0..2000 { areas(sh) }
print(areas(sh)) // expect: 14
class Tr { fn init(b) { self.b = b } fn area() { return self.b / 2 } }
print(areas([Sq(1), Tr(5), Ci(2)])) // expect: 15.5
print(areas([Re(2, 1.5), Sq(1)])) // expect: 4
try { areas([Sq(1), 4]) } catch e { print(e) } // expect: number has no method 'area'
// effects in each way, then a guard that fails inside one: nothing runs twice
var log = []
class Ka { fn init(v) { self.v = v  self.n = 0 } fn step(d) { self.n += 1  log.push(self.v)  return self.v * d } }
class Kb { fn init(v) { self.v = v } fn step(d) { log.push(-1)  return self.v + d } }
fn steps(xs, d) { var t = 0  for x in xs { t += x.step(d) } return t }
for k in 0..2000 { log = []  steps([Ka(1), Kb(2)], 3) }
log = []
var ka = Ka(2)
try { steps([ka, Kb(1), Ka("x")], 2) } catch e { print(e) } // expect: bad operands for '*': string and number
print(log, ka.n) // expect: [2, -1, "x"] 1
print(steps([Kb(1), ka], 5), log) // expect: 16 [2, -1, "x", -1, 2]
