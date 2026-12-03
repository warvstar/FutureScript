// The same program computes the same bits on every platform: std/math is the runtime's own (not libm or JavaScript's
// Math), no multiply-add is fused, and seed() fixes random(). These fingerprints are every bit of thousands of
// results; the native and wasm suites both run this file, so both must produce exactly these numbers.
import "std/math"

fn mant(x) {  // x's exact bits as [exponent, 53-bit mantissa]: halving and doubling are exact
  if x != x { return [9999, 0] }
  if x == 0 { return [0, 0] }
  var a = x
  var s = 1
  if a < 0 { a = -a s = -1 }
  if a > 1e308 * 10 { return [s * 8888, 0] }
  var e = 0
  while a >= 2 { a = a / 2 e += 1 }
  while a < 1 { a = a * 2 e -= 1 }
  return [s * (e + 2000), a * 4503599627370496]
}
var P = 1000000007
fn mix(h, x) {
  var m = mant(x)
  return (h * 31 + m[1] % P + m[0] + 3000) % P
}
fn fingerprint(f, n) {
  var h = 7
  for i in 0..n { h = mix(h, f(i)) }
  return h
}

test "math: every bit of thousands of results" {
  var x = fn(i) { return (i - 2500) * 0.0123456789 + i * 1e-9 }
  expect fingerprint(fn(i) { return math.sin(x(i) * 100) }, 5000) == 417066743
  expect fingerprint(fn(i) { return math.cos(x(i) * 1e7) }, 5000) == 326710294
  expect fingerprint(fn(i) { return math.tan(x(i)) }, 5000) == 291223666
  expect fingerprint(fn(i) { return math.exp(x(i) * 20) }, 5000) == 394584554
  expect fingerprint(fn(i) { return math.log(i * 0.37 + 1e-3) }, 5000) == 298380439
  expect fingerprint(fn(i) { return math.log2(i * 3.7 + 1e-3) + math.log10(i * 0.11 + 2) }, 5000) == 750132313
  expect fingerprint(fn(i) { return math.pow(i * 0.013 + 0.5, x(i)) }, 5000) == 665319785
  expect fingerprint(fn(i) { return math.atan2(x(i), 1 - x(i) * x(i)) + math.atan(x(i) * 9) }, 5000) == 176525685
  expect fingerprint(fn(i) { return math.asin(x(i) / 31) + math.acos(x(i) / 33) }, 5000) == 987101440
  expect fingerprint(fn(i) { return math.cbrt(x(i) * 1e5) + math.hypot(x(i), i) }, 5000) == 806000574
  expect fingerprint(fn(i) { return sqrt(i * 1.1) + floor(x(i)) + (x(i) % 0.7) }, 5000) == 366241205
}

test "exact where exact is representable" {
  expect [math.pow(10, 3), math.pow(2, -3), math.log2(1024), math.log10(1e6), math.cbrt(-27), math.hypot(3, 4)] == [1000, 0.125, 10, 6, -3, 5]
  expect [math.sin(0), math.cos(0), math.log(1), math.exp(0), math.atan2(0, -1)] == [0, 1, 0, 1, math.pi]
}

fn floorScalar(x: f32): num { return floor(x) }
fn floorValue(x) { return floor(x) }

test "scalar floor preserves rounding and the elementwise fallback" {
  for i in 0..2000 {
    var x: f32 = f32(i) / 2 - 500.25
    var expected = i % 2 == 0 ? i / 2 - 501 : (i - 1) / 2 - 500
    expect floorScalar(x) == expected && floorValue(x) == expected
  }
  expect f32Bits(floorScalar(-0.0)) == 0x80000000
  expect floorValue(vec2f(-0.25, 1.75)) == vec2f(-1, 1)
  expect throws { floorValue([-0.25, 1.75]) } == "floor() expects a number or a vector, got list"
}

fn toSignedWord(x: f32): i32 { return i32(x) }
fn toUnsignedWord(x: f32): u32 { return u32(x) }
fn offsetSignedWord(x: f32, offset: i32): i32 { return i32(x) + offset }

test "hot f32 casts keep saturation, NaN and negative zero" {
  for i in 0..2000 {
    var x: f32 = f32(i) + 0.75
    expect toSignedWord(x) == i && toUnsignedWord(x) == i
    expect toSignedWord(-x) == -i
    expect offsetSignedWord(-x, 1) == 1 - i
  }
  expect toSignedWord(4294967296.0) == 2147483647
  expect toUnsignedWord(4294967296.0) == 4294967295
  expect toSignedWord(-4294967296.0) == -2147483648
  expect toSignedWord(f32FromBits(0x7f800000)) == 2147483647
  expect toSignedWord(f32FromBits(0xff800000)) == -2147483648
  expect offsetSignedWord(f32FromBits(0x7f800000), 1) == -2147483648
  expect toUnsignedWord(-4294967296.0) == 0
  expect toSignedWord(f32FromBits(0x7fc00000)) == 0 && toUnsignedWord(f32FromBits(0x7fc00000)) == 0
  expect f32Bits(toSignedWord(-0.25)) == 0x80000000 && f32Bits(toUnsignedWord(-0.25)) == 0x80000000
  expect f32Bits(toSignedWord(f32FromBits(0x80000000))) == 0x80000000
}

test "a chaotic loop: any difference in any bit would grow until it showed" {
  var v = 0.123456789
  var w = 0.5
  for i in 0..100000 {
    v = 3.99 * v * (1 - v)
    w = math.sin(w * 3 + v) * 0.9 + math.exp(-v) * 0.1
  }
  expect mix(mix(7, v), w) == 373963793
}

test "seed fixes random()" {
  seed(42)
  var a = fingerprint(fn(i) { return random() }, 1000)
  seed(42)
  expect fingerprint(fn(i) { return random() }, 1000) == a
  expect a == 778270791
  seed(43)
  expect fingerprint(fn(i) { return random() }, 1000) != a
  expect throws { seed(1.5) } == "seed() expects a whole number, got 1.5"
}

test "seed is a random effect" {
  fn() ! random { seed(1) }()
  var s = seed
  expect throws { fn() ! { s(1) }() } != nil      // through a value: at run time
  expect run({source: "fn f() ! \{ seed(1) }"}).err.has("seed() performs random, which f() does not declare")
}
