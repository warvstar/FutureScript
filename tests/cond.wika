// Fused compare-and-branch conditions, tail returns and the shared epilogue.
fn sign(x) { if x < 0 { return -1 } else if x == 0 { return 0 } return 1 }
fn last(x) { if x > 1 { return "big" } }
fn str2(a, b) { if a < b { return "lt" } return "ge" }
fn eq(a, b) { if a == b { return true } return false }
fn nan(x) { if x != x { return "nan" } if x == x { return "num" } }
class C { fn init(v) { if v > 2 { return } self.v = v } }
fn count(n) { var i = 0 while i < n { i += 1 } return i }
fn mixed(a, b) { if a < b && b < 10 { return "in" } return "out" }
fn nested() { for i in 0..5 { if i >= 3 { return i } } }
print(sign(-5)) // expect: -1
print(sign(0)) // expect: 0
print(sign(7)) // expect: 1
print(last(5)) // expect: big
print(last(0)) // expect: nil
print(str2("a", "b")) // expect: lt
print(str2("b", "a")) // expect: ge
print(eq("x", "x")) // expect: true
print(eq(nil, 1)) // expect: false
print(nan(0 / 0)) // expect: nan
print(nan(3)) // expect: num
print(C(5)) // expect: C{}
print(C(1).v) // expect: 1
print(count(1000)) // expect: 1000
print(mixed(1, 5)) // expect: in
print(mixed(1, 50)) // expect: out
print(nested()) // expect: 3
if 1 + 1 == 2 { print("sum") } // expect: sum
if "a" == "a" { print("streq") } // expect: streq
// && and || between comparisons and values: branches, no booleans; a ternary at the condition's level makes it a value;
// in tier 2, what an else (or a then, after ||) may assume of the terms that might not have run
fn pick(a, b, c) { if a < b && b < c || c < a { return "y" } return "n" }
fn anyOf(x) { if x == 1 || x == "two" || x == nil { return true } return false }
fn truth(a, b) { if a && b { return "both" } if a || b { return "one" } return "none" }
fn tern(a, b) { if a < b ? false : true { return "ge" } return "lt" }
fn long(a) { if a != 1 && a != 2 && a != 3 && a != 4 && a != 5 && a != 6 && a != 7 && a != 8 && a != "x" { return "other" } return "small" }
fn longOr(a) { if a == 1 || a == 2 || a == 3 || a == 4 || a == 5 || a == 6 || a == 7 || a == 8 || a == 9 || a == 10 || a == 11 || a == 12 || a == 13 || a == "x" { return "hit" } return "miss" }
fn walk(n) { var i = 0 var hits = 0 while i < n { if i % 3 == 0 || i % 5 == 0 { hits += 1 } i += 1 } return hits }
fn fe(xs, i) { var a = xs[0] var b = xs[i] if a < 1 && b < 1 { return "both" } else { return b + 1 } }
fn tf(xs, i) { var a = xs[0] var b = xs[i] if a < 9 || b < 1 { return b + 1 } return "no" }
fn bang(a, b) { if !(a < b) && b != nil { return "ge" } return "lt or nil" }
fn mixedv(a, b) { if a + 1 > b && b || a == 7 { return "t" } return "f" }
print(pick(1, 2, 3), pick(3, 2, 1), pick(2, 1, 3)) // expect: y y n
print(anyOf(1), anyOf("two"), anyOf(nil), anyOf(3)) // expect: true true true false
print(truth(1, 2), truth(nil, 2), truth(false, nil)) // expect: both one none
print(tern(1, 2), tern(2, 1)) // expect: lt ge
print(long(3), long(9), long("x"), long("y")) // expect: small other small other
print(longOr(13), longOr("x"), longOr(14)) // expect: hit hit miss
var w = 0
for k in 0..1500 { w = walk(30) }
print(w) // expect: 14
var nums = [5, 2, "s"]
for k in 0..1500 { fe(nums, 1) tf(nums, 1) }
print(fe(nums, 1), fe(nums, 2), tf(nums, 1), tf(nums, 2)) // expect: 3 s1 3 s1
print(bang(2, 1), bang(1, 2), bang(2, 2)) // expect: ge lt or nil ge
print(mixedv(5, 3), mixedv(5, 9), mixedv(7, 100), mixedv(5, 0)) // expect: t f t t
