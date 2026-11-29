// Hot functions that make lambdas: tiering reuses each lambda tier 1 compiled (its Fn and captures) and parses on
// past its body (fut -v shows opt for each).
fn adder(n) { var k = n * 2  return fn(x) { return x + k + n } }
fn applyAll(xs, d) {
  var scale = d + 1
  var out = 0
  for x in xs { out += (fn(v) { return v * scale })(x) }
  var nested = fn(a) { return fn(b) { return a + b + scale } }
  return out + nested(1)(2)
}
import "std/lists"
fn sorter(xs) { var key = "w"  return lists.map(lists.sortBy(xs, fn(p) { return p[key] }), fn(p) { return p[key] * 10 }) }
var t = 0
for i in 0..300 { t += adder(i)(1) + applyAll([1, 2, 3], i % 3) }
print(t) // expect: 139950
for i in 0..200 { sorter([{w: 3}, {w: 1}, {w: 2}]) }
print(sorter([{w: 3}, {w: 1}, {w: 2}])) // expect: [10, 20, 30]
