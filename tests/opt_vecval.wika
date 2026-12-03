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
print([drift(20), ops(50), setAt(30), turn(20), escape(5000), changes(10), nan(3), halves(10)])  // expect: [vec3f(0.011999998, 0.020000001, 0.029999996), [vec4f(56.80606, 52.970863, 53.133724, 50.473473), 1510.1632876992226], vec2f(16, 31), vec3f(1.9800944, 1.9800944, 1.9800944), [5, vec2f(4001, 4002), vec2f(5000, 5001)], 20, [vec3f((0/0), 1, 2), true, "(0/0)"], vec2h(1.0009766, 3)]
var g = vec2f(1, 2)
for i in 0..100000 { g = g * 1.00001 + vec2f(0.5) g.y = g.x }
print(g)  // expect: vec2f(85915.82, 85915.82)
// -v and a vector's methods (length, dot, distance, normalize, cross) on components, rounded to f32 as in GPU functions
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
print(meth(100000))  // expect: [vec3f(2.0561516, 2.1758986, 0.19418174), vec3f(-0.5, 0.25, 2), -63811.00225767493]
print([meth(30), two(30), zero()])  // expect: [[vec3f(0.80884176, 1.607941, 2.4000626), vec3f(-0.5, 0.25, 2), -10.644615054130554], [vec2f(3.0913172, 4.121756), 152.19543862342834], [vec3f((0/0), (0/0), (0/0)), 0, 0]]
// Vectors in typed fields (read as a vector of that size, stored behind a check of the header) and through typed
// parameters and results (an inlined call's boxes and their type checks go)
class Body {
  var pos: vec3f
  var vel: vec3f
  fn init(v) { self.pos = vec3f(0) self.vel = v }
}
class Loose { var pos fn init() { self.pos = 1 } }  // a field of the same name, untyped, holding a number
fn fall(b, dt) {
  b.vel = b.vel + vec3f(0, -9.8, 0) * dt
  b.pos = b.pos + b.vel * dt
}
fn nudge(b) { b.pos = b.pos + 1 return b.pos }
fn mid(a: vec3f, b: vec3f): vec3f { return (a + b) * 0.5 }
fn wide(a: vec2f, k): vec2f { var s = a for i in 0..k { s = s.yx * 1.5 } return s }
fn bodies(n) {
  var bs = []
  for i in 0..8 { bs.push(Body(vec3f(i, 1, 2))) }
  for k in 0..n { for b in bs { fall(b, 0.001) } }
  var s = vec3f(0)
  for b in bs { s = mid(s, b.pos) }
  return s
}
fn mids(n) { var a = vec3f(1, 2, 3) for i in 0..n { a = mid(a, vec3f(i, 0, -1)) } return [a, wide(vec2f(1, 2), 3)] }
fn mixed() { return [nudge(Body(vec3f(0))), nudge(Loose())] }
fn wrong(b) { b.vel = 3 }
fn wrongArg(x) { return mid(x, x) }
fn caught(f) { try { f() } catch e { return e } return nil }
for r in 0..3000 { bodies(2) mids(10) mixed() caught(fn() { wrong(Body(vec3f(0))) }) caught(fn() { wrongArg(r) }) }
print(bodies(20000))  // expect: vec3f(120.16772, -1932.6729, 39.84502)
print([mids(100000), mids(7), mixed()])  // expect: [[vec3f(99998, 0, -1), vec2f(6.75, 3.375)], [vec3f(5.0234375, 0.015625, -0.96875), vec2f(6.75, 3.375)], [vec3f(1, 1, 1), 2]]
print(caught(fn() { wrong(Body(vec3f(0))) }))  // expect: field 'vel' of Body must be vec3f, got the number 3
print(caught(fn() { wrongArg(2) }))  // expect: argument 'a' of mid() must be vec3f, got the number 2
// A swizzle or method of a value whose kind the compiler doesn't know (a typed vector field's): the optimizing tier's
// when it knows the value a vector, else the field read or call as ever
// (Pt.length at a site a vec3f reaches too: a method cache compares the class id, which a vector's size once shared)
class Pt { var x var y fn init(x, y) { self.x = x self.y = y } fn length() { return self.x + self.y } }
class Flat { var at: vec2f fn init() { self.at = vec2f(3, 4) } }
fn energy(bs) {
  var s = 0
  for b in bs { s += b.vel.length() * 0.5 + b.pos.y + b.vel.dot(b.pos) + b.pos.normalize().x + b.vel.xz.y + b.pos.cross(b.vel).z }
  return s
}
fn either(o) { return [o.x, o.length()] }
fn flat(f) { return [f.at.length(), f.at.yx, f.at.dot(f.at)] }
fn badZ(f) { return f.at.z }
fn badDot(b, w) { return b.pos.dot(w) }
fn bodiesE(n) {
  var bs = []
  for i in 0..4 { bs.push(Body(vec3f(i, 1, 2))) bs[i].pos = vec3f(1, i, 3) }
  var s = 0
  for k in 0..n { s += energy(bs) }
  return s
}
for r in 0..3000 { bodiesE(1) either(Pt(r, 1)) either(vec2f(r, 1)) flat(Flat()) caught(fn() { badZ(Flat()) }) caught(fn() { badDot(Body(vec3f(1)), r) }) }
print([bodiesE(1000), either(Pt(2, 3)), either(vec3f(3, 4, 0)), flat(Flat())])  // expect: [46828.02374660969, [2, 5], [3, 5], [5, vec2f(4, 3), 25]]
print([caught(fn() { badZ(Flat()) }), caught(fn() { badDot(Body(vec3f(1)), 2) }), caught(fn() { badDot(Body(vec3f(1)), vec2f(1)) })])  // expect: [".z of a vec2f: it has no z", "dot() expects a vector, got number", "dot() on vectors of different sizes: vec3f and vec2f"]

// Comparison and component operations on vectors reached through typed lists and untyped fields.
class Moving { var pos fn init(p) { self.pos = p } }
fn looseLength(o) { return (o.pos + 1).length() }
fn looseAdd(o) { return o.pos + 1 }
fn listVec(xs: list<vec3f>, i) { var p = xs[i] return [p.yx, p.dot(xs[0])] }
fn sameVec(a: vec3f, b: vec3f) {
  if a == b { return [true, a != b] }
  return [false, a != b]
}
fn freshEq(v) {
  var a = vec3f(v, -0, 2)
  var b = vec3f(v, 0, 2)
  return [a == b, a != b, a == a]
}
var loose = Moving(vec3f(0))
var vectors: list<vec3f> = [vec3f(1, 2, 3), vec3f(4, 5, 6)]
for r in 0..3000 {
  looseLength(loose)
  looseAdd(loose)
  listVec(vectors, r % 2)
  sameVec(vectors[0], vectors[r % 2])
  freshEq(r)
}
print([looseLength(loose), listVec(vectors, 1), sameVec(vectors[0], vectors[0]), sameVec(vectors[0], vectors[1])])  // expect: [1.7320507764816284, [vec2f(5, 4), 32], [true, false], [false, true]]
loose.pos = 2
print([looseAdd(loose), freshEq(0), freshEq(0 / 0)])  // expect: [3, [true, false, true], [false, true, true]]
var nanVec = vec3f(0 / 0, 0, 0)
print([sameVec(nanVec, nanVec), sameVec(nanVec, vec3f(0 / 0, 0, 0))])  // expect: [[true, false], [false, true]]

// A matrix boundary must keep the conversion even after tiering or inlining.
fn changeColumn(m: mat2x2f): mat2x2f { m[1] = vec2f(3, 4) return m }
var legacy = [vec2f(1, 2), vec2f(0)]
for r in 0..3000 { changeColumn(legacy) }
print([changeColumn(legacy), legacy])  // expect: [mat2x2f(vec2f(1, 2), vec2f(3, 4)), [vec2f(1, 2), vec2f(0, 0)]]

// Half-vector precision survives a typed boundary, swizzles and arithmetic after tiering.
fn takeHalf(v: vec2h): vec2h { v.yx = v.xy + 0.0001 return v }
fn widenHalf(v: vec2f): vec2f { return v * 2 }
for r in 0..3000 { takeHalf(vec2f(1.0009765625, 3)) widenHalf(vec2h(r, 4)) }
print([takeHalf(vec2f(1.0009765625, 3)), widenHalf(vec2h(1, 4))])  // expect: [vec2h(3, 1.0009766), vec2f(2, 8)]

fn indexedUpdate(n: num, shift: num): vec4f {
  var v: vec4f = vec4f(1, 2, 3, 4)
  for i in 0..n { v[(i + shift) % 4] += 1 }
  return v
}
for i in 0..20 { indexedUpdate(5, 0) }
print([indexedUpdate(7, 1), caught(fn() { indexedUpdate(2, 0.5) })])  // expect: [vec4f(2, 4, 5, 6), "a vec4f has no component 0.5"]
fn indexedRead(v: vec4f, at: num): num { return v[at] }
for i in 0..20 { indexedRead(vec4f(3, 5, 7, 9), i % 4) }
print([indexedRead(vec4f(3, 5, 7, 9), 2), indexedRead(vec4f(3, 5, 7, 9), 1.9)])  // expect: [7, 5]

fn acrossCall(a: vec4f, b: vec4f, f: fn): vec4f {
  var sum = a + b
  f()
  return sum * (a - b)
}
fn noop() {}
var a = vec4f(10, 20, 30, 40)
var b = vec4f(1, 2, 3, 4)
for r in 0..3000 { acrossCall(a, b, noop) }
print(acrossCall(a, b, noop))  // expect: vec4f(99, 396, 891, 1584)

fn swapPairs(v: vec4f, n: num): vec4f {
  for i in 0..n {
    v.yw = v.wy
    v.xz += vec2f(1, 2)
    v.yw *= 2
  }
  return v
}
for r in 0..3000 { swapPairs(vec4f(1, 2, 3, 4), 2) }
print(swapPairs(vec4f(1, 2, 3, 4), 2))  // expect: vec4f(3, 8, 7, 16)
