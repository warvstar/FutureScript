// f32 is a number rounded to the nearest f32 where it is stored (a typed var, parameter, result or class field), and
// its + - * / % round each step, as a gpu fn's do: in every tier (each fn here runs hot), on every arch.
fn add(a: f32, b: f32): f32 { return a + b }
fn axpy(a: f32, x: f32, y: f32): f32 { return a * x + y }   // two roundings, never one fma
fn div(a: f32, b: f32): f32 { return a / b }
fn mod(a: f32, b: f32): f32 { return a % b }
fn lit(a: f32): f32 { return a * 0.1 }                       // 0.1 rounded first, as WGSL's
fn mixed(a: f32, b): f32 { return a + b }                    // b untyped: checked to be a number, rounded
fn sum(n): f32 { var s: f32 = 0 for i in 0..n { s += 0.1 } return s }
var t: num = 0
for r in 0..3000 { t += add(r, 0.1) + axpy(1.1, r, 0.3) + div(r, 3) + mod(r, 0.7) + lit(r) + mixed(r, 0.2) }
print(t)  // expect: 15897400.137285039
print([add(0.1, 0.2), axpy(16777217, 1, 1), div(1, 3), mod(-7.5, 2), lit(3), sum(10)])  // expect: [0.30000001192092896, 16777216, 0.3333333432674408, 0.5, 0.30000001192092896, 1.0000001192092896]
fn tryIt(f) { try { return f() } catch e { return e } }
print(tryIt(fn() { return mixed(1, "x") }))  // expect: the result of mixed() must be f32, got the string "1x"
print(tryIt(fn() { return mixed(1, nil) }))  // expect: the right side of + must be an f32 (it meets one), got nil
var x: f32 = 0.1
class P { var v: f32 = 0 }
var p = P()
p.v = 1 / 3
print([x, p.v, f32(16777217), num(x) * 2, x == 0.1, f32(1e40)])  // expect: [0.10000000149011612, 0.3333333432674408, 16777216, 0.20000000298023224, false, 1e309]
// in the optimizing tier (a64, x64) a chain of an f32's + - * / is computed in singles: the same bits as each step
// rounded. Entered at a call, and at the loop's top (OSR); its value read as a number (a comparison, num(s), a list)
fn chain(n, k: f32): f32 { var s: f32 = 0 for i in 0..n { s = s * k + 0.1 } return s }
fn quot(n, k: f32): f32 { var s: f32 = 1 for i in 0..n { s = s / k - 0.3 } return s }
fn seen(n, k: f32) { var s: f32 = 0.5 var hi = 0 var out = [] for i in 0..n { s = s * k + 1 if s > 2 { hi += 1 s = s - 1.5 } } out.push(s) return [hi, num(s) * 2, out] }
fn mixK(n, k: f32, m) { var s: f32 = 0 for i in 0..n { s = s * k + m } return s }
print(chain(3000000, 0.75))  // expect: 0.3999999463558197
for r in 0..2000 { chain(50, 0.75) quot(20, 1.1) seen(30, 1.25) mixK(10, 0.5, 0.25) }
print([chain(50, 0.75), chain(3, 1.5), quot(20, 1.1), quot(5, 0), seen(30, 1.25), seen(40000, 1.0001)])  // expect: [0.3999997675418854, 0.4749999940395355, -2.660832166671753, 1e309, [26, 3.2670130729675293, [1.6335065364837646]], [26669, 3.842926263809204, [1.921463131904602]]]
print([mixK(10, 0.5, 0.25), mixK(10, 0.5, 1 / 3), tryIt(fn() { return mixK(10, 0.5, "x") })])  // expect: [0.49951171875, 0.666015625, "var 's' must be f32, got the string \"0x\""]
