// Typed buffers in optimized code: an index whose tier-1 site saw buffers of one type reads the element as a number
// behind kind, type and bounds checks; stores of numbers to f64s and f32s too. A site that later sees another type,
// a list, or an index out of range resumes the generic code.
fn sum(a) { var s = 0  for i in 0..a.len() { s += a[i] } return s }
fn scale(a, k) { for i in 0..a.len() { a[i] = a[i] * k } }
var n = 100
var d = f64s(n)
var f = f32s(n)
var i3 = i32s(n)
var u3 = u32s(n)
var b = u8s(n)
for i in 0..n { d[i] = i * 0.5  f[i] = i * 0.25  i3[i] = i - 50  u3[i] = i * 3000000  b[i] = i * 2 }
fn sumD(a) { var s = 0  for i in 0..a.len() { s += a[i] } return s }
fn sumF(a) { var s = 0  for i in 0..a.len() { s += a[i] } return s }
fn sumI(a) { var s = 0  for i in 0..a.len() { s += a[i] } return s }
fn sumU(a) { var s = 0  for i in 0..a.len() { s += a[i] } return s }
fn sumB(a) { var s = 0  for i in 0..a.len() { s += a[i] } return s }
for k in 0..2000 { sumD(d)  sumF(f)  sumI(i3)  sumU(u3)  sumB(b) }
print(sumD(d), sumF(f), sumI(i3), sumU(u3), sumB(b)) // expect: 2475 1237.5 -50 14850000000 9900
// stores: f32s round
fn scaleD(a, k) { for i in 0..a.len() { a[i] = a[i] * k } }
fn scaleF(a, k) { for i in 0..a.len() { a[i] = a[i] * k } }
for k in 0..1500 { scaleD(d, 1)  scaleF(f, 1) }
scaleD(d, 0.1)
scaleF(f, 0.1)
print(d[3], f[3]) // expect: 0.15000000000000002 0.07500000298023224
// an f32 NaN reads as the one NaN
f[7] = 0 / 0
print(sumF(f) != sumF(f)) // expect: true
// another type, a list, an index out of range: the generic code
print(sumD(i3), sumD([1, 2, 3])) // expect: -50 6
fn at(a, i) { return a[i] }
for k in 0..2000 { at(d, k % 100) }
print(at(d, 99)) // expect: 4.95
try { at(d, 100) } catch e { print(e) } // expect: index 100 out of range (len 100)
// a loop's bound kept in a register across a loop with no calls in it, then calls after it (lower_alloc.h copies)
fn bins(c, order, begin, end) {
  var lo = 1e300
  for i in begin..end { var k = order[i]  if c[k] < lo { lo = c[k] } }
  var counts = u32s(4)
  for i in begin..end { var k = order[i]  var bin = floor((c[k] - lo) / 25)  if bin > 3 { bin = 3 }  counts[bin] += 1 }
  return [counts[0], counts[1], counts[2], counts[3]]
}
var order = u32s(n)
var c = f64s(n)
for i in 0..n { order[i] = (i * 7) % n  c[i] = (i * 37) % 101 }
for k in 0..2000 { bins(c, order, k % 10, n - k % 7) }
print(bins(c, order, 0, n)) // expect: [25, 25, 24, 26]
