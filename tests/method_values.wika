// o.m without a call is a function bound to o: it calls o.m with the same arguments (a new one each time).
class P {
  fn init(x) { self.x = x }
  fn get(k) { return self.x + k }
  fn opt(a, b?) { return [self.x, a, b] }
  fn many(...r) { return [self.x, r] }
  fn wide(a, b, c, d, e, f, g, h, i) { return self.x + i }
}
class Q : P { override fn get(k) { return self.x * k } }
var p = P(10)
var g = p.get
print(g(1), g(2)) // expect: 11 12
var q = Q(10)
var h = q.get
print(h(3)) // expect: 30
var o = p.opt
print(o(1), o(1, 2), arity(o), arity(g)) // expect: [10, 1, nil] [10, 1, 2] [1, 2] [1, 1]
var m = p.many
print(m(), m(1, 2), m(...[3, 4])) // expect: [10, []] [10, [1, 2]] [10, [3, 4]]
var w = p.wide
print(w(1, 2, 3, 4, 5, 6, 7, 8, 9)) // expect: 19
var xs = [1]
var push = xs.push
push(2)
push(3)
print(xs, typeOf(g)) // expect: [1, 2, 3] function
try { g() } catch e { print(e) } // expect: get expects 1 arguments, got 0
var s = 0
for i in 0..100000 { var f = p.get  s += f(i) }
print(s) // expect: 5000950000
fn viaParam(p: P) { var g = p.get return g(5) }
fn k() { var p = P(1) return p.get }
print(viaParam(P(1)), k()(2)) // expect: 6 3
type HasGet = {get: fn}
fn viaShape(o: HasGet) { return o.get(1) }
print(viaShape(P(4))) // expect: 5
