// u32 and i32 arithmetic wraps, in every tier: the optimizing tier's inline integer code (each fn here runs hot)
// against the helper's (rt_binop), and an untyped side checked to be one where it meets a typed one.
fn add(a: u32, b: u32): u32 { return a + b }
fn sub(a: u32, b: u32): u32 { return a - b }
fn mul(a: u32, b: u32): u32 { return a * b }
fn shl(a: u32, b: u32): u32 { return a << b }
fn shr(a: i32, b: u32): i32 { return a >> b }
fn isub(a: i32, b: i32): i32 { return a - b }
fn imul(a: i32, b: i32): i32 { return a * b }
fn mixed(a: u32, b) { return a + b }      // b untyped: checked to be a u32
fn bits(a: i32, b: i32): i32 { return (a ^ b) & (a | 0x7fff) }
var s = 0
for r in 0..3000 {
  s += add(r, 4294967000) + sub(r, 1) + mul(r, 2863311531) + shl(r, 31) + shr(0 - r, 2) + isub(0 - r, 2147483647)
  s += imul(r, 1000000) + mixed(r, 7) + bits(r, 0 - r)
}
print(s)  // expect: 16064953666798
print([add(4294967295, 1), sub(0, 1), mul(4294967295, 4294967295), shl(3, 31), shl(1, 32), shl(1, 33)])  // expect: [0, 4294967295, 1, 2147483648, 1, 2]
print([shr(-8, 1), shr(-1, 31), shr(-8, 33), isub(-2147483648, 1), imul(65536, 65536), imul(-7, 3)])  // expect: [-4, -1, -4, 2147483647, 0, -21]
print([mixed(4294967295, 1), bits(-1, 5)])  // expect: [0, -6]
fn tryIt(f) { try { return f() } catch e { return e } }
print(tryIt(fn() { return mixed(1, 0.5) }))  // expect: the right side of + must be u32 (it meets one), got the number 0.5
print(tryIt(fn() { return mixed(1, -1) }))  // expect: the right side of + must be u32 (it meets one), got the number -1
print(tryIt(fn() { return mixed(1, "x") }))  // expect: 1x
var k: u32 = 4294967290
for i in 0..10 { k += 1 }
var j: i32 = 2147483640
for i in 0..10 { j *= 2 }
print([k, j, u32(-1.5), u32(1e10), i32(3e9), u32(j), i32(4294967295), num(k) + 0.5])  // expect: [4, -8192, 0, 1410065408, -1294967296, 4294959104, -1, 4.5]
// (a whole literal wraps as a whole number does: u32(1e10); a number that isn't whole truncates and saturates: u32(-1.5))
// a u32's or i32's counter in a loop is kept a raw integer (its checks of whole and in range folded, its compares on
// the integers): the same values at the edges, and a deopt mid-loop resumes with the right one
fn upI(from: i32, n) { var i: i32 = from var c = 0 while c < n { i += 1 c += 1 } return i }
fn downU(from: u32, n) { var k: u32 = from var c = 0 while c < n { k -= 1 c += 1 } return k }
fn below(lim: i32) { var i: i32 = -0 var s = 0 while i < lim { s += i i += 1 } return [i, s] }
fn adds(n, x) { var i: i32 = 0 var t = 0 while i < n { t += x i += 1 } return [i, t] }
for r in 0..3000 { upI(5, 20) downU(5, 20) below(30) adds(10, 1) }
print([upI(2147483640, 10), downU(3, 5), below(5), below(0), adds(4, 0.5)])  // expect: [-2147483646, 4294967294, [5, 10], [-0, 0], [4, 2]]
print(adds(3, "a"))  // expect: [3, "0aaa"]
fn sg(x) { var s = 1 if x < 0 { s = -1 } return s * 3 }  // (a phi of constants below 0 stays a number: on wasm a raw -1 isn't one)
for r in 0..3000 { sg(r - 1500) }
print([sg(-5), sg(5)])  // expect: [-3, 3]
// entered mid-loop (OSR, called once): the counter checked once to be an i32 or u32 where the loop is entered
fn longI(n) { var i: i32 = 2147483000 var c = 0 var s = 0.5 while c < n { s = s * 0.5 + 1 i += 1 c += 1 } return [i, s] }
fn longU(n) { var k: u32 = 5 var z: i32 = -0 var c = 0 while c < n { k -= 3 c += 1 } return [k, z, c] }
print(longI(400000))  // expect: [-2147084296, 2]
print(longU(400000))  // expect: [4293767301, -0, 400000]

fn inferredCounter(start: u32, n) {
  var count = start
  for i in 0..n { count += 1 }
  return count
}
fn dynamicCounter(start: u32, step) {
  var count = start
  count += step
  return count
}
fn replacedCounter(start: u32) {
  var count = start
  count += 1
  count = "done"
  return count + "!"
}
print(inferredCounter(4294967295, 2))  // expect: 1
for i in 0..3000 { inferredCounter(4294967295, 2) dynamicCounter(4294967295, 1) }
print([inferredCounter(4294967295, 2), dynamicCounter(4294967295, 1), dynamicCounter(1, "x"), replacedCounter(4294967295)])  // expect: [1, 4294967296, "1x", "done!"]
