// QR codes (ISO/IEC 18004), byte mode, versions 1-40, error-correction levels L M Q H. A symbol is a list of rows of
// bools, true = dark, without the quiet zone (4 light modules a side, which whoever draws it adds).

// Each level's two format bits, and its row in the tables below.
var levelBits = {L: 1, M: 0, Q: 3, H: 2}
var levelRow = {L: 0, M: 1, Q: 2, H: 3}

// Per level (L M Q H), per version 1..40: error-correction codewords in each block, and how many blocks.
var eccPerBlock = [
  [7, 10, 15, 20, 26, 18, 20, 24, 30, 18, 20, 24, 26, 30, 22, 24, 28, 30, 28, 28, 28, 28, 30, 30, 26, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30],
  [10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26, 26, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28],
  [13, 22, 18, 26, 18, 24, 18, 22, 20, 24, 28, 26, 24, 20, 30, 24, 28, 28, 26, 30, 28, 30, 30, 30, 30, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30],
  [17, 28, 22, 16, 22, 28, 26, 26, 24, 28, 24, 28, 22, 24, 24, 30, 28, 28, 26, 28, 30, 24, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30]
]
var blockCount = [
  [1, 1, 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 6, 6, 6, 6, 7, 8, 8, 9, 9, 10, 12, 12, 12, 13, 14, 15, 16, 17, 18, 19, 19, 20, 21, 22, 24, 25],
  [1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9, 10, 10, 11, 13, 14, 16, 17, 17, 18, 20, 21, 23, 25, 26, 28, 29, 31, 33, 35, 37, 38, 40, 43, 45, 47, 49],
  [1, 1, 2, 2, 4, 4, 6, 6, 8, 8, 8, 10, 12, 16, 12, 17, 16, 18, 21, 20, 23, 23, 25, 27, 29, 34, 34, 35, 38, 40, 43, 45, 48, 51, 53, 56, 59, 62, 65, 68],
  [1, 1, 2, 4, 4, 4, 5, 6, 8, 8, 11, 11, 16, 16, 18, 16, 19, 21, 25, 25, 25, 34, 30, 32, 35, 37, 40, 42, 45, 48, 51, 54, 57, 60, 63, 66, 70, 74, 77, 81]
]

// GF(256) over x^8 + x^4 + x^3 + x^2 + 1: exps[i] = 2^i (i 0..509, so a sum of two logs needs no % 255), logs[x].
var exps = []
var logs = []
for i in 0..256 { logs.push(0) }
var gx = 1
for i in 0..255 { exps.push(gx) logs[gx] = i gx = gx << 1 if gx & 0x100 != 0 { gx = gx ^ 0x11d } }
for i in 0..255 { exps.push(exps[i]) }

// Reed-Solomon generator polynomials by degree: the logs of its coefficients past the leading 1, highest first.
var generators = {}

fn gfMul(a: num, b: num): num ! {
  if a == 0 || b == 0 { return 0 }
  return exps[logs[a] + logs[b]]
}

fn generator(degree: num): list ! {
  var key = str(degree)
  if generators.has(key) { return generators[key] }
  var p = [1]                                  // coefficients, highest first
  for i in 0..degree {                         // times (x - 2^i)
    var next = []
    for j in 0..p.len() + 1 {
      var hi = j < p.len() ? p[j] : 0
      var lo = j > 0 ? gfMul(p[j - 1], exps[i]) : 0
      next.push(hi ^ lo)
    }
    p = next
  }
  var out = []
  for j in 1..p.len() { out.push(logs[p[j]]) }  // a generator's coefficients are never 0
  generators[key] = out
  return out
}

// The error-correction codewords of data: data(x) * x^n mod the generator of degree n.
fn rsRemainder(data: list, n: num): list ! {
  var gen = generator(n)
  var rem = []
  for i in 0..n { rem.push(0) }
  for b in data {
    var factor = b ^ rem[0]
    for i in 0..n - 1 { rem[i] = rem[i + 1] }
    rem[n - 1] = 0
    if factor != 0 {
      var lf = logs[factor]
      for i in 0..n { rem[i] = rem[i] ^ exps[gen[i] + lf] }
    }
  }
  return rem
}

fn size(version: num): num ! { return version * 4 + 17 }

// Modules left for codewords (and remainder bits) once the function patterns are drawn.
fn rawModules(v: num): num ! {
  var r = (16 * v + 128) * v + 64
  if v >= 2 {
    var na = floor(v / 7) + 2
    r -= (25 * na - 10) * na - 55
    if v >= 7 { r -= 36 }
  }
  return r
}

// Data codewords in each block, in order (the short blocks first). legacy: as qrcode.js's table has it, which gives
// version 15 at H only its 11 blocks of 12, not the 7 of 13 after them (so it never chooses that version).
fn dataBlocks(v: num, row: num, legacy: bool): list ! {
  var nb = blockCount[row][v - 1]
  var ecc = eccPerBlock[row][v - 1]
  var total = floor(rawModules(v) / 8)
  var short = floor(total / nb) - ecc
  var numShort = nb - total % nb
  if legacy && v == 15 && row == 3 { nb = numShort }
  var out = []
  for i in 0..nb { out.push(i < numShort ? short : short + 1) }
  return out
}

fn dataCodewords(v: num, row: num, legacy: bool): num ! {
  var n = 0
  for d in dataBlocks(v, row, legacy) { n += d }
  return n
}

// Bits that n bytes take in byte mode at version v: mode, count, the bytes.
fn byteModeBits(v: num, n: num): num ! { return 4 + (v < 10 ? 8 : 16) + 8 * n }

// Where alignment patterns are centred, on each axis.
fn alignment(v: num): list ! {
  if v == 1 { return [] }
  var na = floor(v / 7) + 2
  var step = floor((v * 8 + na * 3 + 5) / (na * 4 - 4)) * 2
  var out = []
  for i in 0..na - 1 { out.push(size(v) - 7 - i * step) }
  out.push(6)
  var asc = []
  for i in 0..out.len() { asc.push(out[out.len() - 1 - i]) }
  return asc
}

// The codeword sequence: data bits padded out, split into blocks, each with its error correction, interleaved.
fn codewords(bytes: list, v: num, row: num, legacy: bool): list ! {
  var sizes = dataBlocks(v, row, legacy)
  var cap = 0
  for d in sizes { cap += d }
  var bits = []
  putBits(bits, 4, 4)
  putBits(bits, bytes.len(), v < 10 ? 8 : 16)
  for b in bytes { putBits(bits, b, 8) }
  var room = cap * 8 - bits.len()
  for i in 0..(room < 4 ? room : 4) { bits.push(0) }
  while bits.len() % 8 != 0 { bits.push(0) }
  var data = []
  for i in 0..bits.len() / 8 {
    var b = 0
    for j in 0..8 { b = b << 1 | bits[i * 8 + j] }
    data.push(b)
  }
  var pad = 0xEC
  while data.len() < cap { data.push(pad) pad = pad ^ 0xEC ^ 0x11 }
  return interleave(data, sizes, eccPerBlock[row][v - 1])
}

fn putBits(bits: list, value: num, count: num) ! {
  for i in 0..count { bits.push(value >> (count - 1 - i) & 1) }
}

fn interleave(data: list, sizes: list, ecc: num): list ! {
  var blocks = []
  var eccs = []
  var at = 0
  var longest = 0
  for len in sizes {
    var blk = data.slice(at, at + len)
    at += len
    if len > longest { longest = len }
    blocks.push(blk)
    eccs.push(rsRemainder(blk, ecc))
  }
  var out = []
  for j in 0..longest {
    for blk in blocks { if j < blk.len() { out.push(blk[j]) } }
  }
  for j in 0..ecc { for e in eccs { out.push(e[j]) } }
  return out
}

// A symbol under construction: n by n modules (0 light, 1 dark) and which of them function patterns hold.
class Grid {
  var n: num = 0
  var m: list = []
  var fixed: list = []
  fn init(n: num) {
    self.n = n
    for i in 0..n * n { self.m.push(0) self.fixed.push(0) }
  }
  fn set(r: num, c: num, dark: num) { var k = r * self.n + c  self.m[k] = dark  self.fixed[k] = 1 }
}

fn finder(g: Grid, r0: num, c0: num) ! {
  for dr in -1..8 {
    for dc in -1..8 {
      var r = r0 + dr
      var c = c0 + dc
      if r < 0 || r >= g.n || c < 0 || c >= g.n { continue }
      var ring = dr >= 0 && dr <= 6 && dc >= 0 && dc <= 6 && (dr == 0 || dr == 6 || dc == 0 || dc == 6)
      var core = dr >= 2 && dr <= 4 && dc >= 2 && dc <= 4
      g.set(r, c, ring || core ? 1 : 0)
    }
  }
}

// Function patterns: finders with separators, timing, alignment; format and version areas reserved (light).
fn functionPatterns(g: Grid, v: num) ! {
  var n = g.n
  for i in 0..n { g.set(6, i, 1 - i % 2) g.set(i, 6, 1 - i % 2) }
  finder(g, 0, 0)
  finder(g, n - 7, 0)
  finder(g, 0, n - 7)
  var pos = alignment(v)
  var last = pos.len() - 1
  for i in 0..pos.len() {
    for j in 0..pos.len() {
      if (i == 0 && j == 0) || (i == 0 && j == last) || (i == last && j == 0) { continue }
      for dr in -2..3 {
        for dc in -2..3 {
          var d = max(abs(dr), abs(dc))
          g.set(pos[i] + dr, pos[j] + dc, d == 1 ? 0 : 1)
        }
      }
    }
  }
  drawFormat(g, 0, false)
  if v >= 7 { drawVersion(g, v, false) }
}

fn abs(x: num): num ! { return x < 0 ? -x : x }
fn max(a: num, b: num): num ! { return a > b ? a : b }

// The 15 format bits (level and mask, BCH-protected, masked with 0x5412), both copies, and the dark module;
// all light when on is false.
fn drawFormat(g: Grid, data: num, on: bool) ! {
  var n = g.n
  var rem = data
  for i in 0..10 { rem = rem << 1 ^ (rem >> 9) * 0x537 }
  var bits = (data << 10 | rem) ^ 0x5412
  for i in 0..15 {
    var b = on ? bits >> i & 1 : 0
    var r = i < 6 ? i : (i < 8 ? i + 1 : n - 15 + i)
    g.set(r, 8, b)
    var c = i < 8 ? n - 1 - i : (i == 8 ? 7 : 14 - i)
    g.set(8, c, b)
  }
  g.set(n - 8, 8, on ? 1 : 0)
}

// The 18 version bits (version 7 on), both copies; all light when on is false.
fn drawVersion(g: Grid, v: num, on: bool) ! {
  var rem = v
  for i in 0..12 { rem = rem << 1 ^ (rem >> 11) * 0x1F25 }
  var bits = v << 12 | rem
  for i in 0..18 {
    var b = on ? bits >> i & 1 : 0
    var a = g.n - 11 + i % 3
    var c = floor(i / 3)
    g.set(c, a, b)
    g.set(a, c, b)
  }
}

// The codewords' bits into the free modules, two columns at a time, zigzagging up and down from the bottom right.
fn placeData(g: Grid, cw: list) ! {
  var n = g.n
  var total = cw.len() * 8
  var i = 0
  var right = n - 1
  while right >= 1 {
    if right == 6 { right = 5 }
    var up = (right + 1) & 2 == 0
    for vert in 0..n {
      var r = up ? n - 1 - vert : vert
      for j in 0..2 {
        var k = r * n + right - j
        if g.fixed[k] == 0 {
          if i < total { g.m[k] = cw[i >> 3] >> (7 - (i & 7)) & 1 }
          i += 1
        }
      }
    }
    right -= 2
  }
}

fn maskHits(mask: num, r: num, c: num): bool ! {
  match mask {
    0 { return (r + c) % 2 == 0 }
    1 { return r % 2 == 0 }
    2 { return c % 3 == 0 }
    3 { return (r + c) % 3 == 0 }
    4 { return (floor(r / 2) + floor(c / 3)) % 2 == 0 }
    5 { return r * c % 2 + r * c % 3 == 0 }
    6 { return (r * c % 2 + r * c % 3) % 2 == 0 }
    else { return ((r + c) % 2 + r * c % 3) % 2 == 0 }
  }
}

// A copy of g with the mask applied to every module outside the function patterns.
fn masked(g: Grid, mask: num): Grid ! {
  var out = Grid(0)
  out.n = g.n
  out.m = g.m.slice(0, g.m.len())
  out.fixed = g.fixed
  var n = g.n
  for r in 0..n {
    for c in 0..n {
      var k = r * n + c
      if g.fixed[k] == 0 && maskHits(mask, r, c) { out.m[k] = 1 - out.m[k] }
    }
  }
  return out
}

// ISO 18004's penalty: runs of 5+ alike in a line (3, plus 1 per module past 5), 2x2 blocks alike (3 each),
// dark-light-dark x3-light-dark with 4 light modules on either side, outside the symbol counting as light (40 each),
// and 10 for each whole 5% the dark share is away from 50%.
fn penalty(m: list, n: num): num ! {
  var p = 0
  for i in 0..n { p += linePenalty(m, n, i * n, 1) + linePenalty(m, n, i, n) }
  for r in 0..n - 1 {
    for c in 0..n - 1 {
      var k = r * n + c
      var a = m[k]
      if a == m[k + 1] && a == m[k + n] && a == m[k + n + 1] { p += 3 }
    }
  }
  var dark = 0
  for x in m { dark += x }
  var total = n * n
  return p + floor(abs(dark * 2 - total) * 10 / total) * 10
}

fn linePenalty(m: list, n: num, start: num, step: num): num ! {
  var p = 0
  var line = []
  var run = 0
  var prev = -1
  for i in 0..n {
    var x = m[start + i * step]
    line.push(x)
    if x == prev { run += 1 } else { if run >= 5 { p += run - 2 } run = 1 prev = x }
  }
  if run >= 5 { p += run - 2 }
  for i in 0..n - 6 {
    if finderLike(line, i) && (lightAt(line, i - 4, i) || lightAt(line, i + 7, i + 11)) { p += 40 }
  }
  return p
}

// line[i..i+7] is dark light dark dark dark light dark.
fn finderLike(line: list, i: num): bool ! {
  return line[i] == 1 && line[i + 1] == 0 && line[i + 2] == 1 && line[i + 3] == 1 && line[i + 4] == 1 &&
    line[i + 5] == 0 && line[i + 6] == 1
}

fn lightAt(line: list, a: num, b: num): bool ! {
  for i in a..b { if i >= 0 && i < line.len() && line[i] == 1 { return false } }
  return true
}

// The penalty Kazuhiko Arase's qrcode.js (2009) scores masks with, on the symbol with format and version areas light:
// a module with 6+ of its 8 neighbours alike (3, plus 1 per neighbour past 5), 2x2 blocks alike (3 each),
// dark-light-dark x3-light-dark anywhere in a line (40 each), and |dark% - 50| / 5 * 10, unrounded.
fn legacyPenalty(m: list, n: num): num ! {
  var p = 0
  for r in 0..n {
    for c in 0..n {
      var same = 0
      var x = m[r * n + c]
      for dr in -1..2 {
        if r + dr < 0 || r + dr >= n { continue }
        for dc in -1..2 {
          if c + dc < 0 || c + dc >= n || (dr == 0 && dc == 0) { continue }
          if m[(r + dr) * n + c + dc] == x { same += 1 }
        }
      }
      if same > 5 { p += 3 + same - 5 }
    }
  }
  for r in 0..n - 1 {
    for c in 0..n - 1 {
      var k = r * n + c
      var a = m[k]
      if a == m[k + 1] && a == m[k + n] && a == m[k + n + 1] { p += 3 }
    }
  }
  for i in 0..n {
    var row = []
    var col = []
    for j in 0..n { row.push(m[i * n + j]) col.push(m[j * n + i]) }
    for j in 0..n - 6 {
      if finderLike(row, j) { p += 40 }
      if finderLike(col, j) { p += 40 }
    }
  }
  var dark = 0
  for x in m { dark += x }
  var ratio = abs(100 * dark / n / n - 50) / 5
  return p + ratio * 10
}

fn levelOf(level: str?): str ! {
  var l = level ?? "M"
  if !levelBits.has(l) { throw "qr: level must be \"L\", \"M\", \"Q\" or \"H\", not \"{l}\" [qr]" }
  return l
}

fn bytesOf(text: str): list ! {
  var out = []
  for i in 0..text.len() { out.push(text.byte(i)) }
  return out
}

// What qrcode.js writes for a JavaScript string: the low byte of each UTF-16 code unit. text is read as UTF-8
// (a byte that starts no well-formed sequence is U+FFFD, as Node decodes it).
fn jsBytes(text: str): list ! {
  var out = []
  var i = 0
  var n = text.len()
  while i < n {
    var b = text.byte(i)
    var cp = 0xFFFD
    var len = 1
    if b < 0x80 { cp = b } else if b >= 0xC2 && b < 0xE0 { len = 2 } else if b >= 0xE0 && b < 0xF0 { len = 3 } else if b >= 0xF0 && b < 0xF5 { len = 4 }
    if len > 1 {
      cp = utf8At(text, i, len)
      if cp < 0 { cp = 0xFFFD len = 1 }
    }
    if cp >= 0x10000 {
      out.push(0xD800 + ((cp - 0x10000) >> 10) & 0xFF)
      out.push(0xDC00 + ((cp - 0x10000) & 0x3FF) & 0xFF)
    } else { out.push(cp & 0xFF) }
    i += len
  }
  return out
}

// The code point of the len-byte UTF-8 sequence at text[i], or -1 if it isn't a well-formed one.
fn utf8At(text: str, i: num, len: num): num ! {
  if i + len > text.len() { return -1 }
  var b = text.byte(i)
  var cp = len == 2 ? b & 0x1F : (len == 3 ? b & 0x0F : b & 0x07)
  for k in 1..len {
    var c = text.byte(i + k)
    if c & 0xC0 != 0x80 { return -1 }
    cp = cp << 6 | c & 0x3F
  }
  var least = len == 2 ? 0x80 : (len == 3 ? 0x800 : 0x10000)
  if cp < least || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000) { return -1 }
  return cp
}

// The smallest version (1..40) holding n bytes at the level's row.
fn versionFor(n: num, row: num, level: str, legacy: bool): num ! {
  for v in 1..41 { if byteModeBits(v, n) <= dataCodewords(v, row, legacy) * 8 { return v } }
  var most = floor((dataCodewords(40, row, legacy) * 8 - byteModeBits(40, 0)) / 8)
  throw "qr: {n} bytes is too long for a QR code at level {level} (at most {most}) [qr]"
}

// The symbol for bytes; mask 0..7, or nil to pick the lowest scoring (ISO 18004's rules, or qrcode.js's if legacy).
fn build(bytes: list, level: str?, mask: num?, legacy: bool): list ! {
  var l = levelOf(level)
  var row = levelRow[l]
  var v = versionFor(bytes.len(), row, l, legacy)
  var g = Grid(size(v))
  functionPatterns(g, v)
  placeData(g, codewords(bytes, v, row, legacy))
  var pick = mask ?? bestMask(g, v, levelBits[l], legacy)
  var out = masked(g, pick)
  drawFormat(out, levelBits[l] << 3 | pick, true)
  if v >= 7 { drawVersion(out, v, true) }
  return rows(out)
}

fn bestMask(g: Grid, v: num, levelBits: num, legacy: bool): num ! {
  var best = 0
  var bestScore = 0
  for k in 0..8 {
    var t = masked(g, k)
    var s = 0
    if legacy { s = legacyPenalty(t.m, t.n) } else {
      drawFormat(t, levelBits << 3 | k, true)
      if v >= 7 { drawVersion(t, v, true) }
      s = penalty(t.m, t.n)
    }
    if k == 0 || s < bestScore { best = k bestScore = s }
  }
  return best
}

fn rows(g: Grid): list ! {
  var out = []
  for r in 0..g.n {
    var row = []
    for c in 0..g.n { row.push(g.m[r * g.n + c] == 1) }
    out.push(row)
  }
  return out
}

// The QR code of text's bytes (byte mode) at level "L", "M" (the default), "Q" or "H": rows of modules, true = dark,
// no quiet zone. The smallest version that holds them (side 21 at version 1, 4 more each version, 177 at 40); mask 0..7,
// or left out: the one ISO 18004's penalty rules score lowest. Too long (over 2953 bytes at L, 2331 M, 1663 Q, 1273 H)
// throws [qr].
pub fn encode(text: str, level?: str, mask?: num): list !
  requires level == nil || level == "L" || level == "M" || level == "Q" || level == "H"
  requires mask == nil || (mask >= 0 && mask <= 7 && mask == floor(mask))
  ensures result.len() >= 21 && result.len() <= 177 && result.len() % 4 == 1
{
  return build(bytesOf(text), level, mask, false)
}

// The symbol Kazuhiko Arase's qrcode.js (2009) makes, and so qrcode-terminal and the other packages built on it, for
// text as a JavaScript string, module for module: the mask chosen by its own penalty rules, the low byte of each UTF-16
// code unit written (so only ASCII and Latin-1 text comes out as itself), and version 15 never used at H (its table
// gives that 11 blocks, not 18, holding less than version 14, so text too long for 14 goes to 16).
pub fn encodeLegacy(text: str, level?: str): list !
  requires level == nil || level == "L" || level == "M" || level == "Q" || level == "H"
  ensures result.len() >= 21 && result.len() <= 177 && result.len() % 4 == 1
{
  return build(jsBytes(text), level, nil, true)
}
