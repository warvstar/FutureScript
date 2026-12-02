// A loop counter that indexes a list is kept as a whole number too (Passes::intIndices): starting and stepping by
// whole numbers it indexes as any number does; a start or step with a fraction, or none at all, runs as before.
fn sum(xs) { var s = 0 for i in 0..len(xs) { s += xs[i] } return s }
fn back(xs) { var s = 0 var j = len(xs) - 1 while j >= 0 { s = s * 2 + xs[j] j -= 1 } return s }
fn stride(xs, from, step) { var s = 0 var j = from while j < len(xs) { s += xs[j] j += step } return s }
fn mark(fs, from, step) { var j = from while j < len(fs) { fs[j] = false j += step } return fs }
fn count(fs) { var c = 0 for i in 0..len(fs) { if fs[i] { c += 1 } } return c }
fn trues(n) { var fs = [] for i in 0..n { fs.push(true) } return fs }
fn upTo(xs, n) { var s = 0 var j = 0 while j < n { s += xs[j] j += 1 } return s }

var xs = [] for i in 0..10 { xs.push(i) }
var h = 0
for r in 0..300 { h += sum(xs) + back([1, 0, 1]) + stride(xs, 1, 3) + count(mark(trues(20), 4, 2)) }
print(h)  // expect: 22200
print("{sum(xs)} {back([1, 0, 1, 1])} {stride(xs, 2, 4)} {count(mark(trues(20), 0, 3))}")  // expect: 45 13 8 13
// a fraction: the index is truncated, as anywhere
print(stride(xs, 0.5, 2))  // expect: 20
print(stride(xs, 1, 2.5))  // expect: 18
print(count(mark(trues(10), 1.5, 3)))  // expect: 7
// a start too large for any list
print(stride(xs, 9007199254740990, 1))  // expect: 0
// a NaN start or step
print("{stride(xs, 0 / 0, 1)} {stride(xs, 3, 0 / 0)}")  // expect: 0 3
// out of range, either way: the error as before
try { print(upTo(xs, 11)) } catch e { print(e) }  // expect: index 10 out of range (len 10)
fn down(xs, from) { var s = 0 var j = from while j > -3 { s += xs[j] j -= 1 } return s }
try { print(down(xs, 3)) } catch e { print(e) }  // expect: index -1 out of range (len 10); use l[l.len() - 1] for the last element
// the counter's value after the loop, and a list of values written through it
fn fill(n) { var ys = [] for i in 0..n { ys.push(nil) } var i = 0 while i < n { ys[i] = i * i i += 1 } return [ys, i] }
for r in 0..300 { fill(5) }
print(fill(5))  // expect: [[0, 1, 4, 9, 16], 5]
// compares of the counter with its bound are of whole numbers, and the counter itself is made from its copy where
// used: a bound with a fraction, a NaN bound, `<=`, the counter on the right, a step that goes the other way
fn upToBound(xs, n) { var s = 0 var j = 0 while j < n { s += xs[j] * j j += 1 } return [s, j] }
fn upToIncl(xs, n) { var s = 0 var j = 0 while j <= n { s += xs[j] j += 1 } return s }
fn rightSide(xs, n, step) { var s = 0 var j = 0 while n > j { s += xs[j] j += step } return [s, j] }
for r in 0..300 { upToBound(xs, 10) upToIncl(xs, 9) rightSide(xs, 10, 3) }
print("{upToBound(xs, 10)} {upToBound(xs, 4.5)} {upToBound(xs, 0 / 0)} {upToIncl(xs, 9)} {upToIncl(xs, 3.5)}")  // expect: [285, 10] [30, 5] [0, 0] 45 6
print("{rightSide(xs, 10, 3)} {rightSide(xs, 9.5, 3)}")  // expect: [18, 12] [18, 12]
try { print(rightSide(xs, 10, -2)) } catch e { print(e) }  // expect: index -2 out of range (len 10); use l[l.len() - 1] for the last element
// a loop's test under the length: bounds checked once at the entry (failing there: the loop as before)
fn from(xs, a, n) { var s = 0 var j = a while j < n { s += xs[j] j += 2 } return s }
fn bytes(fs, n) { var c = 0 for i in 0..n { if fs[i] { c += 1 } } return c }
fn guarded(xs, n) { var s = 0 for i in 0..n { if i < len(xs) { s += xs[i] } } return s }
var fs = [] for i in 0..10 { fs.push(i % 2 == 0) }
for r in 0..300 { from(xs, 1, 10) bytes(fs, 10) guarded(xs, 20) }
print("{from(xs, 1, 10)} {bytes(fs, 10)} {guarded(xs, 20)} {from(xs, 1, 10.5)}")  // expect: 25 5 45 25
try { print(bytes(fs, 11)) } catch e { print(e) }  // expect: index 10 out of range (len 10)
try { print(from(xs, 1, 12)) } catch e { print(e) }  // expect: index 11 out of range (len 10)
try { print(from(xs, -1, 10)) } catch e { print(e) }  // expect: index -1 out of range (len 10); use l[l.len() - 1] for the last element
// inner loops: the bound an outer entry checked, and a start one past the outer counter, unchecked again
fn pairs(xs) { var s = 0 var n = len(xs) for i in 0..n { var j = i + 1 while j < n { s += xs[i] * xs[j] j += 1 } } return s }
fn tri(n) { var s = 0 for i in 0..n { for j in i + 1..n { s += j - i } } return s }
fn big(a) { var s = 0 for i in a..a + 3 { var j = i + 1 while j < a + 4 { s += j - i j += 1 } } return s }
for r in 0..300 { pairs(xs) tri(7) big(5) }
print("{pairs(xs)} {tri(7)} {tri(7.5)} {big(9007199254740988)} {big(-2.5)}")  // expect: 870 56 84 10 10
// A raw negative loop bound can have the same high bits as a boxed pointer.
fn belowZero(xs: list): num {
  var total = xs[0]
  for i in -1..2 { if i < 0 { continue } total += i }
  return total
}
fn allBits(x: num): num { return x | -1 }
var signedBits = 0
for r in 0..300 { signedBits += belowZero([1, 2]) + allBits(r) }
print(signedBits)  // expect: 300
