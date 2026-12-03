// A loop's only push, to a list of bytes, carries the bytes' end from one push to the next (Passes::pushEnds): a
// list that fills up, turns to values (a store of a number) or was values all along takes the out-of-line way.
fn fill(n) { var fs = [] for i in 0..n { fs.push(true) } return fs }
fn fillF(xs, n) { for i in 0..n { xs.push(false) } return xs }
fn conv(n) { var fs = [] for i in 0..n { fs.push(true) fs[0] = i } return fs }
fn conv2(n) { var fs = [] for i in 0..n { fs.push(true) if i == 50 { fs[i] = 7 } } return fs }
fn cnt(fs) { var c = 0 for x in fs { if x == true { c += 1 } } return c }
var h = 0
for r in 0..300 { h += cnt(fill(r)) + len(fillF([1, 2], r)) + len(fillF([true], r)) + len(conv(r % 7)) + cnt(conv2(r)) }
print(h)  // expect: 180948
var c = conv(1000) print("{len(c)} {c[0]} {c[1]} {c[999]}")  // expect: 1000 999 true true
var d = conv2(1000) print("{len(d)} {d[50]} {d[51]} {cnt(d)}")  // expect: 1000 7 true 999
print(fillF([1], 3))  // expect: [1, false, false, false]
print("{cnt(fill(100000))} {len(fillF(fill(5), 70000))}")  // expect: 100000 70005
try { print(fillF({}, 3)) } catch e { print(e) }  // expect: map has no key 'push' to call
// a plain call before it (no method site: the push keeps its feedback), entered mid-loop with the list in a slot
fn timed(n) { var t = clock() var fs = [] for i in 0..n { fs.push(true) } var t2 = clock() return len(fs) + (t2 >= t ? 0 : 1) }
print(timed(2000000))  // expect: 2000000
