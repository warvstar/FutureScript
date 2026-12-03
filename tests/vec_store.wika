// v.x = e, v.y += e, v.zy = w: an f32s's components set in place, as v[i] = e sets one (each rounded to an f32)
var v = f32s([1, 2, 3])
v.x = 5
v.y += 1.1
print(v.x, v.y, v.z)  // expect: 5 3.0999999046325684 3
v.zx = f32s([7, 8])
print(v.x, v.z)  // expect: 8 7
v.xy = v.yx  // (read before it is written)
print(v.x, v.y)  // expect: 3.0999999046325684 8
v.b = 9  // (rgba too)
print(v.z)  // expect: 9

// the same f32s, wherever it is: a store through one name shows through the others
fn bump(w) { w.x = w.x + 100 }
var u = v
bump(u)
print(v.x)  // expect: 103.0999984741211

// hot: the optimizing tier stores straight to the f32s
class P {
  var pos = nil
  fn init() { self.pos = f32s([0, 0, 0]) }
  fn step(d) { self.pos.x += d  self.pos.z = self.pos.x * 2 }
}
var p = P()
for i in 0..5000 { p.step(0.5) }
print(p.pos.x, p.pos.z)  // expect: 2500 5000
fn hot(q, i) { q.y = i  q.w -= 1  return q.y + q.w }
var h = 0
var q = f32s([0, 0, 0, 0])
for i in 0..5000 { h += hot(q, i) }
print(h, q.w)  // expect: -5000 -5000
fn read2(q) { var a = q.x  q.x = a + 1  var b = q.x  return a * 10 + b }
var r = 0
for i in 0..5000 { r += read2(f32s([1, 2])) }
print(r)  // expect: 60000
fn loop(q) { var acc = 0  for i in 0..4 { acc += q.x  q.x += 1 } return acc }
r = 0
for i in 0..5000 { r += loop(f32s([1, 2])) }
print(r)  // expect: 50000

// then something else at a site that only saw vectors: it goes on right
fn setX(o, x) { o.x = x  return o.x }
for i in 0..5000 { setX(f32s([0, 0]), i) }
class Q { var x = 0 }
print(setX(Q(), 4), setX({x: 1}, 5), setX(f32s([0, 0, 0, 0]), 0.1))  // expect: 4 5 0.10000000149011612
try { setX(f32s([0, 0]), "s") } catch e { print(e) }  // expect: cannot store string in f32s: it holds numbers

// in a transaction: undone with it
var t = f32s([1, 2])
try { atomic { t.x = 50  throw "no" } } catch e {}
print(t.x)  // expect: 1

// what can't be set
try { var w = f32s([1, 2])  w.z = 1 } catch e { print(e) }  // expect: .z of an f32s of 2: it has no z to set
try { var w = f32s([1, 2])  w.xx = f32s([1, 2]) } catch e { print(e) }  // expect: .xx names x twice: a store sets each component once
try { var w = f32s([1, 2])  w.xy = 3 } catch e { print(e) }  // expect: .xy = expects an f32s of 2 (vec2f), got number
try { var w = f32s([1, 2])  w.q = 1 } catch e { print(e) }  // expect: cannot set field 'q' on f32s
