// What tier 1 saw, for the optimizing tier's first compile: operands of + - * / < <= > >= (arithSite: vectors are
// taken apart, others not checked to be numbers), field reads (fieldSaw: maps aren't vectors), and fields never
// assigned (fieldDefault: an ABSENT slot is the declared default). Results are the same as tier 1's.
class B {
  var made = 0
  var on = true
  var tag = nil
  fn next() { return self.made + 1 }
  fn flags() { return [self.on, self.tag] }
}
var s = 0
for r in 0..60 {
  var b = B()
  for t in 0..40 { s += b.next() if t % 3 == 0 { b.made += 1 } }
}
print(s)  // expect: 18780
var b = B()
print(b.flags())  // expect: [true, nil]
b.on = false
b.tag = "x"
print(b.flags())  // expect: [false, "x"]

// two classes at one site: each one's default
class C { var made = 5 }
fn madeOf(o) { return o.made * 2 }
var m = 0
for i in 0..3000 { m += madeOf(i % 2 == 0 ? B() : C()) }
print(m)  // expect: 15000

// strings where numbers were never seen: + joins, < compares
fn join(a, b) { return a + b }
fn less(a, b) { return a < b }
var j = ""
var l = 0
for i in 0..3000 { j = join("a", "b{i % 10}") if less("x{i}", "x5") { l += 1 } }
print(j, l)  // expect: ab9 2445
print(join(2, 3), less(2, 3))  // expect: 5 true

// map fields read where an f32s is never seen: not taken for vectors, and a vector after still reads right
fn xy(p) { return p.x + p.y }
var t = 0
for i in 0..3000 { t += xy({x: i, y: 1}) }
print(t, xy(vec2f(2, 3)))  // expect: 4501500 5

// vectors seen by tier 1: the first compile takes them apart
fn scale(v, k) { return (v * k + v).y }
var q = 0
for i in 0..3000 { q = scale(vec3f(1, 2, 3), i) }
print(q, scale(vec2f(4, 1), 2))  // expect: 6000 3
