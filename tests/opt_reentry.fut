// Re-entry: once a guard fails in OSR's code (a call that stays in its loop), pass 2's copy of an outermost loop goes
// round in pass 1's again at its next iteration, if its values are as pass 1 takes them there (numbers where it has
// numbers). Each iteration's result is the same either way; the cases after the first fail in ordinary calls' code.
class Q { fn init(x) { self.x = x  self.y = 1 } }
fn long(n, h, a, b) {
  var s = 0
  var i = 0
  while i < n { var o = a  if i == h { o = b }  s += o.x * 2 + o.y  i += 1 }
  return s
}
print(long(6000000, 3000000, Q(1), {x: 2, y: 1.5})) // expect: 18000002.5
class P { fn init(x) { self.x = x } }
fn sumX(ps) { var s = 0  for p in ps { s += p.x * 2 + 1 } return s }
for i in 0..1100 { sumX([P(1), P(2)]) }
var ps = [{x: 1}]
for i in 0..1000 { ps.push(P(i)) }
print(sumX(ps)) // expect: 1000003
// a local that is something else for a while, then a number again: pass 1 takes it back
fn mixed(xs) {
  var last = 0
  var t = 0
  for x in xs {
    if x == nil { last = "none" } else { t += x  last = x }
  }
  return [t, last]
}
for i in 0..1100 { mixed([1, 2, 3]) }
print(mixed([1, nil, 2, nil, nil, 3, 4])) // expect: [10, 4]
print(mixed([1, 2, nil])) // expect: [3, "none"]
// nested loops, effects in each, a failure in the inner one
var log = []
fn grid(rows) {
  var n = 0
  for r in rows {
    for c in r { n += c.x  log.push(n) }
    log.push(-1)
  }
  return n
}
for i in 0..1100 { log = []  grid([[P(1)], [P(2), P(3)]]) }
log = []
print(grid([[P(1), {x: 2}], [P(3)], [{x: 4}, P(5)]]), log) // expect: 15 [1, 3, -1, 6, -1, 10, 15, -1]
// a while loop whose counter the failure path changes
fn countTo(n, xs) { var i = 0  var s = 0  while i < n { s += xs[i % len(xs)].x  i += 1 } return s }
for k in 0..1100 { countTo(3, [P(1)]) }
print(countTo(10, [P(1), {x: 10}])) // expect: 55
