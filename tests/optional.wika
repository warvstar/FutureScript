// fn f(a, b?) / b?: T: trailing optional parameters; a call may leave them out, and they are nil. Too many is still an error.
fn greet(name, greeting?: str) { return "{greeting ?? "hello"} {name}" }
print(greet("ann"), greet("bob", "hi")) // expect: hello ann hi bob
fn many(a?, b?, c?) { return [a, b, c] }
print(many(), many(1), many(1, 2, 3)) // expect: [nil, nil, nil] [1, nil, nil] [1, 2, 3]
class P {
  fn init(x, y?) { self.x = x self.y = y ?? 0 }
  fn m(a, b?) { return [a, b] }
  fn sum(k?) { return self.x + self.y + (k ?? 0) }
}
var p = P(1)
print(p.y, P(1, 2).y, p.m(1), p.m(1, 2), p.sum(), p.sum(5)) // expect: 0 2 [1, nil] [1, 2] 1 6
var g = greet  // through a value: checked when it runs
print(g("dyn"), g("dyn", "yo")) // expect: hello dyn yo dyn
var lam = fn(x, i?, all?) { return "{x}:{i}:{all}" }
print(lam(1), lam(1, 2), lam(1, 2, 3)) // expect: 1:nil:nil 1:2:nil 1:2:3
// past the parameters passed in registers
fn wide(a, b, c, d, e, f, g, h, i?, j?) { return [a, h, i, j] }
print(wide(1, 2, 3, 4, 5, 6, 7, 8), wide(1, 2, 3, 4, 5, 6, 7, 8, 9)) // expect: [1, 8, nil, nil] [1, 8, 9, nil]
var w = wide
print(w(1, 2, 3, 4, 5, 6, 7, 8), w(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)) // expect: [1, 8, nil, nil] [1, 8, 9, 10]
fn five(a, b?, c?, d?, e?) { return [a, b, c, d, e] }
var fv = five
print(fv(1), fv(1, 2, 3, 4)) // expect: [1, nil, nil, nil, nil] [1, 2, 3, 4, nil]
// hot: the optimizing tier and its inlining
var s = 0
for i in 0..20000 { s += len(many(i)) + len(p.m(i)) + (greet("x").len()) }
print(s) // expect: 240000
print(arity(greet), arity(many), arity(wide), arity(fn() { return 1 })) // expect: [1, 2] [0, 3] [8, 10] [0, 0]
var t = spawn greet("iso")
print(t.join()) // expect: hello iso
try { g() } catch e { print(e) } // expect: greet expects 1 to 2 arguments, got 0
try { g(1, 2, 3) } catch e { print(e) } // expect: greet expects 1 to 2 arguments, got 3
try { p.m() } catch e { print(e) } // expect: m expects 1 to 2 arguments, got 0
