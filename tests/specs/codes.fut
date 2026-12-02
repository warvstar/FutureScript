// Every error names the rule it broke with a stable code after its message ("... [index]"), and as "code" in --json.
// Each code is raised here at least once, in a child process (an error's code shows where it is reported); build.py
// checks that every code the source uses is registered (errors.cpp) and raised here, or exempt there with a reason.
import "std/math" as math
fn err(src) { return run({source: src}).err }

test "compile errors" {
  expect err("print(").has(" [syntax]\n")
  expect err("print(x)").has("error: undefined name 'x' [undefined-name]\n")
  expect run("progs/codes_private.fut").err.has(" [private]\n")
  expect err("effect E \{ fn op() }\nvar x = E").has(" [not-a-value]\n")
  expect err("fn f(a) \{ }\nf()").has(" [arity]\n")
  expect err("fn f(a: nmu) \{ }").has(" [unknown-type]\n")
  expect err("fn f() ! iox \{ }").has(" [unknown-effect]\n")
  expect err("print(self)").has(" [misplaced]\n")
  expect err("fn f() \{ }\nfn f() \{ }").has(" [duplicate]\n")
  expect err("fn f(x) \{ return x == [] }").has(" [compare]\n")
  expect err("class A \{ var x = [1] }").has(" [class]\n")
  expect err("class A \{ fn m() \{ } }\nclass B : A \{ fn m() \{ } }").has(" [override]\n")
  expect err("enum E \{ A B }\nfn f(e) \{ match e \{ A \{ } } }").has(" [match]\n")
  expect err("import \"nope.fut\"").has(" [import]\n")
  expect err("extern fn no_such_fn_xyz(): num").has(" [extern]\n")
  var ps = "p0"
  for i in 1..65 { ps += ", p{i}" }
  expect err("fn f(" + ps + ") \{ }").has(" [limit]\n")
  expect err("gpu fn f(x: f32): f32 \{ return [x] }").has(" [gpu]\n")
  expect err("gpu compute(64) fn f(c: ComputeIn) \{ if c.x > 1 \{ workgroupBarrier() } }").has(" [gpu-uniformity]\n")
  // a fast fn's slow paths are errors (elsewhere, in a function whose signature has a type, notes: fut check)
  expect err("fast fn f(x): num \{ return 1 }").has(" [slow-untyped]\n")
  expect err("fast fn f(xs: list<num>, k: u32): u32 \{ var m = [xs] for i in 0..2 \{ k = m[0] } return k }").has(" [slow-check]\n")
  expect err("fast fn f(g: fn, n: num): num \{ for i in 0..n \{ g() } return n }").has(" [slow-call]\n")
  expect err("fast fn f(n: num): num \{ for i in 0..n \{ var t = [i] } return n }").has(" [slow-alloc]\n")
  expect err("fast fn f(xs: f32s, n: num) \{ for i in 0..n \{ xs[i + 1] = 0 } }").has(" [slow-scalar]\n")
  // numbers of two known types don't mix; a u32's and an i32's arithmetic wraps
  expect err("fn f(a: u32, b: i32) \{ return a + b }").has("a u32 and an i32 don't mix")
  expect err("fn f(a: f32, b: num) \{ return a * b }").has("an f32 and a num don't mix: convert one (f32(x) rounds it")
  expect err("fn f(a: f32, b: u32) \{ return a < b }").has("an f32 and a u32 don't mix")
  expect err("fn f(a: u64, b: num) \{ return a + b }").has("a u64 and a num don't mix: convert one (num(k), or u64(x)")
  expect err("fn f(a: u64, b: i64) \{ return a == b }").has("a u64 and an i64 don't mix")
  expect err("fn f(a: i64, b: u32) \{ return a * b }").has("an i64 and a u32 don't mix")
  expect err("fn f(a: u64) \{ return a + 0.5 }").has("a number that isn't whole meets a u64")
  expect err("fn f(a: u64) \{ return a + 18446744073709551616 }").has("isn't a u64")
  expect err("var x: i64 = 9223372036854775809").has("9223372036854775809 isn't an i64")
  expect err("fn f(a: f32) \{ return a & 1 }").has("& | ^ << >> take whole numbers, and an f32 isn't one")
  expect err("fn f(a: u32, b: num) \{ return a * b }").has(" [mix]\n")
  expect err("fn f(a: u32) \{ return a % 4294967296 }").has("wrap already")
  // a float into an integer place: an f32 or a fraction is a compile error (a num converts when it runs, if whole)
  expect err("fn f(x: f32) \{ var k: u32 = x return k }").has("var 'k' is u32, and an f32 isn't one: convert it (u32(x) truncates)")
  expect err("fn f(x: f32): i64 \{ return x }").has("the result of f() is i64, and an f32 isn't one")
  expect err("fn f() \{ var k: u64 = 0 k = 2.5 return k }").has("'k' is u64, and this number isn't whole")
  // a known fn's, constructor's or method's arguments: what can never pass is a compile error (the check still runs)
  expect err("fn f(k: u32) \{ return k }\nvar x: f32 = 2\nf(x)").has("argument 'k' of f() is u32, and an f32 isn't one: convert it (u32(x) truncates)")
  expect err("fn f(k: u32) \{ return k }\nf(-1)").has("argument 'k' of f() is u32 (0 to 4294967295), and -1 isn't one")
  expect err("fn f(k: num) \{ return k }\nvar w: u64 = 2\nf(w)").has("argument 'k' of f() is num, and a u64 isn't a number: convert it (num(k) rounds)")
  expect err("class C \{ fn init(k: i64) \{ } }\nC(0.5)").has("argument 'k' of C() is i64, and this number isn't whole")
  expect err("fn f(k: i64) \{ return k }\nf(9223372036854775808)").has("and 9223372036854775808 isn't one")
  // ... and what may pass compiles: a num (whole when it runs), an untyped value, a literal that fits
  expect err("fn f(k: u32) \{ return k }\nvar n: num = 3\nvar u = 1.5\nprint(f(n), f(3), f(n / 3 * 3))\ntry \{ f(u) } catch e \{ }") == ""
  // nil: a local declared T? used as a T before a check of it [nil]; a check, a default or ?. narrows it
  expect err("class N \{ var v = 1 }\nfn f(x: N?) \{ return x.v }").has("'x' may be nil (it is N?) and a field is read: check it first (if x != nil \{ ... }")
  expect err("fn f(x: num?) \{ return x * 2 }").has("'x' may be nil (it is num?) and an operator needs a value")
  expect err("fn f(x: list?) \{ return x[0] }").has(" [nil]\n")
  expect err("fn g(n: num) \{ }\nfn f(x: num?) \{ g(x) }").has("argument 'n' of g() is num, and 'x' may be nil (it is num?)")
  expect err("class N \{ }\nfn f(x: N?): N \{ return x }").has("the result of f() is N, and 'x' may be nil")
  expect err("fn f(x: num?) \{ var y: num? = x\n y = nil\n return y + 1 }").has(" [nil]\n")
  var narrowed = "class N \{ var v = 1 }\nfn g(n: N) \{ return n.v }\n" +
    "fn a(x: N?) \{ if x != nil \{ return x.v } return 0 }\n" +
    "fn b(x: N?) \{ if x == nil \{ return 0 }\n return g(x) }\n" +
    "fn c(x: N?) \{ return x != nil && x.v > 0 }\n" +
    "fn d(x: N?) \{ return x == nil ? 0 : x.v }\n" +
    "fn e(x: N?) \{ return x == nil || x.v > 0 }\n" +
    "fn h(x: num?) \{ return (x ?? 0) + 1 }\n" +
    "fn i(x: N?) \{ return x?.v }\n" +
    "fn j(x: N?, xs: list) \{ if x == nil \{ return 0 }\n var t = 0\n for k in xs \{ t += x.v }\n return t }\n" +
    "fn k(x: N?) \{ var y: N? = x\n y = N()\n return y.v }\n" +
    "fn l(x: N?) \{ if x \{ return x.v } return 0 }\n" +
    "fn m(x: num?)\n  requires x == nil || x >= 0\n\{ return 1 }\n" +
    "fn n(x) \{ return x.v }\nfn o(s: str?) \{ return s + \"!\" }"
  expect err(narrowed) == ""
  // a match with no else on a union of literals holds each of them, as one on an enum holds each variant [match]
  expect err("type M = \"GET\" | \"POST\" | \"PUT\"\nfn f(m: M) \{ match m \{ \"GET\" \{ } } }").has("match on M misses \"POST\", \"PUT\": add an arm for each, or else \{ } [match]")
  expect err("type D = 0 | 1 | 2\nfn f(d: D) \{ match d \{ 0 \{ } 2 \{ } } }").has("match on D misses 1")
  expect err("type M = \"a\" | \"b\"\nfn f(m: M) \{ match m \{ \"a\", \"b\" \{ } } }\nfn g(m: M) \{ match m \{ \"a\" \{ } else \{ } } }\nfn h(s) \{ match s \{ \"x\" \{ } } }") == ""
  expect run({source: "fn f(s) \{ match s \{ \"a\", \"b\" \{ return 1 } \"c\" \{ return 2 } else \{ return 3 } } }\nprint(f(\"b\"), f(\"c\"), f(\"z\"), f(4))"}).out == "1 2 3 3\n"
  // an untyped local never reassigned holds what its value is known to be (a u64 or i64 made, or a fn's declared result)
  expect err("fn t() \{ var k = u64(5)\n return k + 1 }").has("'k' holds a u64 and meets a number here, which raises when it runs: declare it (var k: u64 = ...)")
  expect err("fn h(): i64 \{ return 1 }\nfn t() \{ var k = h()\n return k * 0.5 }").has("'k' holds an i64")
  expect err("fn g(n: num) \{ return n }\nfn t() \{ var k = u64(5)\n return g(k) }").has("a u64 isn't a number")
  // ... and correct untyped code gets nothing: reassigned, a number, both sides u64, a maybe-nil result left to the runtime
  expect err("class N \{ var v = 1 }\nfn f(): N? \{ return nil }\nfn t() \{ var k = u64(5)\n k = 3\n var m = 5\n var w = u64(2)\n var a = f()\n expect a != nil\n var x = nil\n try \{ x.y } catch e \{ }\n return [k + 1, m + 0.5, w + u64(1), a.v] }") == ""
  // a literal argument takes its parameter's type: exact past 2^53, in a list or shape too (a fn declared after the call)
  expect run({source: "print(g(18446744073709551615, [18446744073709551614], \{k: 9007199254740993}))\nfn g(a: u64, xs: list<u64>, p: \{k: u64}) \{ return [a, xs[0], p.k] }"}).out == "[18446744073709551615, 18446744073709551614, 9007199254740993]\n"
}

// What compiles but may cost, as fut check and the language server say it (warnings and notes): a gpu fn's wgsl(f).notes
type CodeIo = {xs: storage<list<f32>>, n: storage<list<atomic<u32>>>, w: storage<list<u64>>}
gpu var CODE_T = [0.5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5, 10.5, 11.5, 12.5, 13.5, 14.5, 15.5, 16.5, 17.5, 18.5, 19.5, 20.5, 21.5, 22.5, 23.5, 24.5, 25.5, 26.5, 27.5, 28.5, 29.5, 30.5, 31.5]
gpu fn codeArm(x: f32): f32 {
  var a = x
  for i in 0..8 { a = math.sin(a) * 1.5 + math.cos(a * 2.0) - math.abs(a) * 0.5 + floor(a) }
  return a
}
gpu compute(256) fn codeCosts(c: ComputeIn, io: CodeIo) {
  var r = CODE_T[c.x % 32]
  if io.xs[c.x] > 0 { r += codeArm(r) } else { r -= codeArm(r + 1) }
  io.n[0].add(1)
  io.w[c.x] = io.w[c.x] / 3
  workgroupBarrier()
  io.xs[c.x] = r + subgroupAdd(r)
}

gpu fn oldHalf(x: num): f32 { return x / 2 }

test "warnings and notes" {
  var codes = ""
  for n in wgsl(codeCosts).notes { codes += " [{n.code}]" }
  expect codes == " [gpu-serial] [gpu-gather] [gpu-divergence] [gpu-contention] [gpu-wide] [gpu-emulated]"
  // num in a gpu fn is f32: a note at each, which fut check --fix renames
  var old = ""
  for n in wgsl(oldHalf).notes { old += " [{n.code}]" }
  expect old == " [gpu-num]"
}

test "runtime errors" {
  expect err("fn f(n: num) \{ }\nf(\"x\")").has(" [type]\n")
  expect err("atomic \{ print(1) }").has(" [atomic]\n")
  expect err("var xs = freeze([1])\nxs.push(2)").has(" [frozen]\n")
  expect err("fn f() ! \{ print(1) }\nf()").has(" [effect]\n")
  expect err("effect E \{ fn op() }\nE.op()").has(" [unhandled]\n")
  expect err("var x = 1\nprint(x.nope)").has(" [no-field]\n")
  expect err("print(1 + nil)").has(" [operand]\n")
  expect err("print([].nope())").has(" [no-method]\n")
  expect err("print([][0])").has("index 0 out of range (len 0) [index]\n")
  expect err("for i in 3 \{ }").has(" [not-iterable]\n")
  expect err("var x = 1\nx()").has(" [not-callable]\n")
  expect err("fn f() \{ return f() + 1 }\nf()").has(" [stack-overflow]\n")
  expect err("budget(10, fn() \{ while true \{ } })").has(" [budget]\n")
  expect err("var f = fiber(fn() \{ })\nf.resume()\nf.resume()").has(" [fiber]\n")
  expect err("len(1)").has(" [argument]\n")
  expect err("present()").has(" [host]\n")
}

test "contracts and expect say whose fault it is" {
  expect err("fn f(n) requires n > 0 \{ return n }\nf(0)").has(" [requires]\n")
  expect err("fn f(n) ensures result > 0 \{ return 0 }\nf(1)").has(" [ensures]\n")
  expect err("class A \{\n  var x = 0\n  invariant self.x >= 0\n  fn dec() \{ self.x -= 1 }\n}\nA().dec()").has(" [invariant]\n")
  expect err("expect 1 == 2").has(" [expect]\n")
}

test "a caught error is its message alone; what the program throws has no code" {
  var got = nil
  try { [][0] } catch e { got = e }
  expect got == "index 0 out of range (len 0)"
  expect err("throw \"mine\"").has("runtime error: mine\n")
}
