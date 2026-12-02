// Vectors are values (docs/typing.md, step 4): the optimizing tier computes a vector's arithmetic, swizzles and v.x = e
// on its components, each an f32, and keeps a loop's vector as its numbers (no box a step): the same bits as each
// operation in the runtime, in every tier, entered at a call and at a loop's top (OSR), on every arch.
fn drift(n) {
  var p = vec3f(0)
  var d = vec3f(0.001, 0.002, 0.003)
  for i in 0..n { p = p + d * 0.5  p.x += 0.0001 }
  return p
}
fn ops(n) {
  var a = vec4f(1, 2, 3, 4)
  var b = vec4f(0.5, 0.25, 3, 7)
  var s = 0
  for i in 0..n { a = (a * 1.0001 - b / 3) % 9 + i  s += a.x + a.w - a.yz.y }
  return [a, s]
}
fn setAt(n) {
  var v = vec2f(1, 2)
  for i in 0..n { v[0] += 0.5  v[1] = v.x * 2  v.y -= 1 }
  return v
}
fn typed(v: vec3f, k: num): vec3f { return v * k + v.zyx }
fn turn(n) {
  var acc = vec3f(1, 2, 3)
  for i in 0..n { acc = typed(acc, 0.999) / 2 }
  return acc
}
fn escape(n) {
  var out = []
  var v = vec2f(0, 1)
  for i in 0..n { v = v + 1  if i % 1000 == 0 { out.push(v) } }
  return [out.len(), out[out.len() - 1], v]
}
fn changes(n) {  // untyped, made a vector, then a number: the guess fails, the answer doesn't
  var v = vec2f(1, 1)
  for i in 0..n { v = v * 2  if i == n - 3 { v = 5 } }
  return v
}
fn nan(n) {
  var v = vec3f(0, 1, 2)
  for i in 0..n { v = v / vec3f(0, 1, 1) }
  return [v, v == v, "{v.x}"]
}
fn halves(n) {
  var v = vec2h(1.0009765625, 3)
  for i in 0..n { v = v + 0.0001 }
  return v
}
print(drift(1000000))  // expect: vec3f(594.87445, 991.14154, 1496.26)
for r in 0..2000 { drift(20) ops(20) setAt(20) turn(10) escape(20) changes(10) nan(5) halves(5) }
print([drift(20), ops(50), setAt(30), turn(20), escape(5000), changes(10), nan(3), halves(10)])  // expect: [vec3f(0.011999998, 0.020000001, 0.029999996), [vec4f(56.80606, 52.970863, 53.133724, 50.473473), 1510.1632876992226], vec2f(16, 31), vec3f(1.9800944, 1.9800944, 1.9800944), [5, vec2f(4001, 4002), vec2f(5000, 5001)], 20, [vec3f((0/0), 1, 2), true, "(0/0)"], vec2f(1.0019767, 3.000999)]
var g = vec2f(1, 2)
for i in 0..100000 { g = g * 1.00001 + vec2f(0.5) g.y = g.x }
print(g)  // expect: vec2f(85915.82, 85915.82)
// -v and a vector's methods (length, dot, distance, normalize, cross) on components, in doubles as the runtime
fn meth(n) {
  var a = vec3f(1, 2, 3)
  var b = vec3f(-0.5, 0.25, 2)
  var s = 0
  for i in 0..n {
    a = (a + b.cross(a) * 0.01).normalize() * 3
    s += a.length() + a.dot(b) - a.distance(b)
    b = -b + vec3f(0, 0.001, 0)
  }
  return [a, b, s]
}
fn two(n) { var v = vec2f(3, 4) var s = 0 for i in 0..n { s += v.length() + v.normalize().x  v = -v * 1.001 } return [v, s] }
fn zero() { var v = vec3f(0) return [v.normalize(), (-v).x, vec3f(0, -0, 0).length()] }
for r in 0..3000 { meth(10) two(10) zero() }
print(meth(100000))  // expect: [vec3f(2.0561743, 2.1758766, 0.19418496), vec3f(-0.5, 0.25, 2), -63811.00743590586]
print([meth(30), two(30), zero()])  // expect: [[vec3f(0.80884135, 1.6079404, 2.400063), vec3f(-0.5, 0.25, 2), -10.644609892789013], [vec2f(3.0913172, 4.121756), 152.19543758630752], [vec3f((0/0), (0/0), (0/0)), 0, 0]]
