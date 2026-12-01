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
