// node:crypto for translated TypeScript: createHash (sha1, sha256, md5) written in fut; randomBytes and randomUUID
// from the system's /dev/urandom.

import "std/js"

var M = 4294967296  // 2^32

fn add(...xs): num ! {
  var s = 0
  for x in xs { s += x }
  return s % M
}
// (fut's numbers are doubles: each step's result must fit in 53 bits, so the high bits go before the |)
fn rotl(x: num, n: num): num ! { return ((x << n) & 0xFFFFFFFF) | (x >> (32 - n)) }
fn rotr(x: num, n: num): num ! { return (x >> n) | ((x << (32 - n)) & 0xFFFFFFFF) }

// the message padded as SHA-1, SHA-256 (big-endian length) and MD5 (little-endian) want it, in 32-bit words
fn words(bytes: list, big: bool): list {
  var b = bytes.slice(0, len(bytes))
  var bits = len(bytes) * 8
  b.push(0x80)
  while len(b) % 64 != 56 { b.push(0) }
  var len8 = []
  var v = bits
  for i in 0..8 { len8.push(v % 256) v = floor(v / 256) }
  if big { js.reverse(len8) }
  for x in len8 { b.push(x) }
  var w = []
  var i = 0
  while i < len(b) {
    w.push(big ? (b[i] << 24 | b[i + 1] << 16 | b[i + 2] << 8 | b[i + 3]) : (b[i + 3] << 24 | b[i + 2] << 16 | b[i + 1] << 8 | b[i]))
    i += 4
  }
  return w
}
fn bytesOf(ws: list, big: bool): list {
  var out = []
  for x in ws {
    if big { out.push(x >> 24 & 255) out.push(x >> 16 & 255) out.push(x >> 8 & 255) out.push(x & 255) }
    else { out.push(x & 255) out.push(x >> 8 & 255) out.push(x >> 16 & 255) out.push(x >> 24 & 255) }
  }
  return out
}

fn sha1(bytes: list): list {
  var w = words(bytes, true)
  var h = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0]
  var x = []
  for i in 0..80 { x.push(0) }
  var at = 0
  while at < len(w) {
    for i in 0..16 { x[i] = w[at + i] }
    for i in 16..80 { x[i] = rotl(x[i - 3] ^ x[i - 8] ^ x[i - 14] ^ x[i - 16], 1) }
    var a = h[0]
    var b = h[1]
    var c = h[2]
    var d = h[3]
    var e = h[4]
    for i in 0..80 {
      var f = 0
      var k = 0
      if i < 20 { f = (b & c) | ((~b & 0xFFFFFFFF) & d) k = 0x5A827999 }
      else if i < 40 { f = b ^ c ^ d k = 0x6ED9EBA1 }
      else if i < 60 { f = (b & c) | (b & d) | (c & d) k = 0x8F1BBCDC }
      else { f = b ^ c ^ d k = 0xCA62C1D6 }
      var t = add(rotl(a, 5), f, e, k, x[i])
      e = d
      d = c
      c = rotl(b, 30)
      b = a
      a = t
    }
    h = [add(h[0], a), add(h[1], b), add(h[2], c), add(h[3], d), add(h[4], e)]
    at += 16
  }
  return bytesOf(h, true)
}

var K256 = [0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
  0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6,
  0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3,
  0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e,
  0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
  0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814,
  0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2]

fn sha256(bytes: list): list {
  var w = words(bytes, true)
  var h = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19]
  var x = []
  for i in 0..64 { x.push(0) }
  var at = 0
  while at < len(w) {
    for i in 0..16 { x[i] = w[at + i] }
    for i in 16..64 {
      var s0 = rotr(x[i - 15], 7) ^ rotr(x[i - 15], 18) ^ (x[i - 15] >> 3)
      var s1 = rotr(x[i - 2], 17) ^ rotr(x[i - 2], 19) ^ (x[i - 2] >> 10)
      x[i] = add(x[i - 16], s0, x[i - 7], s1)
    }
    var a = h[0]
    var b = h[1]
    var c = h[2]
    var d = h[3]
    var e = h[4]
    var f = h[5]
    var g = h[6]
    var hh = h[7]
    for i in 0..64 {
      var S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)
      var ch = (e & f) ^ ((~e & 0xFFFFFFFF) & g)
      var t1 = add(hh, S1, ch, K256[i], x[i])
      var S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)
      var maj = (a & b) ^ (a & c) ^ (b & c)
      var t2 = add(S0, maj)
      hh = g
      g = f
      f = e
      e = add(d, t1)
      d = c
      c = b
      b = a
      a = add(t1, t2)
    }
    h = [add(h[0], a), add(h[1], b), add(h[2], c), add(h[3], d), add(h[4], e), add(h[5], f), add(h[6], g), add(h[7], hh)]
    at += 16
  }
  return bytesOf(h, true)
}

var S5 = [7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21]
fn md5(bytes: list): list {
  var w = words(bytes, false)
  var K = []
  for i in 0..64 { K.push(floor(math_abs(js.sin(i + 1)) * M)) }
  var h = [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476]
  var at = 0
  while at < len(w) {
    var a = h[0]
    var b = h[1]
    var c = h[2]
    var d = h[3]
    for i in 0..64 {
      var f = 0
      var g = 0
      if i < 16 { f = (b & c) | ((~b & 0xFFFFFFFF) & d) g = i }
      else if i < 32 { f = (d & b) | ((~d & 0xFFFFFFFF) & c) g = (5 * i + 1) % 16 }
      else if i < 48 { f = b ^ c ^ d g = (3 * i + 5) % 16 }
      else { f = c ^ (b | (~d & 0xFFFFFFFF)) g = (7 * i) % 16 }
      var t = d
      d = c
      c = b
      b = add(b, rotl(add(a, f, K[i], w[at + g]), S5[i]))
      a = t
    }
    h = [add(h[0], a), add(h[1], b), add(h[2], c), add(h[3], d)]
    at += 16
  }
  return bytesOf(h, false)
}
fn math_abs(x: num): num ! { return x < 0 ? -x : x }

fn bytesFrom(data: any, enc?: any): list {
  if js.typeof(data) == "string" { return js.bufferFrom(data, enc ?? "utf8").toList() }
  if typeOf(data) == "u8s" { return data.toList() }
  if typeOf(data) == "list" { return data }
  throw js.TypeError("The \"data\" argument must be of type string or an instance of Buffer, TypedArray, or DataView.")
}

// createHash(algorithm): update(data) as often as needed, then digest(encoding) (hex, base64, base64url; none: a Buffer)
pub class Hash {
  var alg: str = ""
  var data: list = []
  fn init(alg: str) { self.alg = alg }
  fn update(data: any, enc?: any): Hash {
    for b in bytesFrom(data, enc) { self.data.push(b) }
    return self
  }
  fn digest(enc?: any): any {
    var b = self.alg == "sha1" ? sha1(self.data) : self.alg == "sha256" ? sha256(self.data) : md5(self.data)
    var buf = u8s(b)
    return enc == nil ? buf : js.bufferText(buf, enc)
  }
}
pub fn createHash(alg: str): Hash {
  var a = js.toLowerCase(alg)
  if a != "sha1" && a != "sha256" && a != "md5" { throw js.Error("Digest method not supported") }
  return Hash(a)
}

pub fn randomBytes(n: num): any {
  var r = exec(["/bin/sh", "-c", "head -c " + str(n) + " /dev/urandom"])
  return js.bufferFrom(r.out)
}
pub fn randomUUID(): str {
  var b = randomBytes(16).toList()
  b[6] = (b[6] & 0x0f) | 0x40
  b[8] = (b[8] & 0x3f) | 0x80
  var h = js.bufferText(u8s(b), "hex")
  return h.slice(0, 8) + "-" + h.slice(8, 12) + "-" + h.slice(12, 16) + "-" + h.slice(16, 20) + "-" + h.slice(20, 32)
}
pub fn randomInt(a: num, b?: num): num {
  var lo = b == nil ? 0 : a
  var hi = b == nil ? a : b
  var x = randomBytes(6).toList()
  var v = 0
  for d in x { v = v * 256 + d }
  return lo + floor(v / 281474976710656 * (hi - lo))
}
