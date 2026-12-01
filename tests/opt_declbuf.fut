// A var declared a buffer: its elements inline from the declaration alone (no feedback needed), the index checked.
fn dot(a: f64s, b: f64s, n) { var s = 0 for i in 0..n { s += a[i] * b[i] } return s }
fn fill(a: f32s, n) { for i in 0..n { a[i] = i * 0.5 } return a[n - 1] }
fn sumU(a: u32s) { var s = 0 for i in 0..a.len() { s += a[i] } return s }
fn sumB(a: u8s) { var s = 0 for i in 0..a.len() { s += a[i] } return s }
var xs = f64s(100)
var ys = f64s(100)
for i in 0..100 { xs[i] = i ys[i] = 100 - i }
var fs = f32s(64)
var us = u32s(10)
var bs = u8s(10)
for i in 0..10 { us[i] = 4000000000 + i bs[i] = 250 + i % 5 }
var t = 0
for r in 0..3000 { t += dot(xs, ys, 100) + fill(fs, 64) + sumU(us) + sumB(bs) }
print(t)  // expect: 120000507739500
fn tryIt(f) { try { return f() } catch e { return e } }
print(tryIt(fn() { return dot(xs, ys, 101) }))  // expect: index 100 out of range (len 100)
print(tryIt(fn() { return fill(fs, 65) }))  // expect: index 64 out of range (len 64)
print(tryIt(fn() { return dot(xs, ys, -1) }))  // expect: 0
fn at(a: f64s, i) { return a[i] }
fn put(a: f64s, i, v) { a[i] = v return a[i] }
for r in 0..3000 { at(xs, r % 100) put(ys, r % 100, r) }
print([at(xs, 3), tryIt(fn() { return at(xs, "a") }), tryIt(fn() { return at(xs, -1) }), tryIt(fn() { return at(xs, 100) }), at(xs, 2.5)])  // expect: [3, "index a out of range (len 100)", "index -1 out of range (len 100); use b[b.len() - 1] for the last element", "index 100 out of range (len 100)", 2]
print([put(ys, 1, 7), tryIt(fn() { return put(ys, 1, "s") }), tryIt(fn() { return put(ys, 100, 1) }), tryIt(fn() { return put(freeze(f64s(2)), 0, 1) })])  // expect: [7, "cannot store string in f64s: it holds numbers", "index 100 out of range (len 100)", "this f64s is frozen (freeze() made it), so it never changes: thaw() gives a copy you may change"]
fn get32(a: f32s, i) { return a[i] }
var nf = f32s(2)
nf[0] = 0.1
nf[1] = 0 / 0
var g = 0
for r in 0..3000 { g += get32(nf, 0) }
print([get32(nf, 0), get32(nf, 1), get32(nf, 1) == get32(nf, 1), g > 300])  // expect: [0.10000000149011612, (0/0), false, true]

// for x in xs, xs declared a buffer: the next number inline
fn total(a: f64s) { var s = 0 for x in a { s += x } return s }
fn total32(a: f32s) { var s = 0 for x in a { s += x } return s }
fn totalU(a: u32s) { var s = 0 for x in a { s += x } return s }
fn totalB(a: u8s) { var s = 0 for x in a { s += x } return s }
fn early(a: f64s) { for x in a { if x > 50 { return x } } return -1 }
var tt = 0
for r in 0..3000 { tt += total(xs) + total32(nf.slice(0, 1)) + totalU(us) + totalB(bs) + early(xs) }
print([tt, total(f64s(0)), early(f64s(3)), total32(nf)])  // expect: [120000022698294.19, 0, -1, (0/0)]
