// Typed fields keep the cached store: a u32 or i32 field's store checks inline (whole, in range) in every tier.
class P { var a: u32 = 0  var b: i32 = 0  var c: num = 0  var d = nil }
fn put(p, x, y) { p.a = x  p.b = y  p.c = x + y  p.d = x  return p.a + p.b }
var p = P()
var t = 0
for r in 0..5000 { t += put(p, r * 859093, -r * 429000) }
print("{t} {p.a} {p.b}")  // expect: 5375087267500 4294605907 -2144571000
fn tryPut(x, y) { try { put(P(), x, y) return "ok" } catch e { return e } }
print([tryPut(4294967295, -2147483648), tryPut(-0, 2147483647), tryPut(0, -0)])  // expect: ["ok", "ok", "ok"]
print(tryPut(-1, 0))  // expect: field 'a' of P must be u32, got the number -1
print(tryPut(4294967296, 0))  // expect: field 'a' of P must be u32, got the number 4294967296
print(tryPut(0.5, 0))  // expect: field 'a' of P must be u32, got the number 0.5
print(tryPut(0 / 0, 0))  // expect: field 'a' of P must be u32, got the number (0/0)
print(tryPut(1, 2147483648))  // expect: field 'b' of P must be i32, got the number 2147483648
print(tryPut(1, -2147483649))  // expect: field 'b' of P must be i32, got the number -2147483649
print(tryPut(1, 1.5))  // expect: field 'b' of P must be i32, got the number 1.5
print(tryPut("s", 0))  // expect: field 'a' of P must be u32, got the string "s"
print(tryPut(1, 1 / 0))  // expect: field 'b' of P must be i32, got the number 1e309
