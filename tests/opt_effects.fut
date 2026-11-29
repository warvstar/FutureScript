// Declared effects in the optimizing tier: hot functions that declare effects (fut -v shows opt) check their
// caller on entry, run under only what they declare, and give the caller's effects back on return or a throw.
fn helper(x) { print(x) }
fn pure(x) ! { return x * 2 + 1 }
fn sum(n) ! { var s = 0.0  for i in 0..n { s += pure(i) } return s }
fn quiet(x) ! { if x > 1000 { helper(x) } return x }
fn loud(x) ! io { if x % 100 == 99 { print("loud {x}") } return x }
var t = 0
for k in 0..300 { t += sum(50) + quiet(k) }
print(t) // expect: 794850
for k in 0..300 { loud(k) }
// expect: loud 99
// expect: loud 199
// expect: loud 299
try { quiet(5000) } catch e { print(e) } // expect: print() performs io, which quiet() does not declare (it declares no effects)
print("io after") // expect: io after
