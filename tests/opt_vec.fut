// Vectors taken apart by the optimizing tier (gen_ir.h vecOp): arithmetic on vec2f..vec4f whose checks failed on
// f32s (Tier::shapes) works on their numbers, each rounded to an f32, and makes an f32s only where one is kept.
class F {
  var a = nil
  var b = nil
  var o = nil
  fn init() { self.a = vec4f(1.1, 2, 3, 4) self.b = vec4f(0.5, 0.25, 0.5, 0.5) self.o = vec4f(0, 0, 0, 1) }
  fn test(x, y) {
    var s = self.a * x + self.b * y + self.o
    if s.x < 0 || s.w < 0 { return 0 }
    return s.x + s.y * 2 + s.zy.y * 3 + s.w
  }
  fn kept(x) { return self.a * x - self.o }  // (made: it is returned)
}
var f = F()
var t = 0
for i in 0..3000 { t += f.test(i * 0.1, 1) }
print(t)  // expect: 6802485.010708928
var k = f.kept(3)
print(k.x, k.y, k.w)  // expect: 3.3000001907348633 6 11

// f32 rounding of each operation, as elementwise stores it
fn third(v) { return (v / 3).x }
var r = 0
for i in 0..3000 { r = third(vec2f(1, i)) }
print(r)  // expect: 0.3333333432674408

// a vector that went somewhere may have changed: its fields are read again
fn bump(v) { v[0] = v[0] + 100 }
fn escapes(a) {
  var s = a * 2
  bump(s)
  return s.x
}
var e = 0
for i in 0..3000 { e = escapes(vec2f(1, 2)) }
print(e)  // expect: 102

// one made before a loop and changed in it
fn round(a) {
  var s = a * 1
  var acc = 0
  for i in 0..4 { acc += s.x s[0] = s.x + 1 }
  return acc
}
var q = 0
for i in 0..3000 { q = round(vec3f(1, 2, 3)) }
print(q)  // expect: 10

// carried round a loop
fn walk(v, n) {
  var p = vec2f(0, 0)
  for i in 0..n { p = p + v }
  return p.x + p.y
}
var w = 0
for i in 0..3000 { w = walk(vec2f(0.5, 1.5), 10) }
print(w)  // expect: 20

// another width, then numbers, where vectors were taken apart: the checks fail and it goes on right
fn mix(a, b) { return a * b }
var m = 0
for i in 0..3000 { m = mix(vec4f(1, 2, 3, 4), 2).w }
print(m)  // expect: 8
for i in 0..3000 { m = mix(vec3f(1, 2, 3), 3).z }
print(m)  // expect: 9
for i in 0..3000 { m = mix(5, 3) }
print(m)  // expect: 15
print(mix(vec2f(1, 2), vec2f(3, 4)).y)  // expect: 8

// v.x where tier 1's cache never held a class: read straight from an f32s, and anything else after it goes on right
class D { var d = nil fn init() { self.d = vec3f(0.5, -1, 2) } fn dot(x, y, z) { var v = self.d return v.x * x + v.y * y + v.z * z } }
var dd = D()
var s3 = 0
for i in 0..3000 { s3 += dd.dot(i, 1, 2) }
print(s3)  // expect: 2258250
fn xOf(v) { return v.x }
var sx = 0
for i in 0..3000 { sx += xOf(vec2f(i, 0)) }
print(sx, xOf({x: 7}), xOf(vec4f(9, 0, 0, 0)))  // expect: 4498500 7 9
