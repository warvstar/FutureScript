// Buffers: f64s, f32s, u32s, i32s and u8s hold numbers as 64- or 32-bit floats, 32-bit whole numbers or bytes, for
// speed, the GPU and C, outside every heap. Their length is fixed; each store is checked (and an f32 rounded), a `ptr`
// parameter of an extern fn gets their bytes, and sending one to another isolate moves it.
fn err(f) { try { f() } catch e { return "{e}" } return "" }

test "made from a length, a list or another buffer" {
  expect f32s(3) == f32s([0, 0, 0])
  expect u32s([1, 2]).len() == 2 && len(u8s(5)) == 5
  expect i32s(u32s([7])) == i32s([7])
  expect "{f32s([1, 0.1, 2.5])}" == "f32s[1, 0.1, 2.5]"
  expect err(fn() { f32s(-1) }).has("expects a length")
  expect err(fn() { f32s("x") }).has("a length, a list or a buffer")
}

test "a str's bytes and back: u8s(s), b.text()" {
  var b = u8s("hé\n")
  expect b == u8s([104, 195, 169, 10]) && b.text() == "hé\n"
  var raw = u8s([0, 255, 128, 10]).text()  // (not UTF-8: kept as they are)
  expect raw.len() == 4 && raw.byte(1) == 255 && u8s(raw) == u8s([0, 255, 128, 10])
  expect u8s("").len() == 0 && u8s(0).text() == ""
  expect f32s([1]).text().len() == 4  // (any buffer's bytes)
  expect err(fn() { f32s("x") }).has("a length, a list or a buffer")
}

test "indexing, iterating and slicing" {
  var b = f32s(4)
  b[1] = 0.5
  b[2] = 0.1
  expect b[1] == 0.5 && b[2] != 0.1 && b[2] == f32s([0.1])[0]  // stored as an f32
  var t = 0
  for x in b { t += x }
  expect t > 0.59 && t < 0.61
  expect b.slice(1, 3) == f32s([0.5, 0.1])  // (a top-level == compares contents)
  expect b.slice(3, 1).len() == 0
  expect err(fn() { b[4] = 1 }).has("index 4 out of range (len 4)")
}

test "stores are checked" {
  var u = u32s(1)
  u[0] = 4294967295
  expect err(fn() { u[0] = -1 }).has("cannot store -1 in u32s: it holds whole numbers from 0 to 4294967295")
  expect err(fn() { u8s(1)[0] = 256 }).has("from 0 to 255")
  expect err(fn() { i32s(1)[0] = 1.5 }).has("whole numbers")
  expect err(fn() { f32s(1)[0] = "x" }).has("cannot store string in f32s")
  expect err(fn() { u8s([1, "2"]) }) != ""
}

fn id(v) { return v }
fn total(xs: f32s): num { var t = 0 for x in xs { t += x } return t }
fn sumUnsigned(xs: u32s, n: num): u32 {
  var sum: u32 = 0
  for i in 0..n { sum += xs[i] }
  return sum
}
fn sumSigned(xs: i32s, n: num): i32 {
  var sum: i32 = 0
  for i in 0..n { sum += xs[i] }
  return sum
}

test "typed buffer sums wrap and check the whole range" {
  var us = u32s(517)
  var is = i32s(517)
  for i in 0..517 { us[i] = 4294967295; is[i] = -2147483647 }
  for r in 0..25 {
    expect sumUnsigned(us, 517) == 4294966779
    expect sumSigned(is, 517) == -2147483131
  }
  expect sumUnsigned(us, 0) == 0 && sumSigned(is, 2) == 2
  expect err(fn() { sumUnsigned(us, 518) }).has("index 517 out of range")
}

fn addLoadedSingle(input: f32s, output: f32s, index: num, amount: f32): num {
  var value: f32 = input[index]
  var sum: f32 = value + amount
  output[index] = sum
  return value
}

test "hot single precision loads preserve rounding, signed zero and canonical NaN" {
  var input = u32s([0xffa12345, 0x80000000, 0x3f800000]).as(f32s)
  var output = f32s(3)
  for i in 0..32 { addLoadedSingle(input, output, 2, 2 ** -24) }
  expect output[2] == 1
  expect f32Bits(addLoadedSingle(input, output, 0, 1)) == 0x7fc00000
  expect f32Bits(output[0]) == 0x7fc00000
  expect f32Bits(addLoadedSingle(input, output, 1, -0.0)) == 0x80000000
  expect f32Bits(output[1]) == 0x80000000
  expect err(fn() { addLoadedSingle(input, output, 3, 0) }).has("index 3 out of range")
}

fn lanesTotal(a: f32x8, b: f32x8): f32 {
  return (a + b).sum()
}

fn foldLanes(xs: f32s, chunks: num): f32 {
  var totals: f32x8 = f32x8(0)
  for i in 0..chunks { totals = totals + f32x8(xs, i * 8) * 0.5 }
  return totals.sum()
}

test "f32x8 makes an explicit lane accumulator" {
  var xs = f32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
  var v = f32x8(xs, 1)
  expect typeOf(v) == "f32x8" && len(v) == 8
  expect lanesTotal(v, f32x8(2)) == 60
  expect f32s(v * 2) == f32s([4, 6, 8, 10, 12, 14, 16, 18])
  expect f32x8(1, 2, 3, 4, 5, 6, 7, 8)[7] == 8
  var prior = v
  v[7] = 2
  xs[1] = 90
  expect prior[7] == 9 && v[7] == 2 && v[0] == 2
  expect freeze(v) == v
  expect err(fn() { f32x8(xs, 2) }).has("needs eight elements")
  var more = f32s(66)
  for i in 0..more.len() { more[i] = i + 1 }
  for i in 0..30 { expect foldLanes(more, 8) == 1040 }
  expect foldLanes(more, 0) == 0
  expect err(fn() { foldLanes(more, 9) }).has("needs eight elements")
}

test "a buffer type in annotations" {
  expect total(f32s([1, 2])) == 3
  expect err(fn() { total(u32s([1])) }).has("must be f32s, got")
  expect err(fn() { total(id([1])) }).has("must be f32s")  // total([1]) itself is a compile error
}

extern fn memset(ptr, int, long): ptr

test "an extern's ptr parameter gets the bytes" {
  var m = u8s(4)
  memset(m, 9, 3)
  expect m == u8s([9, 9, 9, 0])
}

test "an atomic block that throws puts its writes back" {
  var b = u32s([1, 2])
  try { atomic { b[0] = 5 throw "no" } } catch e { }
  expect b == u32s([1, 2])
}

test "JSON gets their numbers" {
  expect json(f32s([1.5, 2])) == "[1.5,2]"
  expect json(f64s([0.5, 3])) == "[0.5,3]"
}

test "an f32s in a hot loop: compiled inline, with NaN and the edges still exact" {
  var b = f32s(1000)
  for r in 0..3 { for i in 0..1000 { b[i] = b[i] + i } }
  expect b[999] == 2997 && b[0] == 0
  b[1] = 0 / 0
  expect b[1] != b[1]  // a NaN stays a NaN
  b[2] = 1e40
  expect b[2] == 1 / 0  // too big for an f32: infinity
  expect throws { b[1000] }
  expect throws { b[-1] = 1 }
  expect throws { b[0] = nil }
}

fn errorOf(f) {
  try { f() } catch e { return e }
  return nil
}
fn fillWith(b, x) { return b.fill(x) }
var G = f64s(2)
fn readG() { return errorOf(fn() { return G[0] }) }

test "f64s hold any number, and fill, toList, bytes" {
  var b = f64s(3)
  b[1] = 0.1
  b[2] += 1
  expect b[1] == 0.1 && b[2] == 1
  expect "{b}" == "f64s[0, 0.1, 1]"
  expect b.toList() == [0, 0.1, 1]
  expect b.bytes() == 24 && u8s(3).bytes() == 3
  expect u8s(2).fill(7) == u8s([7, 7])
  expect err(fn() { i32s(2).fill(0.5) }).has("whole numbers")
}

test "fill repeats a value in a clamped half-open range" {
  var words = u32s([1, 2, 3, 4, 5])
  words.fill(0xffffffff, 1, 3)
  expect words.toList() == [1, 0xffffffff, 0xffffffff, 4, 5]
  words.fill(9, 4)
  words.fill(7, -3, 1)
  words.fill(99, 8, 22)
  expect words.toList() == [7, 0xffffffff, 0xffffffff, 4, 9]
  expect errorOf(fn() { words.fill(0, 0.5, 4) }).has("whole number")
  expect errorOf(fn() { atomic { words.fill(0, 2, 4); throw "rolled back" } }).has("rolled back")
  expect words[2] == 0xffffffff
}

test "fillStrided steps through interleaved elements" {
  var words = u32s([1, 2, 3, 4, 5, 6, 7, 8])
  words.fillStrided(99, 1, 8, 3)
  expect words.toList() == [1, 99, 3, 4, 99, 6, 7, 99]
  words.fillStrided(5, -2, 100, 1e20)
  expect words.toList() == [5, 99, 3, 4, 99, 6, 7, 99]
  expect errorOf(fn() { words.fillStrided(0, 0, 8, 0) }).has("positive whole number")
  expect errorOf(fn() { atomic { words.fillStrided(0, 0, 8, 2); throw "rolled back" } }).has("rolled back")
  expect words.toList() == [5, 99, 3, 4, 99, 6, 7, 99]
}

class StridedFillTarget {
  fn fillStrided(value, first, last, step) { return value + first + last + step }
}

fn callStridedFill(receiver, value) { return receiver.fillStrided(value, 0, 8, 2) }

test "a hot buffer method call accepts different receivers" {
  var words = u32s(8)
  var bytes = u8s(8)
  for i in 0..200 { callStridedFill(words, 11) }
  expect words.toList() == [11, 0, 11, 0, 11, 0, 11, 0]
  callStridedFill(bytes, 23)
  expect bytes.toList() == [23, 0, 23, 0, 23, 0, 23, 0]
  expect callStridedFill(StridedFillTarget(), 3) == 13
  expect err(fn() { callStridedFill([], 3) }).has("no method")
  callStridedFill(words, 99)
  expect words.toList() == [99, 0, 99, 0, 99, 0, 99, 0]
}

test "fillPattern repeats the original bits even when the pattern overlaps" {
  var words = u32s([0x80000000, 0x7fa12345, 3, 4, 5, 6])
  var pattern = words.as(f32s, 0, 2)
  var output = words.as(f32s, 4, 5)
  output.fillPattern(pattern)
  expect words.toList() == [0x80000000, 0x80000000, 0x7fa12345, 0x80000000, 0x7fa12345, 0x80000000]
  expect errorOf(fn() { words.fillPattern(u8s(2)) }).has("same type")
  expect errorOf(fn() { words.fillPattern(u32s(0)) }).has("nonempty pattern")
  expect errorOf(fn() { atomic { words.fillPattern(u32s([9])); throw "rolled back" } }).has("rolled back")
  expect words[2] == 0x7fa12345
}

test "copyTo moves exact bits between element ranges and validates both ranges" {
  var words = u32s([0x80000000, 0x7fa12345, 3, 4, 5])
  var values = words.as(f32s)
  values.copyTo(values, 0, 1, 4)
  expect words.toList() == [0x80000000, 0x80000000, 0x7fa12345, 3, 4]
  values.copyTo(values, 1, 0, 4)
  expect words.toList() == [0x80000000, 0x7fa12345, 3, 4, 4]
  values.copyTo(values, 5, 5, 0)
  expect errorOf(fn() { words.copyTo(values, 0, 0, 1) }).has("same type")
  expect errorOf(fn() { words.copyTo(words, 5, 0, 1) }).has("element count")
  expect errorOf(fn() { words.copyTo(words, 0, 4, 2) }).has("element count")
  expect errorOf(fn() { words.copyTo(words, 0.5, 0, 2) }).has("source offset")
  expect errorOf(fn() { words.copyTo(words, 0, -1, 2) }).has("destination offset")
  expect errorOf(fn() { atomic { u32s([9]).copyTo(words, 0, 1, 1); throw "rolled back" } }).has("rolled back")
  expect words[1] == 0x7fa12345
}

test "allEqual compares buffer elements, including after a full batch" {
  var words = u32s(257).fill(0xffffffff)
  expect words.allEqual() && u8s(0).allEqual()
  words[256] = 0
  expect !words.allEqual() && words.as(u32s, 0, 256).allEqual()
  words[128] = 0
  expect !words.as(u32s, 0, 256).allEqual()
  expect i32s([-2, -2]).allEqual() && u8s([255, 255]).allEqual()
  expect f64s([0.0, -0.0]).allEqual() && f32s([-0.0, 0.0]).allEqual()
  expect !f32s([0 / 0]).allEqual()
}

test "every type indexes inline in hot loops, reads and checked stores" {
  var d = f64s(500)
  var w = i32s(500)
  var u = u8s(500)
  var q = u32s(500)
  var s = 0
  for k in 0..100 {
    for i in 0..500 { d[i] = i * 0.5  w[i] = i - 250  u[i] = i % 256  q[i] = i * 8000000 }
    s = 0
    for i in 0..500 { s += d[i] + w[i] + u[i] + q[i] }
  }
  expect s == 62375 - 250 + 62286 + 998000000000
  var errs = 0
  for k in 0..1000 {
    if errorOf(fn() { u[0] = 256 + k % 3 }) != nil { errs += 1 }
    if errorOf(fn() { q[0] = -1 - k % 2 }) != nil { errs += 1 }
    if errorOf(fn() { w[0] = 0.5 }) != nil { errs += 1 }
  }
  expect errs == 3000
  q[0] = 4294967295
  u[0] = -0
  expect q[0] == 4294967295 && u[0] == 0
}

test "sending one moves it: the sender's handle is dead" {
  var b = f64s([1, 2, 3])
  var t = spawn fillWith(b, 9)
  expect errorOf(fn() { return b[0] }).has("was sent to another isolate")
  expect errorOf(fn() { return b.len() }).has("was sent")
  var back = t.join()
  expect back == f64s([9, 9, 9])
  expect t.join() == back
  var c = channel(2)
  var u = u8s([1, 2])
  c.send({a: u, b: u})
  var m = c.recv()
  expect m.a[1] == 2
  expect errorOf(fn() { c.send(u) }).has("was sent")
  expect errorOf(fn() { atomic { c.send(m.a) } }).has("can't be sent inside atomic")
  expect m.a[0] == 1
}

test "a spawned isolate's globals don't take their buffers" {
  expect (spawn readG()).join().has("belongs to another isolate")
  G[0] = 5
  expect G[0] == 5
}

test "buffer views reinterpret an aligned range and share writes" {
  var bytes = u8s([9, 8, 7, 6, 1, 2, 3, 4, 0, 0, 0, 0])
  var words = bytes.as(u32s, 4, 2)
  expect typeOf(words) == "u32s" && words[0] == 0x04030201
  words[1] = 0x3f800000
  expect bytes.as(f32s, 8)[0] == 1
  expect words.as(u8s, 4)[3] == 63
  expect words.as(u32s) == words && bytes.as(u8s, 12, 0).len() == 0
  expect err(fn() { words.as(f64s, 0, 1) }).has("aligned to 8")
  expect err(fn() { bytes.as(u32s, 4, 3) }).has("element count")
  expect err(fn() { u8s(5).as(u32s) }).has("pass the element count")
  expect err(fn() { bytes.as(u32s, 4.5) }).has("byte offset")
  expect err(fn() { bytes.as(len) }).has("buffer constructor")
  var readonly = freeze(bytes).as(u32s, 4)
  expect readonly[1] == 0x3f800000
  expect err(fn() { readonly[1] = 0 }).has("frozen")
}

test "overlapping buffer views roll back in write order" {
  var bytes = u8s([1, 2, 3, 4, 5, 6, 7, 8])
  var words = bytes.as(u32s)
  try {
    atomic {
      bytes[0] = 9
      atomic { words[0] = 0 }
      bytes[1] = 10
      throw "rollback"
    }
  } catch e { }
  expect bytes == u8s([1, 2, 3, 4, 5, 6, 7, 8])
}

test "moving a view invalidates all sender aliases and preserves the receiver views" {
  var bytes = u8s(12)
  var words = bytes.as(u32s, 4)
  var extra = bytes.as(f32s, 8)
  var c = channel(1)
  c.send({bytes: bytes, words: words})
  expect err(fn() { bytes.len() }).has("was sent")
  expect err(fn() { words[0] }).has("was sent")
  expect err(fn() { extra.fill(1) }).has("was sent")
  var m = c.recv()
  m.words[1] = 0x3f800000
  expect m.bytes.as(f32s, 8)[0] == 1
  expect m.words.len() == 2 && m.bytes.len() == 12
  var task = spawn fillWith(m.words, 7)
  var result = task.join()
  expect task.join() == result
  c.send(result)
  expect err(fn() { task.join() }).has("already received")
  expect c.recv() == u32s([7, 7])
}

fn shiftAdd(src: f32s, dst: f32s, n: num) {
  for i in 0..n { dst[i] = src[i] + 1 }
}

test "an optimized loop handles overlapping views in scalar order" {
  var a = f32s(128)
  var b = f32s(128)
  for r in 0..2500 { shiftAdd(a, b, 128) }
  shiftAdd(a.as(f32s, 0, 127), a.as(f32s, 4), 127)
  expect a[127] == 127 && a[31] == 31 && a[0] == 0
}

fn transform64(x: f64s, y: f64s, n: num, k: num) {
  for i in 0..n { y[i] = x[i] * k + 0.125 }
}
fn transform32(x: f32s, y: f32s, n: num, k: f32) {
  for i in 0..n { y[i] = f32(x[i]) * k + f32(0.125) }
}
fn first64(x: f64s): num { return x[0] }

fn floorRows(source: f64s, target: f64s, count: num, start: num, step: num, divisor: num) {
  for i in 0..count { target[i] = floor((start + source[i] * step) / divisor) }
}

test "SIMD floor loops preserve signed zero, a scalar tail and overlap order" {
  var source = f64s(36)
  var target = f64s(35)
  source[0] = -0.0
  source[1] = 0 / 0
  for i in 2..source.len() { source[i] = (i - 18) * 1.375 }
  target.fill(123)
  for i in 0..1001 { floorRows(source, target, 33, -0.0, 1, 2) }
  expect 1 / target[0] < 0 && target[1] != target[1] && target[33] == 123
  for i in 2..33 { expect target[i] == floor(source[i] / 2) }
  source[0] = 10.25
  floorRows(source, source.as(f64s, 8), 33, 0, 2, 1)
  expect source[1] == 20 && source[2] == 40 && source[33] == 20 * 2 ** 32
}

test "SIMD buffer loops keep the scalar result and handle a tail" {
  var a = f32s(131)
  var b = f32s(131)
  var x = f64s(131)
  var y = f64s(131)
  for i in 0..131 { a[i] = i * 0.13  x[i] = a[i] }
  for r in 0..2500 { transform32(a, b, 131, 1.0001)  transform64(x, y, 131, 1.0001) }
  for i in 0..131 {
    expect b[i] == f32(f32(a[i] * f32(1.0001)) + 0.125)
    expect y[i] == x[i] * 1.0001 + 0.125
  }
  var raw = u32s([1, 0x7ffc0000])
  var f = raw.as(f64s)
  var value = f[0]
  expect typeOf(value) == "number" && value != value
  for r in 0..2500 { first64(x) }
  value = first64(f)
  expect typeOf(value) == "number" && value != value
}

test "parallel for can write a view at its own index" {
  var bytes = u8s(24)
  var first = bytes.as(u32s, 0, 3)
  var last = bytes.as(u32s, 12, 3)
  var same = bytes.as(i32s, 0, 3)
  parallel for i in 0..3 { first[i] = i + 1  last[i] = same[i] * 10 }
  expect first == u32s([1, 2, 3]) && last == u32s([10, 20, 30])
  var shifted = bytes.as(u32s, 4, 3)
  expect err(fn() {
    parallel for i in 0..3 { first[i] = 1  shifted[i] = 2 }
  }).has("overlaps another written buffer view")
  expect err(fn() {
    parallel for i in 0..3 { first[i] = bytes[i] }
  }).has("different offset or element width")
}
fn storeWords(unsigned: u32s, signed: i32s, value: u32, delta: i32, count: num) {
  for i in 0..count {
    unsigned[i] = value + u32(i)
    signed[i] = delta - i32(i)
  }
}

test "fixed-width stores preserve wrapped words and checked buffer writes" {
  var unsigned = u32s(2048)
  var signed = i32s(2048)
  for j in 0..16 { storeWords(unsigned, signed, 0xffffffff, -2147483648, 2048) }
  expect unsigned[0] == 4294967295 && unsigned[1] == 0 && unsigned[2047] == 2046
  expect signed[0] == -2147483648 && signed[1] == 2147483647 && signed[2047] == 2147481601
  expect err(fn() { storeWords(unsigned, signed, 0, 0, 2049) }).has("index 2048 out of range")
  expect err(fn() { storeWords(freeze(unsigned), signed, 0, 0, 1) }).has("frozen")
}

fn storeSelectedWords(bytes: u8s, words: u32s, signed: i32s, source: f64s, alternate: num, count: num) {
  for i in 0..count {
    var value = i == 0 ? alternate : source[i]
    if i == 0 { bytes[i] = value }
    else if i == 1 { words[i] = value }
    else { signed[i] = value }
  }
}

test "checked integer stores accept selected values without truncating them" {
  var bytes = u8s(1)
  var words = u32s(2)
  var signed = i32s(3)
  var source = f64s([0, 4294967295, -2147483648])
  for i in 0..200 { storeSelectedWords(bytes, words, signed, source, 255, 3) }
  expect bytes[0] == 255 && words[1] == 4294967295 && signed[2] == -2147483648
  expect err(fn() { storeSelectedWords(bytes, words, signed, source, 256, 3) }).has("whole numbers from 0 to 255")
  storeSelectedWords(bytes, words, signed, source, -0.0, 3)
  expect bytes[0] == 0
  source[1] = 0.5
  expect err(fn() { storeSelectedWords(bytes, words, signed, source, 0, 3) }).has("whole numbers from 0 to 4294967295")
  source[1] = 0
  source[2] = 2147483648
  expect err(fn() { storeSelectedWords(bytes, words, signed, source, 0, 3) }).has("whole numbers from -2147483648 to 2147483647")
  expect signed[2] == -2147483648
}

fn transferWords(source: u32s, target: u32s, signed: i32s, count: num): num {
  var ordered = 0
  for i in 0..count {
    var word: u32 = source[i]
    if word > source[0] && signed[i] < signed[0] { ordered += 1 }
    target[i] = word
  }
  return ordered
}

fn wordAfter(words: u32s, index: i32): u32 { return words[index + 1] }

fn copyWords(source: u32s, target: u32s, count: num) {
  for i in 0..count { target[i] = source[i] }
}

test "hot word loads preserve ordering and overlapping copies" {
  var source = u32s([0x7fffffff, 0xffffffff, 0x80000000, 0])
  var signed = i32s([0, -2147483648, 2147483647, -1])
  var target = u32s(4)
  for i in 0..200 { expect transferWords(source, target, signed, 4) == 1 }
  expect target == source
  var backing = u32s(65)
  var other = u32s(64)
  backing[0] = 0xffffffff
  for i in 0..200 { copyWords(backing, other, 64) }
  copyWords(backing.as(u32s, 0, 64), backing.as(u32s, 4, 64), 64)
  for word in backing { expect word == 0xffffffff }
  expect err(fn() { transferWords(source, target, signed, 5) }).has("index 4 out of range")
  for i in 0..200 { expect wordAfter(source, 1) == 0x80000000 }
  expect err(fn() { wordAfter(source, -2) }).has("index -1 out of range")
  expect err(fn() { wordAfter(source, 3) }).has("index 4 out of range")
}

fn readInterleaved(source: u32s, target: u32s, start: num, end: num) {
  for i in start..end {
    var index = 4 * i
    var first: u32 = source[index]
    var last: u32 = source[index + 3]
    target[i] = first ^ last
  }
}

test "hot affine buffer loops preserve bounds errors and overlapping writes" {
  var source = u32s(36)
  for i in 0..source.len() { source[i] = 0xf0000000 + i * i * 32769 }
  var target = u32s(9)
  for i in 0..200 { readInterleaved(source, target, 1, 9) }
  expect target[0] == 0
  for i in 1..9 {
    expect target[i] == (source[i * 4] ^ source[i * 4 + 3])
  }

  target.fill(0xffffffff)
  var short = source.as(u32s, 0, 25)
  expect err(fn() { readInterleaved(short, target, 0, 9) }).has("index 27 out of range")
  expect target[5] == (source[20] ^ source[23]) && target[6] == 0xffffffff
  expect err(fn() { readInterleaved(source, target, -1, 9) }).has("index -4 out of range")
  readInterleaved(source, target, 9, 9)
  expect target[8] == 0xffffffff

  for i in 0..source.len() { source[i] = i }
  var overlap = source.as(u32s, 16, 8)
  readInterleaved(source, overlap, 0, overlap.len())
  expect overlap[0] == 3 && overlap[1] == 4
}

fn scaleWords(out: u32s, source: u32s, bias: u32s, count: num, factor: u32) {
  for i in 0..count { out[i] = source[i] * factor + bias[i] }
}

test "hot word loops broadcast the current checked scalar and keep the tail" {
  var count = 67
  var source = u32s(count)
  var bias = u32s(count)
  var out = u32s(count + 1)
  source.fill(0xffffffff)
  bias.fill(2)
  for i in 0..200 {
    scaleWords(out, source, bias, count, 3)
    expect out[0] == 0xffffffff && out[count - 1] == 0xffffffff
    scaleWords(out, source, bias, count, 0xfffffffd)
    expect out[0] == 5 && out[count - 1] == 5
  }
  for i in 0..count { expect out[i] == 5 }
  expect out[count] == 0
  scaleWords(out, out, bias, count, 3)
  for i in 0..count { expect out[i] == 17 }
  var invalid = -count
  expect err(fn() { scaleWords(out, source, bias, count, invalid) }).has("u32")
  expect out[0] == 17
}

fn roundFloatBuffer(out: f32s, source: f32s, count: num, bias: f32) {
  for i in 0..count {
    var x: f32 = source[i]
    var shifted: f32 = x + bias
    out[i] = shifted - x
  }
}

test "hot float32 buffer loops round each operation and preserve the tail" {
  var count = 67
  var source = f32s(count)
  var out = f32s(count + 1).fill(-1)
  for i in 0..count { source[i] = i % 2 == 0 ? 16777216 : 64 }
  for i in 0..200 { roundFloatBuffer(out, source, count, f32(1)) }
  for i in 0..count { expect out[i] == i % 2 }
  expect out[count] == -1
  roundFloatBuffer(out, source, count, f32(2))
  for i in 0..count { expect out[i] == 2 }
  source[0] = f32FromBits(0x7fc00000)
  roundFloatBuffer(out, source, count, f32(1))
  expect out[0] != out[0] && out[1] == 1
}

fn selectFloat32(out: f32s, source: f32s, count: num) {
  for i in 0..count {
    var x: f32 = source[i]
    var lo: f32 = x > f32(0) ? x : f32(-1)
    out[i] = lo <= f32(1) ? lo : f32(2)
  }
}

test "hot float32 buffer comparisons keep greater-than and less-than-or-equal distinct" {
  var values = f32s([-1, 0, 0.5, 1, 2, f32FromBits(0x7fc00000)])
  var count = 67
  var source = f32s(count).fillPattern(values)
  var out = f32s(count + 1).fill(99)
  for i in 0..200 { selectFloat32(out, source, count) }
  var expected = f32s(count).fillPattern(f32s([-1, -1, 0.5, 1, 2, -1]))
  expect out.slice(0, count) == expected && out[count] == 99
}

fn encodeFloatBits(out: u32s, source: f32s, count: num, scale: f32, mask: u32) {
  for i in 0..count {
    var x: f32 = source[i]
    var value: f32 = x * scale
    var bits: u32 = f32Bits(value)
    out[i] = bits ^ mask
  }
}

test "hot float32 bitcasts feed word buffer operations with a scalar tail" {
  var count = 67
  var words = u32s([0, 0x80000000, 1, 0x3fc00000, 0x7f7fffff, 0xffa12345, 0x7f800000, 0xff800000])
  var source = f32s(count)
  source.as(u32s).fillPattern(words)
  var out = u32s(count + 1).fill(99)
  for i in 0..200 { encodeFloatBits(out, source, count, f32(2), 0x55aa00ff) }
  for scale in [0, 2] {
    encodeFloatBits(out, source, count, f32(scale), 0x55aa00ff)
    for i in 0..count {
      var value: f32 = f32(source[i]) * f32(scale)
      var bits: u32 = f32Bits(value)
      expect out[i] == (bits ^ 0x55aa00ff)
    }
  }
  expect out[count] == 99
  encodeFloatBits(source.as(u32s), source, count, f32(2), 0x55aa00ff)
  expect source.as(u32s) == out.slice(0, count)
}
