// Inlining in the optimizing tier: small callees are parsed into their callers (fut -v prints "(inlined ...)").
// Their arguments, result type, errors and nested calls behave as a call does; recursion inlines two deep, then calls.
fn sq(x) { return x * x }
fn add3(a, b, c) { return a + b + c }
fn hyp(a, b) { return sq(a) + sq(b) }            // nested: sq inlined into hyp, hyp into its callers
fn half(n): num { return n / 2 }
fn same(n): num { return n }
fn pick(c, a, b) { if c { return a } return b }  // two returns join
fn fact(n) { if n < 2 { return 1 } return n * fact(n - 1) }
fn shadow(x) { var i = x + 1  return i * 2 }     // a callee's locals don't clash with the caller's
var g = 0
fn bump(k) { g += k  return g }
fn loop(n) {
  var t = 0
  for i in 0..n { t += hyp(i, 1) + add3(i, i, 1) + half(i) + pick(i % 2 == 0, 1, 2) + shadow(i) + fact(5) + bump(1) - g }
  return t
}
var r = 0
for k in 0..1100 { r = loop(20) }
print(r) // expect: 5835
print(g) // expect: 22000
fn halfStr(n) { return same(n) }
for k in 0..1100 { halfStr(k) }
try { halfStr("x") } catch e { print(e) } // expect: the result of same() must be num, got the string "x"
fn boom(x) { if x > 250 { throw "boom {x}" } return x }
fn callsBoom(n) { var s = 0  for i in 0..n { s += boom(i) } return s }
for k in 0..1100 { callsBoom(10) }
try { callsBoom(300) } catch e { print(e) } // expect: boom 251
class P { fn init(x) { self.x = x } }
fn px(p) { return p.x }                              // a field read inlined: its cache is the caller's
fn sumX(ps) { var s = 0  for p in ps { s += px(p) } return s }
var ps = [P(1), P(2), P(3)]
for k in 0..1100 { sumX(ps) }
print(sumX(ps), sumX([{x: 5}])) // expect: 6 5
fn safe(x) { try { if x % 7 == 0 { throw "s" } return x } catch e { return -1 } }
fn thr(x) { if x % 5 == 0 { throw x } return x * 2 }
fn tries(n) {
  var t = 0
  var c = 0
  for i in 0..n { t += safe(i)  try { c += 1  t += thr(i) } catch e { t += e * 100  c += 10 } }
  return t + c * 1000
}
var tr = 0
for k in 0..1100 { tr = tries(30) }
print(tr) // expect: 98580
// guards inside inlined code: one that fails resumes in pass 2's copy of the callee (nothing it did is done twice)
class Q { fn init(x) { self.x = x } }
class R { fn init(y, x) { self.y = y  self.x = x } }
fn twice(o) { return o.x * 2 }
var hits = 0
fn countThen(o) { hits += 1  return o.x * 2 }      // a side effect first, then a guard
fn useBoth(o, n) { var s = 0  for i in 0..n { s += twice(o) + countThen(o) } return s }
var q = Q(3)
for k in 0..1100 { useBoth(q, 3) }
print(useBoth(R(0, 5), 2), hits) // expect: 40 3302
// methods: where tier 1's cache saw one class, its method is inlined behind a check of the receiver's header
class Vec {
  fn init(x, y) { self.x = x  self.y = y }
  fn dot(o) { return self.x * o.x + self.y * o.y }
  fn len2() { return self.dot(self) }
  fn bump() { self.x += 1  return self.x }
}
class Zero: Vec { override fn dot(o) { return 0 } }
fn vk(n) { var s = 0  var p = Vec(1, 2)  var q = Vec(3, 4)  for i in 0..n { s += p.dot(q) + q.len2() } return s }
for k in 0..1100 { vk(3) }
print(vk(1000)) // expect: 36000
fn mixed(a, b) { return a.dot(b) }
for i in 0..1100 { mixed(Vec(1, 1), Vec(2, 2)) }
print(mixed(Zero(1, 1), Vec(2, 2)), mixed(Vec(1, 1), Vec(2, 2)), mixed({dot: fn(o) { return 9 }}, 0)) // expect: 0 4 9
fn bumps(v, n) { var s = 0  for i in 0..n { s += v.bump() } return s }
var bv = Vec(0, 0)
for i in 0..1100 { bumps(bv, 2) }
print(bv.x, bumps(Zero(0, 0), 3)) // expect: 2200 6
// stores in an inlined method, then a guard that fails: the resume lands after them
class C {
  fn init(x) { self.x = x  self.n = 0 }
  fn step(k) { self.n += 1  return self.x * k }
}
fn steps(c, n) { var s = 0  for i in 0..n { s += c.step(i) } return s }
for k in 0..1100 { steps(C(2), 3) }
var c = C(0.5)
print(steps(c, 4), c.n) // expect: 3 4
// two deep, an effect at each level before the guard
var g2 = 0
fn inner(o) { g2 += 1  return o.x + 1 }
fn outer(o) { g2 += 10  return inner(o) * 2 }
fn outers(o, n) { var s = 0  for i in 0..n { s += outer(o) } return s }
for k in 0..1100 { outers(Q(1), 2) }
g2 = 0
print(outers(R(0, 4), 3), g2) // expect: 30 33
// callees that loop: inlined too (their loops' polls and guards resume in pass 2's copy)
fn lsum(xs) { var s = 0  for x in xs { s += x } return s }
fn ltri(n) { var t = 0  var i = 0  while i < n { t += i  i += 1 } return t }
fn lfind(xs, v) { for i in 0..len(xs) { if xs[i] == v { return i } } return -1 }
fn lskip(n) { var t = 0  for i in 0..n { if i % 3 == 0 { continue } if i > 7 { break } t += i } return t }
fn lgrid(n) { var t = 0  for i in 0..n { for j in 0..i { t += j } } return t }
var lseen = []
fn lpush(xs) { var s = 0  for x in xs { lseen.push(x)  s += x * 2 } return s }   // effects, then a guard in the loop
fn loops(n) {
  var xs = [1, 2, 3, 4]
  var t = 0
  for k in 0..n { t += lsum(xs) + ltri(5) + lfind(xs, 3) + lskip(10) + lgrid(4) }
  return t
}
for k in 0..1100 { loops(10) }
print(loops(1000)) // expect: 45000
print(lsum([1.5, 2]), ltri(0), lfind([], 1), lfind(["a", "b"], "b")) // expect: 3.5 0 -1 1
fn lpushes(xs) { return lpush(xs) + 1 }
for k in 0..1100 { lpushes([1, 2]) }
lseen = []
try { lpushes([5, 6, "x", 7]) } catch e { print(e) } // expect: bad operands for '*': string and number
print(lseen) // expect: [5, 6, "x"]
