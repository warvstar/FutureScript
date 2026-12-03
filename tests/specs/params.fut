// Optional parameters (fn f(a, b?), b?: T), ...rest and spreading: errors the compiler can see.

fn compileErr(src) { return run({source: src}).err }

test "a direct call's argument count is a range" {
  expect compileErr("fn g(a, b?) \{ }\nfn f() \{ g() }").has("'g' expects 1 to 2 arguments, got 0 [arity]")
  expect compileErr("fn g(a, b?) \{ }\nfn f() \{ g(1, 2, 3) }").has("'g' expects 1 to 2 arguments, got 3 [arity]")
  expect compileErr("fn g(a, b?) \{ }\nfn f() \{ g(1) g(1, 2) }") == ""
}
test "optional parameters come last" {
  expect compileErr("fn g(a?, b) \{ }").has("[syntax]")
}
test "no default values: ?? where it is used" {
  expect compileErr("fn g(a, b = 1) \{ }").has("mark the parameter optional")
}
test "an optional typed parameter takes nil" {
  fn g(a: num, b?: num) { return b }
  expect g(1) == nil && g(1, 2) == 2
  var h = g
  expect throws { h(1, "x") }
}
test "methods and constructors" {
  expect compileErr("class C \{ fn m(a, b?) \{ } }\nfn f() \{ var c = C() c.m() }").has("[arity]")
  expect compileErr("class C \{ fn init(a?) \{ } }\nfn f() \{ C(1, 2) }").has("[arity]")
  expect compileErr("class C \{ fn init(a?) \{ } }\nfn f() \{ C() C(1) }") == ""
}
test "an override keeps which parameters are optional" {
  expect compileErr("class A \{ fn m(a, b?) \{ } }\nclass B : A \{ override fn m(a, b) \{ } }").has("must make the same parameters optional")
  expect compileErr("class A \{ fn m(a, b?) \{ } }\nclass B : A \{ override fn m(x, y?) \{ } }") == ""
}
test "arity" {
  expect arity(fn(a, b?, c?) { return a }) == [1, 3]
  expect throws { arity("f") }
}
test "...rest is last, never optional" {
  expect compileErr("fn g(...a, b) \{ }").has("must be the last parameter")
  expect compileErr("fn g(...a?) \{ }").has("drop the '?'")
}
test "a call of a function with ...rest passes at least the others" {
  expect compileErr("fn g(a, ...r) \{ }\nfn f() \{ g() }").has("'g' expects at least 1 argument, got 0 [arity]")
  expect compileErr("fn g(a, ...r) \{ }\nfn f() \{ g(1) g(1, 2, 3) }") == ""
  expect compileErr("class C \{ fn m(a, ...r) \{ } }\nfn f() \{ var c = C() c.m() }").has("expects at least 1 argument (a, ...r), got 0")
}
test "an override keeps ...rest" {
  expect compileErr("class A \{ fn m(a, ...r) \{ } }\nclass B : A \{ override fn m(a, b) \{ } }").has("must both end in ...rest or neither")
}
test "spreading" {
  expect compileErr("print(len(...[1]))").has("...xs spreads a list into a call's arguments or a list's items, not here")
  fn two(a, b) { return a + b }
  var xs = [1, 2]
  expect two(...xs) == 3 && [0, ...xs, ...xs] == [0, 1, 2, 1, 2]
  expect throws { two(...[1, 2, 3]) }
  expect throws { two(...nil) }
  expect arity(fn(a, ...r) { return a }) == [1, nil]
}
class Wide { fn m(a, b?, c?, d?, e?, f?, g?) { if a == 0 { throw "zero" } return [a, b, g] } }
fn wideCall(w, x) { return w.m(x) }
fn fillCall(b) { return b.fill(1) }
test "a call that leaves parameters out keeps its caller's frame, even when the callee throws" {
  var w = Wide()
  var keep = fn(x) { return w.m(x) }
  var c = channel(1)
  c.send(1)
  expect throws { wideCall(w, 0) }
  expect keep(2) == [2, nil, nil]
  var bytes = u8s(4)
  c.recv()
  c.send(bytes)
  expect throws { fillCall(bytes) }  // (a native's optional ones: fill(x, start?, end?), on a buffer sent away)
  expect c.recv().len() == 4
}
