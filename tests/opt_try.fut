// try in the optimizing tier: a throw enters the catch with nothing in registers; locals written in the try are kept
// in the frame for it. Hot loops around tries, break and return out of them, nested tries, rethrow (fut -v shows opt).
fn risky(i) { if i % 7 == 3 { throw "bad {i}" } return i * 0.5 }
fn sumTry(n) {
  var s = 0.0
  var errs = 0
  for i in 0..n {
    try { s += risky(i)  s += 1 } catch e { errs += 1  s -= 0.25 }
  }
  return s + errs * 1000
}
fn breaks(n) {
  var found = -1
  for i in 0..n {
    try { if i == 42 { found = i  break } if i % 5 == 4 { nil.x } } catch e { found -= 1 }
  }
  return found
}
fn inner(x) {
  try { try { if x > 3 { return "inner {x}" } throw x } catch e { if e == 2 { throw "re {e}" } return "c {e}" } } catch e2 { return "outer {e2}" }
  return "none"
}
fn after(n) {
  var a = 1.5
  var b = "s"
  try { a = a * 2  if n > 0 { throw n } b = "t" } catch e { a += e }
  var t = 0.0
  for i in 0..100 { t += a * i }
  return "{t} {b}"
}
var out = 0
for k in 0..300 { out += sumTry(50) + breaks(60) }
print(out) // expect: 2283525
for x in 0..6 { print(inner(x)) }
// expect: c 0
// expect: c 1
// expect: outer re 2
// expect: c 3
// expect: inner 4
// expect: inner 5
for k in 0..300 { after(k % 2) }
print(after(0), after(3)) // expect: 14850 t 29700 s
