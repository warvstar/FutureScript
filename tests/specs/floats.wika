// Arithmetic reads its operands from the FP registers that locals live in, a left operand that is a local is read
// again after the right one instead of being saved, and -x is a negate. Each case here once went wrong, or could.
var G = 4.0
class Box { fn init(v) { self.v = v } }
fn id(x) { return x }

test "negation: -0, twice, of a field, and of a non-number" {
  var z = 0.0
  expect 1 / -z == -1 / 0
  expect 1 / -(-z) == 1 / 0
  var m = 3.0
  m = -m
  expect m == -3 && -m == 3
  expect -Box(2).v == -2
  var s = "x"
  expect throws { -s } == "bad operands for '-': number and string"
}
test "a left local is read again after a right operand that is not simple" {
  var a = 12.0
  expect a / G == 3          // a global
  expect 0 - a / G == -3     // the same, on the right of another operator
  expect a - id(2) == 10     // a call
  expect a * Box(2).v == 24  // a field
  expect a + [1, 2][1] == 14 // an index
  expect a / (a - 8) == 3    // itself
  var n = 5
  expect n * (n + 1) == 30   // a local that is not in an FP register
}
test "locals in slots, in a function with a try" {
  var a = 1.0 var b = 2.0 var c = 3.0 var d = 4.0 var e = 5.0 var f = 6.0 var g = 7.0 var h = 8.0 var i = 9.0
  var k = 10
  try { k = k * (i - h) + g / (a + b + c - d) } catch err { }
  expect k == 13.5 && -i == -9
}
test "a local in an FP register can take any value" {
  var b = 1.5
  b = b + "s"
  expect b == "1.5s"
  b = 2.0
  expect b / (b + 2) == 0.5
  var q = 1.0
  q = "str"
  expect q + q == "strstr"
  var w = 4.0
  w += w * w
  expect w == 20
  var v = 1.0
  expect throws { for i in 0..3 { v = v * 2 + i  if i == 1 { v = "s" + v } } } == "bad operands for '*': string and number"
}
test "a value from the slow path, then used as a number" {
  var x = 1.0
  var y = x + "" + 2   // a string, made by the runtime
  expect throws { x = x - y } == "bad operands for '-': number and string"
  var p = 0.0
  for o in [Box(1), Box(2)] { p += o.v * o.v }
  expect 0 - p / G == -1.25
}
test "comparisons read the FP registers too" {
  var x = 1.5
  var y = 2.5
  var n = 0
  while x * x + y * y < 100 { x = x * 1.5 y = -y * 1.5 n += 1 }
  expect n == 4 && y > 0
}

fn floorDivision(x: num, y: num): num { return floor(x / y) }
fn negatedFloorDivision(x: num, y: num): num { return -floor(x / y) }
fn floorAndQuotient(x: num, y: num): num {
  var quotient: num = x / y
  return floor(quotient) + quotient
}

test "hot floor divisions preserve the quotient, NaNs and signed zero" {
  for i in 0..24 {
    expect floorDivision(i, 4) == floor(i / 4)
    expect negatedFloorDivision(-i, 4) == -floor(-i / 4)
    expect floorAndQuotient(i, 4) == floor(i / 4) + i / 4
  }
  expect floorDivision(0, 0) != floorDivision(0, 0)
  expect floorDivision(1, 0) == 1 / 0
  expect 1 / floorDivision(-0.0, 2) == -1 / 0
  expect 1 / negatedFloorDivision(0, 2) == -1 / 0
}

fn negatedFloorSum(x: num, y: num): num { return -floor(x + y) }
fn floorAndSum(x: num, y: num): num {
  var sum: num = x + y
  return floor(sum) + sum
}

test "hot floor sums preserve the sum, NaNs and signed zero" {
  for i in 0..24 {
    expect negatedFloorSum(i, -0.125) == 1 - i
    expect floorAndSum(i, 0.125) == 2 * i + 0.125
  }
  expect 1 / negatedFloorSum(0.0, 0.0) == -1 / 0
  expect 1 / negatedFloorSum(-0.0, -0.0) == 1 / 0
  expect floorAndSum(1 / 0, -1 / 0) != floorAndSum(1 / 0, -1 / 0)
}

fn singleBits(x: num): num { return f32Bits(x) }
fn singleBitsPlus(x: num): num { return f32Bits(x) + 4294967295 }
fn dynamicSingleBits(x): num { return f32Bits(x) }

test "hot float32 bit conversion preserves numeric behavior" {
  for i in 0..32 {
    expect singleBits(1 + 2 ** -24) == 0x3f800000
    expect singleBitsPlus(-0.0) == 6442450943
    expect dynamicSingleBits(1) == 0x3f800000
  }
  expect singleBits(2 ** -149) == 1
  expect singleBits(-0.0) == 0x80000000
  expect singleBits(1 / 0) == 0x7f800000
  expect singleBits(f32FromBits(0x7fc12345)) == 0x7fc12345
  expect throws { dynamicSingleBits("x") } == "f32Bits() expects numbers, got string"
}

fn singleFromWord(x: u32): num { return f32FromBits(x) }
fn singleFromDynamic(x): num { return f32FromBits(x) }

test "hot float32 bit decoding preserves subnormals, NaNs and the input check" {
  for i in 0..32 { expect singleFromWord(0x3f800000) == 1 }
  expect singleFromWord(1) == 2 ** -149
  expect f32Bits(singleFromWord(0x80000000)) == 0x80000000
  expect singleFromWord(0x7f800000) == 1 / 0
  expect singleFromWord(0xff800000) == -1 / 0
  expect f32Bits(singleFromWord(0x7fc12345)) == 0x7fc12345
  expect throws { singleFromDynamic(-1) } == "f32FromBits() takes a u32, a whole number from 0 to 4294967295, got -1"
}

fn maskedFloatWord(bits: u32): num {
  var word: u32 = ((bits & 0x8000) << 16) | ((bits & 0x7fff) << 13)
  var value: f32 = f32FromBits(word)
  return value * f32(5.1922968585348276e33)
}

fn decodedWithoutSign(bits: u32): num {
  var word: u32 = bits & 0x7fffffff
  return f32FromBits(word)
}

test "hot masked bitcasts keep signed zero and check masks that still allow NaNs" {
  for i in 0..32 {
    expect maskedFloatWord(0x3c00) == 1
    expect decodedWithoutSign(0xbf800000) == 1
  }
  expect maskedFloatWord(1) == 2 ** -24
  expect 1 / maskedFloatWord(0x8000) == -1 / 0
  expect maskedFloatWord(0xbbff) == -(1 - 2 ** -11)
  expect f32Bits(decodedWithoutSign(0xffc12345)) == 0x7fc12345
}
