// Steps in the optimizing tier: each function entry and loop back-edge is one step in every tier, so counts and
// where a budget runs out are the same whether hot code is optimized, entered by OSR, or not (fut -v shows opt).
class P { fn init(x) { self.x = x } }
fn work(n) { var s = 0.0  for i in 0..n { s += i * 0.5 } return s }
fn fields(ps) { var s = 0  for p in ps { s += p.x } return s }
fn rec(n) { if n < 2 { return n } return rec(n - 1) + rec(n - 2) }
var ps = [P(1), P(2), P(3)]
var counts = []
for k in 0..200 {
  var before = stepCount()
  work(10) fields(ps) rec(5)
  counts.push(stepCount() - before)
}
print(counts[0], counts[199]) // expect: 30 30
fn long() { var s = 0.0  for i in 0..3000000 { s += i } return s }
var b0 = stepCount()
long()
print(stepCount() - b0) // expect: 3000001
var spent = 0
for k in 0..100 {
  try { budget(500 + k, fn() { var i = 0  while true { i += 1 } }) } catch e { spent += 1 }
}
print(spent) // expect: 100
var c0 = stepCount()
try { budget(1234, fn() { for i in 0..1000000 { work(3) } }) } catch e { print(e) } // expect: ran out of steps: the budget was 1234 (each loop iteration and each call is a step)
print(stepCount() - c0) // expect: 1235
