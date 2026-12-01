// Loops over f64s run several iterations at once where the machine has vectors (Passes::vectorize: x86_64's AVX2 or
// AVX-512), giving the scalar code's bits: each lane's + - * / sqrt and negation are the scalar ones. The tail, a loop
// not from 0, the same buffer twice, NaNs, -0 and infinities.
fn axpy(a, b, k) { for i in 0..a.len() { b[i] = b[i] + a[i] * k } }
fn mix(a, b, c) { for i in 0..a.len() { c[i] = -(a[i] - b[i]) / 3 + sqrt(a[i]) } }
fn some(a, b, from, to) { for i in from..to { b[i] = a[i] * a[i] - 1 } }
fn twice(a) { for i in 0..a.len() { a[i] = a[i] * 2 + 1 } }
var n = 1003
var a = f64s(n)
var b = f64s(n)
var c = f64s(n)
for i in 0..n { a[i] = i * 1.25  b[i] = i % 7 }
for r in 0..3000 { axpy(a, b, 0.001) }
for r in 0..3000 { mix(a, b, c) }
var s = 0
for i in 0..n { s = s + b[i] * 3 + c[i] }
print(s, b[0], b[1002], c[5], c[1002]) // expect: 6105583.019780739 0 3758.5000000001405 8.333333333333712 870.724010071753
var d = f64s(n)
for r in 0..3000 { some(a, d, 5, 998) }
print(d[4], d[5], d[997], d[998]) // expect: 0 38.0625 1553138.0625 0
var e = f64s(13)
for i in 0..13 { e[i] = i }
for r in 0..2000 { twice(e) }
print(e[0], e[12]) // expect: 1e309 1e309
var f = f64s(10)
for i in 0..10 { f[i] = i - 5 }
for r in 0..1500 { twice(f) }
print(f[2] == f[2], f[5]) // expect: true 1e309
// NaN, -0, infinity: each lane as the scalar code
var g = f64s(16)
var h = f64s(16)
var z = f64s(16)
fn odd(a, b, c) { for i in 0..a.len() { c[i] = -a[i] / b[i] + sqrt(a[i] - 1) } }
for i in 0..16 { g[i] = i - 3  h[i] = i % 4 }
for r in 0..3000 { odd(g, h, z) }
var out = []
for i in 0..16 { out.push(z[i] != z[i] ? "nan" : z[i] == 0 ? (1 / z[i] < 0 ? "-0" : "0") : z[i]) }
print(out) // expect: ["nan", "nan", "nan", "nan", -1e309, -1, -0.08578643762690485, 0.39871747423554393, -1e309, -3.76393202250021, -1.0505102572168221, -0.020915355602075802, -1e309, -7, -2.3377223398316205, -0.6833752096446002]
// lengths about the vector width and the 4 vectors at a time
fn sc(a, b, k) { for i in 0..a.len() { b[i] = a[i] * k + 1 } }
var w1 = f64s(64)
var w2 = f64s(64)
for r in 0..1500 { sc(w1, w2, 2) }
var lens = []
for n in [0, 1, 3, 4, 7, 8, 9, 15, 16, 17, 31, 33, 63, 65] {
  var a1 = f64s(n)
  var b1 = f64s(n)
  for i in 0..n { a1[i] = i + 1 }
  for r in 0..1500 { sc(a1, b1, 2) }
  var s1 = 0
  for i in 0..n { s1 = s1 + b1[i] * (i + 1) }
  lens.push(s1)
}
print(lens) // expect: [0, 3, 34, 70, 308, 444, 615, 2600, 3128, 3723, 21328, 25619, 172704, 189475]
// ways that part and meet again: each lane both ways, the way it takes chosen (a phi), its stores only (an if's);
// a NaN fails each compare but !=; -0 == 0
fn relu(a, b) { for i in 0..a.len() { b[i] = a[i] < 0 ? 0 : a[i] } }
fn ab(x) { return x < 0 ? -x : x }
fn absf(a, b) { for i in 0..a.len() { b[i] = ab(a[i]) } }
fn absd(a, b) { for i in 0..a.len() { if a[i] < 0 { b[i] = -a[i] } else { b[i] = a[i] } } }
fn clamp(a, b, lo, hi) { for i in 0..a.len() { b[i] = a[i] < lo ? lo : a[i] > hi ? hi : a[i] } }
fn some2(a, b) { for i in 0..a.len() { if a[i] >= 2 { b[i] = a[i] * 10 } } }
fn preds(a, b, c) { for i in 0..a.len() { c[i] = (a[i] == b[i] ? 1 : 0) + (a[i] != b[i] ? 2 : 0) + (a[i] <= b[i] ? 4 : 0) + (a[i] >= b[i] ? 8 : 0) + (a[i] > b[i] ? 16 : 0) } }
var xs = [-3, -0.5, 0, -0, 0.25, 1, 2, 2.5, 3, 7, 1e309, -1e309, 0 / 0, 4, -4, 2, 5, 6, -6, 0.75, 9]
var p = f64s(xs.len())
var q = f64s(xs.len())
var o = f64s(xs.len())
for i in 0..xs.len() { p[i] = xs[i]  q[i] = xs[(i * 7) % xs.len()] }
fn show(t) { var r = []  for i in 0..t.len() { r.push(t[i] != t[i] ? "nan" : t[i] == 0 && 1 / t[i] < 0 ? "-0" : t[i]) }  return r }
for r in 0..2000 { relu(p, o) }
print(show(o)) // expect: [0, 0, 0, "-0", 0.25, 1, 2, 2.5, 3, 7, 1e309, 0, "nan", 4, 0, 2, 5, 6, 0, 0.75, 9]
for r in 0..2000 { absf(p, o) }
print(show(o)) // expect: [3, 0.5, 0, "-0", 0.25, 1, 2, 2.5, 3, 7, 1e309, 1e309, "nan", 4, 4, 2, 5, 6, 6, 0.75, 9]
for r in 0..2000 { absd(p, o) }
print(show(o)) // expect: [3, 0.5, 0, "-0", 0.25, 1, 2, 2.5, 3, 7, 1e309, 1e309, "nan", 4, 4, 2, 5, 6, 6, 0.75, 9]
for r in 0..2000 { clamp(p, o, -1, 2.5) }
print(show(o)) // expect: [-1, -0.5, 0, "-0", 0.25, 1, 2, 2.5, 2.5, 2.5, 2.5, -1, "nan", 2.5, -1, 2, 2.5, 2.5, -1, 0.75, 2.5]
for i in 0..o.len() { o[i] = -7 }
for r in 0..2000 { some2(p, o) }
print(show(o)) // expect: [-7, -7, -7, -7, -7, -7, 20, 25, 30, 70, 1e309, -7, -7, 40, -7, 20, 50, 60, -7, -7, 90]
for r in 0..2000 { preds(p, q, o) }
print(show(o)) // expect: [13, 6, 26, 26, 6, 26, 26, 13, 26, 26, 26, 6, 2, 26, 13, 26, 26, 26, 6, 6, 26]
// lists of numbers: their values are the numbers' bits; a vector with a value that is no number (or a list of bytes:
// true and false) is left to the loop's own iterations, none of its stores made
fn lsc(a, b, k) { for i in 0..a.len() { b[i] = a[i] * k + 1 } }
fn ltw(a) { for i in 0..a.len() { a[i] = a[i] < 3 ? a[i] * 2 + 1 : a[i] } }
var la = []
var lb = []
for i in 0..103 { la.push(i * 0.5)  lb.push(0) }
for r in 0..2000 { lsc(la, lb, 3) }
print(lb[0], lb[1], lb[50], lb[102]) // expect: 1 2.5 76 154
var lw = []
for i in 0..64 { lw.push(i - 3) }
for r in 0..2000 { ltw(lw) }
var lc = []
for i in 0..41 { lc.push(i - 20) }
for r in 0..3 { ltw(lc) }
print(lc) // expect: [-153, -145, -137, -129, -121, -113, -105, -97, -89, -81, -73, -65, -57, -49, -41, -33, -25, -17, -9, -1, 3, 3, 5, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20]
la[37] = "x"
try { lsc(la, lb, 2) } catch e { print(e) } // expect: bad operands for '*': string and number
print(lb[35], lb[36], lb[37], lb[38]) // expect: 36 37 56.5 58
var ln = [1, 2, 3, 4, 5, 6, 7, 8, 9, nil, 11, 12]
try { ltw(ln) } catch e { print(e) } // expect: bad operands for '<': nil and number
print(ln) // expect: [3, 5, 3, 4, 5, 6, 7, 8, 9, nil, 11, 12]
var lt = [true, false, true, true, false, true, false, false, true]
var lo = []
for i in 0..9 { lo.push(0) }
try { lsc(lt, lo, 2) } catch e { print(e) } // expect: bad operands for '*': bool and number
print(lo) // expect: [0, 0, 0, 0, 0, 0, 0, 0, 0]
// the same list (or buffer) as two: a read after a store there sees it
fn cp2(a, b) { for i in 0..a.len() { b[i] = a[i] + 1  a[i] = b[i] * 2 } }
fn cq2(a, b) { for i in 0..a.len() { b[i] = a[i] + 1  a[i] = b[i] * 2 } }
var lx = []
var fx = f64s(30)
for i in 0..30 { lx.push(i)  fx[i] = i }
for r in 0..1500 { cp2(lx, lx) }
for r in 0..1500 { cq2(fx, fx) }
print(lx[1] == fx[1], lx[29] == fx[29], lx[2] > 1e300) // expect: true true true
// other buffer types read as doubles exactly (an f32 NaN as the one NaN; u32s from 2^31 up), f32s stored rounded
fn cvF(a, o) { for i in 0..a.len() { o[i] = a[i] * 3 } }
fn cvI(a, o) { for i in 0..a.len() { o[i] = a[i] * 3 } }
fn cvU(a, o) { for i in 0..a.len() { o[i] = a[i] * 3 } }
fn cvB(a, o) { for i in 0..a.len() { o[i] = a[i] * 3 } }
fn toF(a, o) { for i in 0..a.len() { o[i] = a[i] / 3 } }
var nt = 37
var tf = f32s(nt)
var ti = i32s(nt)
var tu = u32s(nt)
var tb = u8s(nt)
var td = f64s(nt)
var to = f32s(nt)
for i in 0..nt { tf[i] = i * 0.1 - 1  ti[i] = i * 99999999 - 1800000000  tu[i] = i * 110000000  tb[i] = i * 7 }
tf[5] = 0 / 0
tf[6] = 1e300
tf[7] = -0.0
fn sum3(t) { var s = 0  for i in 0..t.len() { s = s + (t[i] != t[i] || t[i] == 1e309 || t[i] == -1e309 ? 1000 : t[i]) * (i + 1) }  return s }
for r in 0..2000 { cvF(tf, td) }
print(sum3(td), td[5] != td[5], td[6], 1 / td[7]) // expect: 15977.19998987019 true 1e309 -1e309
for r in 0..2000 { cvI(ti, td) }
print(sum3(td), td[0], td[36]) // expect: 1265399949384 -5400000000 5399999892
for r in 0..2000 { cvU(tu, td) }
print(sum3(td), td[18], td[36]) // expect: 5567760000000 5940000000 11880000000
for r in 0..2000 { cvB(tb, td) }
print(sum3(td), td[36]) // expect: 354312 756
for i in 0..nt { td[i] = i * 1.37 - 20 }
td[3] = 0 / 0
td[4] = 1e300
for r in 0..2000 { toF(td, to) }
print(sum3(to), to[3] != to[3], to[4], to[10]) // expect: 12063.60000565648 true 1e309 -2.0999999046325684
// a number from before the loop checked in one way only: checked when VLOOP starts (a string: the loop's own raises)
fn clampI(a, b, lo, hi) { for i in 0..a.len() { b[i] = a[i] < lo ? lo : a[i] > hi ? hi : a[i] } }
var ca = f64s(50)
var cb = f64s(50)
for i in 0..50 { ca[i] = i }
for r in 0..2000 { clampI(ca, cb, 10, 30) }
print(cb[0], cb[20], cb[49]) // expect: 10 20 30
try { clampI(ca, cb, "x", 30) } catch e { print(e) } // expect: bad operands for '<': number and string
