// Declared types in the optimizing tier: u32 i32 checked inline (the helper only where that fails: it raises), and past
// a check of a number type, the value is a number with no further checks. A u64 or i64: the helper, which makes one.
fn mix(h: u32, c: u32): u32 { return (h ^ c) * 16777619 }  // (wraps)
fn sum(xs, n: i32): num { var s: num = 0 for i in 0..n { s += xs[i] } return s }
fn wide(a: u64, b: i64) { return [a, b] }
fn scale(x: num, k: num): num { return x * k + 1 }
fn store(n) { var k: u32 = 0 for i in 0..n { k = k + i } return k }
var h = 2166136261
var xs = [1, 2, 3, 4]
var t = 0
for r in 0..3000 { h = mix(h, r % 256) t += sum(xs, 4) + scale(r, 2) + num(wide(r, -r)[1]) + store(10) }
print("{h} {t}")  // expect: 1466596749 4666500
print("{wide(18446744073709549568, -9223372036854775808)} {wide(9223372036854775808, 9223372036854774784)}")  // expect: [18446744073709549568, -9223372036854775808] [9223372036854775808, 9223372036854774784]
// (each bad value untyped: the literal itself in the call is a compile error, [mix])
var neg = -1
try { mix(neg, 2) } catch e { print(e) }  // expect: argument 'h' of mix() must be u32, got the number -1
var frac = 1.5
try { mix(frac, 2) } catch e { print(e) }  // expect: argument 'h' of mix() must be u32, got the number 1.5
var big32 = 4294967296
try { mix(big32, 2) } catch e { print(e) }  // expect: argument 'h' of mix() must be u32, got the number 4294967296
try { mix("a", 2) } catch e { print(e) }  // expect: argument 'h' of mix() must be u32, got the string "a"
var over32 = 2147483648
try { sum(xs, over32) } catch e { print(e) }  // expect: argument 'n' of sum() must be i32, got the number 2147483648
try { sum(xs, 0 / 0) } catch e { print(e) }  // expect: argument 'n' of sum() must be i32, got the number (0/0)
try { wide(neg, 0) } catch e { print(e) }  // expect: argument 'a' of wide() must be u64, got the number -1
var over64 = 18446744073709551616
try { wide(over64, 0) } catch e { print(e) }  // expect: argument 'a' of wide() must be u64, got the number 18446744073709552000
var over63 = 9223372036854775808
try { wide(0, over63) } catch e { print(e) }  // expect: argument 'b' of wide() must be i64, got the number 9223372036854776000
var sx = ["x"][0]
try { scale(sx, 2) } catch e { print(e) }  // expect: argument 'x' of scale() must be num, got the string "x"
fn over(n) { var k: u32 = 4294967290 for i in 0..n { k += 1 } return k }
for r in 0..3000 { over(3) }
print(over(10))  // expect: 4

// tier 1's inline checks (a function called a few times), at the edges
fn u(x: u32) { return x }
fn i(x: i32) { return x }
fn tryIt(f, x) { try { return f(x) } catch e { return e } }
print([u(0), u(-0), u(4294967295), i(-2147483648), i(2147483647), i(-0)])  // expect: [0, -0, 4294967295, -2147483648, 2147483647, -0]
print([tryIt(u, 0.5), tryIt(u, -1), tryIt(u, 1 / 0), tryIt(u, 0 / 0), tryIt(i, 2147483648), tryIt(i, -2147483649), tryIt(i, nil)])  // expect: ["argument 'x' of u() must be u32, got the number 0.5", "argument 'x' of u() must be u32, got the number -1", "argument 'x' of u() must be u32, got the number 1e309", "argument 'x' of u() must be u32, got the number (0/0)", "argument 'x' of i() must be i32, got the number 2147483648", "argument 'x' of i() must be i32, got the number -2147483649", "argument 'x' of i() must be i32, got nil"]

// list<T> and map<K, V>: one that passed the type before keeps it, and takes it inline (C_ETYPE); others ask the helper
class Bd { var v: num = 1 }
fn total(b: list<Bd>, m: map<str, num>): num { var s: num = 0 for x in b { s += x.v } return s + m["k"] }
var bds = [Bd(), Bd(), Bd()]
var mm = {"k": 2}
var lt = 0
for r in 0..5000 { lt += total(bds, mm) }
print(lt)  // expect: 25000
try { total([1], mm) } catch e { print(e) }  // expect: argument 'b' of total() must be list<Bd>: [0] must be Bd, got the number 1
try { total(bds, {"k": "x"}) } catch e { print(e) }  // expect: argument 'm' of total() must be map<str, num>: ["k"] must be num, got the string "x"
var fresh = [Bd()]
print(total(fresh, {"k": 0}))  // expect: 1
try { fresh.push(3) } catch e { print(e) }  // expect: cannot store the number 3 in this list: it has been list<Bd> since it passed as argument 'b' of total(), so what it holds must be Bd
print(total(freeze([Bd()]), mm))  // expect: 3
fn fb(a: f64s) { return a.len() }
fn fl(a: list<num>) { return a.len() }
fn fm(a: map<str, num>) { return a.len() }
var tl = [1, 2]
print([fb(f64s(3)), fl(tl), fl(tl), fm({"a": 1}), tryIt(fb, f32s(1)), tryIt(fb, nil), tryIt(fb, [1]), tryIt(fl, ["x"]), tryIt(fl, f64s(1)), tryIt(fm, {"a": "b"}), tryIt(fm, [])])  // expect: [3, 2, 2, 1, "argument 'a' of fb() must be f64s, got a f32s", "argument 'a' of fb() must be f64s, got nil", "argument 'a' of fb() must be f64s, got a list", "argument 'a' of fl() must be list<num>: [0] must be num, got the string \"x\"", "argument 'a' of fl() must be list<num>, got a f64s", "argument 'a' of fm() must be map<str, num>: [\"a\"] must be num, got the string \"b\"", "argument 'a' of fm() must be map<str, num>, got a list"]

// a declared class: an instance of the class itself inline (C_CLASS), a subclass's through the helper
fn early(p: Later): num { return p.v }
class Shape { var w: num = 1 }
class Circle : Shape { }
class Other { var w: num = 2 }
fn area(s: Shape): num { return s.w * 2 }
var ct = 0
var sh = Shape()
for r in 0..5000 { ct += area(sh) }
print([ct, area(Circle()), area(sh)])  // expect: [10000, 2, 2]

print([tryIt(area, Other()), tryIt(area, nil), tryIt(area, 3), tryIt(area, {"w": 1})])  // expect: ["argument 's' of area() must be Shape, got an instance of Other", "argument 's' of area() must be Shape, got nil", "argument 's' of area() must be Shape, got the number 3", "argument 's' of area() must be Shape, got a map"]
class Later { var v: num = 5 }
print([early(Later()), tryIt(early, sh)])  // expect: [5, "argument 'p' of early() must be Later, got an instance of Shape"]

// a u64's check: the helper, past 2^63 too
fn big(a: u64) { return a > 0 }
var nb = 0
for r in 0..20000 { if big(r < 10000 ? r : 18446744073709549568) { nb += 1 } }
print(nb)  // expect: 19999
fn many(a: u32, b: i32): num { return num(a) + num(b) }
var mt = 0
for r in 0..20000 { mt += many(r, 0 - r) + many(4294967295, -2147483648) }
print(mt)  // expect: 42949672940000
