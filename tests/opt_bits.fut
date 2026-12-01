// & | ^ << >> on whole numbers inline in the optimizing tier (raw integers, each operand checked whole and a shift's
// count 0..63; anything else rt_binop's, as before), and % on numbers inline (a - b * floor(a / b)).
fn hash(s) {
  var h = 2166136261
  for i in 0..len(s) { h = ((h ^ s.byte(i)) * 16777619) & 0xffffffff }
  return h
}
fn bits(a, b) { return [a & b, a | b, a ^ b, a << (b & 7), a >> (b & 7), -a >> 1, a % 7, -a % 7, a % -7, a % 2.5] }
fn shifts(a, n) { return [a << n, a >> n] }
fn mod(a, b) { return a % b }
fn pack(r, g, b) { return r << 16 | g << 8 | b }
var t = 0
for r in 0..2000 { t += hash("fut{r % 10}") % 1000 + pack(r & 255, 2, 3) % 13 + bits(r, 13)[3] }
print(t)  // expect: 65013572
print(hash("hello"))  // expect: 2376587968
print(bits(1000, 13))  // expect: [8, 1005, 997, 32000, 31, -500, 6, 1, -1, 0]
print(bits(-6, 3))  // expect: [2, -5, -7, -48, -1, 3, 1, 6, -6, 1.5]
print(pack(255, 128, 1))  // expect: 16744449
// counts out of 0..63, as rt_binop: << gives 0, >> the sign
for r in 0..2000 { shifts(r, 3) }
print("{shifts(5, 64)} {shifts(-5, 64)} {shifts(5, -1)} {shifts(1, 62)}")  // expect: [0, 0] [0, -1] [0, 0] [4611686018427388000, 0]
// past 2^53 (still an int64: inline), not whole, or not a number: rt_binop's answer or its error
print(shifts(9007199254740993 * 4, 1))  // expect: [72057594037927940, 18014398509481984]
print("{shifts(-9223372036854775808, 1)} {bits(4611686018427387904 * 1.5, 3).slice(0, 3)}")  // expect: [0, -4611686018427388000] [0, 6917529027641082000, 6917529027641082000]
try { print(shifts(9223372036854775808, 1)) } catch e { print(e) }  // expect: '<<' needs whole numbers, got 9223372036854776000 and 1
try { print(shifts(1.5, 1)) } catch e { print(e) }  // expect: '<<' needs whole numbers, got 1.5 and 1
try { print(bits("x", 1)) } catch e { print(e) }  // expect: '&' needs whole numbers, got "x" and 1
// %: zero, infinities, NaN and negative zero, as before
for r in 0..2000 { mod(r, 7) }
print("{mod(7, 0)} {mod(1 / 0, 2)} {mod(5, 1 / 0)} {mod(-5, 1 / 0)} {mod(0 / 0, 3)} {1 / mod(-0, 5)} {1 / mod(-6, 3)}")  // expect: (0/0) (0/0) (0/0) (0/0) (0/0) 1e309 1e309
print("{mod(5.5, 2)} {mod(-5.5, 2)} {mod(1e300, 7)}")  // expect: 1.5 0.5 0
try { print(mod("a", 2)) } catch e { print(e) }  // expect: bad operands for '%': string and number
