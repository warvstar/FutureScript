// Optional parameters: fn f(a, b?) / b?: T. Errors the compiler can see.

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
