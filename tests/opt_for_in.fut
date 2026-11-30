// for x in a list: its elements inline (checked a list if it was before, else a branch to the helper for anything
// else); a map, a string, a fiber, a list that grows or shrinks or turns to values as it goes, as before
fn sum(xs) { var s = 0 for x in xs { s += x } return s }
fn cnt(fs) { var c = 0 for f in fs { if f { c += 1 } } return c }
fn keys(m) { var s = "" for k in m { s = s + str(k) } return s }
fn chars(t) { var n = 0 for ch in t { n += 1 } return n }
fn seen(xs) { var a = xs[0] var s = 0 for x in xs { s += x } return s + a }
fn grow(xs) { var n = 0 for x in xs { if n < 5 { xs.push(x) } n += 1 } return n }
fn shrink(xs) { var n = 0 for x in xs { xs.pop() n += 1 } return n }
fn conv(fs) { var n = 0 for f in fs { if n == 1 { fs[0] = 7 } n += 1 } return "{n} {fs[0]}" }
fn anyIt(c) { var n = 0 for x in c { n += 1 } return n }
fn gen() { yield 1 yield 2 }
var nums = [] for i in 0..10 { nums.push(i) }
var bools = [] for i in 0..10 { bools.push(i % 3 == 0) }
for r in 0..300 { sum(nums) cnt(bools) keys({a: 1, b: 2}) chars("hello") seen(nums) anyIt(nums) }
print("{sum(nums)} {cnt(bools)} {keys({a: 1, b: 2})} {chars("hello")} {seen(nums)}")  // expect: 45 4 ab 5 45
print("{grow([1, 2, 3])} {shrink([1, 2, 3, 4])} {conv([true, false, true])}")  // expect: 8 2 3 7
print("{anyIt(nums)} {anyIt({x: 1})} {anyIt("abc")} {anyIt(bools)} {anyIt([])} {anyIt(fiber(gen))}")  // expect: 10 1 3 10 0 2
try { print(seen({0: 5})) } catch e { print(e) }  // expect: 5
try { print(anyIt(5)) } catch e { print(e) }  // expect: cannot iterate over number
