// u64 and i64 in plain code, in every tier: exact (a Wide, a box of the 64 bits), their arithmetic gpu fns' (+ - *
// wrap, / truncates, x / 0 is x, % floored for an i64, shifts mod 64), a number meeting one where the compiler knows it
// converting (whole and in range), and the box where no type is known.
fn fnv(s: str): u64 {  // FNV-1a, 64 bits: its offset and prime exact
  var h: u64 = 14695981039346656037
  for i in 0..s.len() {
    h = h ^ s.byte(i)
    h *= 1099511628211
  }
  return h
}
fn ops(a: u64, b: u64) { return [a + b, a - b, a * b, a / b, a % b, a & b, a | b, a ^ b, a << b, a >> b, ~a, -a] }
fn iops(a: i64, b: i64) { return [a + b, a - b, a * b, a / b, a % b, a >> 1, -a, a < b, a <= b, a > b] }
var big: u64 = 18446744073709551615
var hs = []
for r in 0..3000 { hs.push(fnv("x{r % 7}")) }
print([fnv("hello"), fnv(""), hs[2999], typeOf(hs[0])])  // expect: [11831194018420276491, 14695981039346656037, 644301752359546204, "u64"]
for r in 0..3000 { ops(r, 3) iops(r, -3) }
print(ops(big, 2))  // expect: [1, 18446744073709551613, 18446744073709551614, 9223372036854775807, 1, 2, 18446744073709551615, 18446744073709551613, 18446744073709551612, 4611686018427387903, 0, 1]
print(ops(7, 0))  // expect: [7, 7, 0, 7, 0, 0, 7, 7, 7, 7, 18446744073709551608, 18446744073709551609]
print(iops(-7, 2))  // expect: [-5, -9, -14, -3, 1, -4, 7, true, true, false]
print(iops(-9223372036854775808, -1))  // expect: [9223372036854775807, -9223372036854775807, -9223372036854775808, -9223372036854775808, 0, -4611686018427387904, -9223372036854775808, true, true, false]
// converting: a number where a u64 is stored (exact past 2^53 when it is), u64(x) and i64(x), num(x), u32(x)
var k: u64 = 2 ** 60
print([big, k + 1, typeOf(k), u64(-1), u64(-1.5), u64(1e30), i64(-1e30), i64(big), u64(i64(-2)), num(big), u32(big), f32(big)])  // expect: [18446744073709551615, 1152921504606846977, "u64", 18446744073709551615, 0, 18446744073709551615, -9223372036854775808, -1, 18446744073709551614, 18446744073709552000, 4294967295, 18446744073709552000]
// a u64 compares with a number by value, is a map key as the number is, and shows and sends its digits
var m = {}
m[u64(5)] = "five"
print([u64(5) == 5, 5 == u64(5), big == 18446744073709551615, big == 2 ** 64, m[5], json([big, i64(-3)]), "{big}"])  // expect: [true, true, true, false, "five", "[18446744073709551615,-3]", "18446744073709551615"]
// a number meets an untyped u64: an error (where the compiler can't know, a literal would mean two things)
var u = [big][0]
fn tryIt(f) { try { return f() } catch e { return e } }
print(tryIt(fn() { return u + 1 }))  // expect: a u64 meets a number under '+': convert one (u64(x), or num(k)), or declare the untyped side's type, which a number then adapts to
print([u + u64(1), u == big, -u, u & big])  // expect: [0, true, 1, 18446744073709551615]
fn need(x: u64) { return x }
var neg = -1  // (untyped: need(-1) itself is a compile error, [mix])
print(tryIt(fn() { return need(neg) }))  // expect: argument 'x' of need() must be u64, got the number -1
print(tryIt(fn() { return need(i64(-1)) }))  // expect: argument 'x' of need() must be u64, got i64 -1
var over63 = 9223372036854775808
print(tryIt(fn() { return iops(over63, 1) }))  // expect: argument 'a' of iops() must be i64, got the number 9223372036854776000
class Acc { var total: u64 = 18446744073709551615 }
var acc = Acc()
print([acc.total, typeOf(acc.total)])  // expect: [18446744073709551615, "u64"]
acc.total = 3
print([acc.total + u64(1), typeOf(acc.total)])  // expect: [4, "u64"]
print("{fnv("hello"):x} {i64(-255):x} {big:,} {big:016X} {u64(5):08b}")  // expect: a430d84680aabd0b -ff 18,446,744,073,709,551,615 FFFFFFFFFFFFFFFF 00000101
var kk: u64 = 5
print(kk + "x", "y" + kk)  // expect: 5x y5
fn maybe(x: u64?) { return x }
var mw = []
for r in 0..3000 { mw.push(maybe(r % 2 == 0 ? r : nil)) }
print([typeOf(mw[2998]), mw[2999], typeOf(maybe(3))])  // expect: ["u64", nil, "u64"]
// lists, maps and shapes: a literal written where the type is converts (exact past 2^53 where the compiler knows the
// type); a typed list's stores convert; a number inside one built elsewhere is not a u64, and raises
fn total(xs: list<u64>): u64 {
  var s: u64 = 0
  for x in xs { s += x }
  return s
}
fn keyed(p: {k: u64, w: f32}) { return [p.k * p.k, p.w] }
var ks: list<u64> = [1, 18446744073709551615]
var nest: map<str, list<i64>> = {a: [-9223372036854775808, 5]}
var tot = []
for r in 0..3000 { tot.push(total([r, 4294967296])) ks.push(r) }
print([ks[1], typeOf(ks[0]), typeOf(ks[3001]), tot[2999], nest["a"][0], typeOf(nest["a"][1])])  // expect: [18446744073709551615, "u64", "u64", 4294970295, -9223372036854775808, "i64"]
print(keyed({k: 4294967296, w: 0.1}))  // expect: [0, 0.10000000149011612]
var made = [1, 2]
print(tryIt(fn() { return total(made) }))  // expect: argument 'xs' of total() must be list<u64>: [0] must be u64, got the number 1 (a number inside a list, map or shape stays as it is, since other code may hold it too: write the literal where the type is, var xs: list<u64> = [...], or convert each, lists.map(xs, u64))
print([total([u64(1), u64(2)]), typeOf(made[0]), tryIt(fn() { ks.push(-1) })])  // expect: [3, "number", "cannot store the number -1 in this list: it has been list<u64> since it passed as var 'ks', so what it holds must be u64"]
// in the optimizing tier a u64's or i64's + - * & | ^ << >> is on raw integers, the box made only where a value is
// used as one (a loop's values raw): the same values at the edges, an untyped side (a number, or a Wide: pass 2), a box
// each time one escapes, entered mid-loop (OSR) too
fn mixU(n, x): u64 { var h: u64 = 18446744073709551557 for i in 0..n { h = (h ^ x) * 0x100000001b3 + (h >> 61) - (h << 3) | 1 } return h }
fn mixI(n, x): i64 { var h: i64 = -9223372036854775807 for i in 0..n { h = (h + x) * 3 & (h >> 2) ^ (h << 65) } return h }
fn shifts(a: u64, b: i64, k) { return [a >> k, b >> k, a << k, b << k] }
fn keep(n) { var h: u64 = 1 var out = [] for i in 0..n { h = h * 3 + i out.push(h) } return [h, out[n - 1], typeOf(out[0])] }
for r in 0..3000 { mixU(5, r) mixI(5, r) shifts(r, -r, r % 70) keep(4) }
print([mixU(10, 7), mixI(10, -3), mixU(3, u64(18446744073709551615)), mixI(4, i64(-5))])  // expect: [7055947625796597673, -4611686018427386752, 667469533803255935, 7782220156096217106]
print([shifts(18446744073709551615, -9223372036854775808, 63), shifts(1, -1, 64), shifts(1, -1, 65), keep(50)])  // expect: [[1, -1, 9223372036854775808, 0], [1, -1, 1, -1], [0, -1, 2, -2], [12172405140888050850, 12172405140888050850, "u64"]]
print([tryIt(fn() { return mixU(3, 1.5) }), tryIt(fn() { return mixU(3, -1) }), tryIt(fn() { return mixU(3, "s") })])  // expect: ["the right side of ^ must be a u64 (it meets one), got the number 1.5", "the right side of ^ must be a u64 (it meets one), got the number -1", "bad operands for '^': u64 and string"]
fn longW(n) { var h: u64 = 7 var g: i64 = -7 var c = 0 while c < n { h = h * 6364136223846793005 + 1442695040888963407 g = g * 3 - c c += 1 } return [h, g] }
print(longW(300000))  // expect: [2327791245126927335, 137720857258396425]
// a comparison of u64s (unsigned) or i64s on the raw values, true or false (an if's test of it: a branch), and / and %
// raw (H_WDIV): x / 0 is x, x % 0 is 0, an i64's % floored, its least / -1 itself
fn below(n, lim: u64): num { var h: u64 = 1 var c = 0 for i in 0..n { h = h * 6364136223846793005 + 1 if h < lim { c += 1 } } return c }
fn cmps(a: u64, b: u64, c: i64, d: i64) { return [a < b, a <= b, a > b, a >= b, a == b, a != b, c < d, c <= d, c > d, c >= d, a < 3, 3 > a] }
fn divs(a: u64, b: u64, c: i64, d: i64) { return [a / b, a % b, c / d, c % d] }
fn dv(n, k: u64): u64 { var h: u64 = 18446744073709551557 var s: u64 = 0 for i in 0..n { h = h * 6364136223846793005 + 1 s = s + h / k + h % (k + 1) } return s }
for r in 0..3000 { below(5, 9223372036854775808) cmps(r, 7, -r, 3) divs(r, r % 3, -r, r % 3 - 1) dv(3, 7) }
print([below(1000, 9223372036854775808), cmps(18446744073709551615, 1, -1, 1), cmps(5, 5, 5, 5)])  // expect: [529, [false, false, true, true, false, true, true, true, false, false, false, false], [false, true, false, true, true, false, false, true, false, true, false, false]]
print([divs(18446744073709551615, 0, -9223372036854775808, -1), divs(7, 2, -7, 2), divs(7, 0, -7, 0), divs(5, 18446744073709551615, 7, -2), dv(1000, 7)])  // expect: [[18446744073709551615, 0, -9223372036854775808, 0], [3, 1, -3, 1], [7, 0, -7, 0], [0, 5, -3, -1], 4499902690514635843]
fn longC(n) { var h: u64 = 3 var c = 0 var k = 0 while k < n { h = h * 6364136223846793005 + 1 if h >= 9223372036854775808 { c += 1 } k += 1 } return [c, h % 1000] }
print(longC(300000))  // expect: [149893, 435]
