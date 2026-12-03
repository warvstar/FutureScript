// ...xs collects the arguments past the others in a list; f(...xs) and [a, ...xs] spread a list.
fn sum(...xs) { var s = 0 for x in xs { s += x } return s }
print(sum(), sum(1), sum(1, 2, 3)) // expect: 0 1 6
fn tag(name, sep?, ...parts) { return "{name}:{sep}:{parts}" }
print(tag("a"), tag("a", "-"), tag("a", "-", 1, 2)) // expect: a:nil:[] a:-:[] a:-:[1, 2]
var xs = [1, 2, 3]
print(sum(...xs), sum(0, ...xs, 10), [0, ...xs, 4], [...xs, ...xs]) // expect: 6 16 [0, 1, 2, 3, 4] [1, 2, 3, 1, 2, 3]
var f = sum
print(f(), f(4, 5), f(...xs)) // expect: 0 9 6
class P {
  fn init(...vals) { self.vals = vals }
  fn add(...more) { return self.vals.len() + more.len() }
  fn two(a, b) { return a + b }
}
var p = P(1, 2)
print(p.vals, P().vals, P(...xs).vals, p.add(), p.add(1, 2, 3), p.add(...xs)) // expect: [1, 2] [] [1, 2, 3] 2 5 5
print(p.two(...[3, 4])) // expect: 7
try { p.two(...[1]) } catch e { print(e) } // expect: two expects 2 arguments, got 1
try { sum(...5) } catch e { print(e) } // expect: ... spreads a list, got number
print(...xs) // expect: 1 2 3
var lam = fn(a, ...r) { return [a, r] }
print(lam(1), lam(1, 2, 3), lam(...xs)) // expect: [1, []] [1, [2, 3]] [1, [2, 3]]
print(arity(sum), arity(tag), arity(lam)) // expect: [0, nil] [1, nil] [1, nil]
fn wide(a, b, c, d, e, f, g, h, i, ...r) { return [a, i, r] }
print(wide(1, 2, 3, 4, 5, 6, 7, 8, 9), wide(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11)) // expect: [1, 9, []] [1, 9, [10, 11]]
var w = wide
print(w(1, 2, 3, 4, 5, 6, 7, 8, 9, 10), w(...[1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12])) // expect: [1, 9, [10]] [1, 9, [10, 11, 12]]
var t = 0
for i in 0..100000 { t += sum(i, 1) + f(1) + p.add(i) + len(lam(i, i)) }
print(t) // expect: 5000650000
var iso = spawn tag("iso", "-", 1, 2)
print(iso.join()) // expect: iso:-:[1, 2]
var iso2 = spawn sum(...xs)
print(iso2.join()) // expect: 6
// a lambda in a function's body doesn't change that function's optional or rest parameters
fn later(a, b, c?, d?) { return fn() { return [a, b, c, d] } }
fn tail(a, ...r) { var g = fn(x?) { return x } return [a, r, g()] }
var through = fn(f, ...args) { return f(...args) }
print(through(later, 1, 2)(), through(later, 1, 2, 3)(), arity(later)) // expect: [1, 2, nil, nil] [1, 2, 3, nil] [2, 4]
print(through(tail, 1, 2, 3), arity(tail)) // expect: [1, [2, 3], nil] [1, nil]
