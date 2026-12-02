// Prototype std/js helpers: JS operator semantics over fut values (phase 0 measurement only).
pub fn rem(a, b) {  // JS %: truncated (sign of a); fut's % is floored (sign of b)
  var r = a % b
  if r != 0 && (a < 0) != (b < 0) { return r - b }
  return r
}
pub fn truthy(x) {  // JS truthiness: also 0, NaN and "" are falsy
  if x == nil || x == false { return false }
  if x == true { return true }
  var t = typeOf(x)
  if t == "number" { return x != 0 && x == x }
  if t == "string" { return x != "" }
  return true
}
pub fn asInt32(x) {  // ToInt32
  if x >= -2147483648 && x <= 2147483647 && x == int(x) { return x }
  if x != x || x == 1 / 0 || x == -1 / 0 { return 0 }
  var n = int(x) % 4294967296
  if n >= 2147483648 { n -= 4294967296 }
  return n
}
pub fn shl(a, b) {
  var s = asInt32(b) & 31
  return asInt32((asInt32(a) & ((1 << (32 - s)) - 1)) << s)
}
pub fn bor(a, b) { return asInt32(a) | asInt32(b) }
pub fn xor(a, b) { return asInt32(a) ^ asInt32(b) }
