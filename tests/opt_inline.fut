// Inlining in the optimizing tier: small loop-free callees are parsed into their callers (fut -v prints "(inlined ...)").
// Their arguments, result type, errors and nested calls behave as a call does; recursion is called, not inlined.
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
// guards inside inlined code: one that fails resumes before the call (nothing it did yet is done twice)
class Q { fn init(x) { self.x = x } }
class R { fn init(y, x) { self.y = y  self.x = x } }
fn twice(o) { return o.x * 2 }
var hits = 0
fn countThen(o) { hits += 1  return o.x * 2 }      // a side effect first: no speculation after it
fn useBoth(o, n) { var s = 0  for i in 0..n { s += twice(o) + countThen(o) } return s }
var q = Q(3)
for k in 0..1100 { useBoth(q, 3) }
print(useBoth(R(0, 5), 2), hits) // expect: 40 3302
