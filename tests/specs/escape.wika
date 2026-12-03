// The optimizing tier makes no instance that goes nowhere (gen_ir.h inlineConstruct, Passes::scalarize): once hot,
// a function's short-lived instances cost nothing, and those that go somewhere are made as before.
class P {
  var x = 0
  var y = 0
  fn init(x, y) { self.x = x  self.y = y }
  fn dot(o) { return self.x * o.x + self.y * o.y }
}
fn local(a, b) { var p = P(a, b)  var q = P(b, a)  if a > 2 { q.x += 1 }  return p.dot(q) }
fn kept(a, b) { return P(a, b) }
fn warm(f) { for i in 0..5000 { f(i % 7, 2) } }

test "an instance that goes nowhere is never made" {
  warm(local)
  expect local(3, 4) == 27
  expect allocs { for i in 0..100 { local(i, 2) } } == 0
}

test "one that goes somewhere is made, each time" {
  warm(kept)
  expect kept(3, 4).y == 4
  expect allocs { for i in 0..100 { kept(i, 1) } } == 100
}
