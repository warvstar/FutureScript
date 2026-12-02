// Images in fut: decode PNG and JPEG, apply EXIF orientation, resize, encode JPEG. No outside code.
//
// An Image is width x height pixels, top row first, each 4 bytes R G B A (8 bits, not premultiplied), in one u8s
// of width * height * 4 with no padding: pixel (x, y) starts at (y * width + x) * 4.
//
// decode(bytes): PNG (color types 0 2 3 4 6, depths 1 2 4 8 16, PLTE + tRNS, Adam7) and JPEG (baseline and
// progressive, Huffman coded, 8-bit, 1 3 or 4 components, any sampling factors, restart markers). 16-bit samples
// keep their high byte. Color profiles and gamma are ignored. JPEG: float IDCT, chroma upsampled by repeating
// (djpeg -dct float -nosmooth gives the same pixels), Adobe CMYK/YCCK converted naively. Anything else: nil.

// width x height pixels, top row first, each 4 bytes R G B A (8-bit, straight alpha) in data (width * height * 4
// bytes, no padding): pixel (x, y) at (y * width + x) * 4.
pub class Image {
  var width: num = 0
  var height: num = 0
  var data: u8s? = nil
  // An image of width x height; data (RGBA, width * height * 4 bytes) or, left out, transparent black.
  fn init(width: num, height: num, data?: u8s) {
    if width < 0 || height < 0 || floor(width) != width || floor(height) != height { throw "image: bad size {width}x{height} [image]" }
    self.width = width
    self.height = height
    self.data = data ?? u8s(width * height * 4)
    if self.data.len() != width * height * 4 { throw "image: data has {self.data.len()} bytes, not {width * height * 4} [image]" }
  }
}

// "png", "jpeg", or nil: what the bytes' signature says they are.
pub fn format(bytes: u8s): str? ! {
  var n = bytes.len()
  if n >= 8 && bytes[0] == 0x89 && bytes[1] == 0x50 && bytes[2] == 0x4E && bytes[3] == 0x47 && bytes[4] == 0x0D && bytes[5] == 0x0A && bytes[6] == 0x1A && bytes[7] == 0x0A { return "png" }
  if n >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF { return "jpeg" }
  return nil
}

pub type Info = {format: str, width: num, height: num}

// The format and size of the image in bytes, from its header alone (nothing decoded), or nil: not PNG or JPEG, or
// no size found. As stored: EXIF orientation 5..8 swaps what is shown.
pub fn info(bytes: u8s): Info? ! {
  var f = format(bytes)
  var n = bytes.len()
  if f == "png" {
    if n < 24 || be32(bytes, 12) != 0x49484452 { return nil }
    return {format: f, width: be32(bytes, 16), height: be32(bytes, 20)}
  }
  if f == "jpeg" {
    var pos = 2
    while pos + 9 < n {
      if bytes[pos] != 0xFF { return nil }
      var m = bytes[pos + 1]
      if m == 0xFF { pos += 1  continue }
      if m == 0xD9 || m == 0xDA { return nil }
      if m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC {
        return {format: f, width: be16(bytes, pos + 7), height: be16(bytes, pos + 5)}
      }
      pos += 2 + be16(bytes, pos + 2)
    }
  }
  return nil
}

// The image in bytes (PNG or JPEG), or nil: an unknown format, one of the kinds not supported, or damaged data.
pub fn decode(bytes: u8s): Image? ! {
  var f = format(bytes)
  try {
    if f == "png" { return decodePng(bytes) }
    if f == "jpeg" { return decodeJpeg(bytes) }
  } catch e {
    return nil
  }
  return nil
}

// The EXIF orientation of a JPEG (or a PNG with an eXIf chunk): 1..8, 1 when there is none.
pub fn orientation(bytes: u8s): num !
  ensures result >= 1 && result <= 8
{
  var o = 1
  try {
    var f = format(bytes)
    if f == "jpeg" { o = jpegOrientation(bytes) }
    if f == "png" { o = pngOrientation(bytes) }
  } catch e {
    o = 1
  }
  return o >= 1 && o <= 8 ? o : 1
}

// img turned the way EXIF orientation o (1..8) says to show it: 2 mirrored, 3 rotated 180, 4 flipped, 5 transposed,
// 6 rotated 90 clockwise, 7 transversed, 8 rotated 90 counterclockwise. 5..8 swap width and height. 1: img itself.
pub fn oriented(img: Image, o: num): Image ! {
  if o == 1 || o < 1 || o > 8 { return img }
  var w = img.width
  var h = img.height
  var start = 0
  var xs = 1
  var ys = w
  match o {
    2 { start = w - 1  xs = -1  ys = w }
    3 { start = (h - 1) * w + w - 1  xs = -1  ys = -w }
    4 { start = (h - 1) * w  xs = 1  ys = -w }
    5 { start = 0  xs = w  ys = 1 }
    6 { start = (h - 1) * w  xs = -w  ys = 1 }
    7 { start = (h - 1) * w + w - 1  xs = -w  ys = -1 }
    8 { start = w - 1  xs = w  ys = -1 }
    else { }
  }
  var ow = o >= 5 ? h : w
  var oh = o >= 5 ? w : h
  var src = img.data
  var out = u8s(ow * oh * 4)
  var d = 0
  for y in 0..oh {
    var s = start + y * ys
    for x in 0..ow {
      var si = s * 4
      out[d] = src[si]
      out[d + 1] = src[si + 1]
      out[d + 2] = src[si + 2]
      out[d + 3] = src[si + 3]
      d += 4
      s += xs
    }
  }
  return Image(ow, oh, out)
}

// The size [w, h] that fits w x h inside box x boxH (boxH left out: box), keeping the aspect ratio, never enlarging.
pub fn fitInside(w: num, h: num, box: num, boxH?: num): list !
  requires w >= 1 && h >= 1 && box >= 1
  ensures result[0] >= 1 && result[1] >= 1 && result[0] <= w && result[1] <= h
{
  var bw = floor(box)
  var bh = floor(boxH ?? box)
  if bh < 1 { bh = 1 }
  if w <= bw && h <= bh { return [w, h] }
  var s = bw / w
  if bh / h < s { s = bh / h }
  var nw = floor(w * s + 0.5)
  var nh = floor(h * s + 0.5)
  if bw / w <= bh / h { nw = bw } else { nh = bh }
  return [clampTo(nw, 1, w), clampTo(nh, 1, h)]
}
fn clampTo(v: num, lo: num, hi: num): num ! { return v < lo ? lo : v > hi ? hi : v }

// img scaled to w x h (whole numbers, at least 1). Shrinking averages the area each new pixel covers (alpha
// weighted, so transparent pixels don't bleed their color); enlarging interpolates linearly.
pub fn resize(img: Image, w: num, h: num): Image ! {
  if w < 1 || h < 1 || floor(w) != w || floor(h) != h { throw "resize: bad size {w}x{h} [image]" }
  var sw = img.width
  var sh = img.height
  if sw == w && sh == h { return Image(w, h, img.data.slice(0, img.data.len())) }
  if sw == 0 || sh == 0 { return Image(w, h) }
  var src = img.data
  var alpha = hasAlpha(src)
  var hx = weights(sw, w)
  var hy = weights(sh, h)
  // rows across: sh rows of w pixels, as floats (premultiplied by alpha when there's alpha)
  var tmp = f32s(w * sh * 4)
  for y in 0..sh {
    if alpha { acrossAlpha(src, y * sw * 4, tmp, y * w * 4, w, hx[0], hx[1], hx[2]) }
    else { across(src, y * sw * 4, tmp, y * w * 4, w, hx[0], hx[1], hx[2]) }
  }
  // then down
  var out = u8s(w * h * 4)
  var w4 = w * 4
  var acc = f32s(w4)
  var ys = hy[0]
  var yc = hy[1]
  var yw = hy[2]
  var k = 0
  for y in 0..h {
    acc.fill(0)
    var c = yc[y]
    for t in 0..c { addRow(acc, tmp, (ys[y] + t) * w4, w4, yw[k + t]) }
    k += c
    if alpha { storeAlpha(acc, out, y * w4, w4) } else { store(acc, out, y * w4, w4) }
  }
  return Image(w, h, out)
}

fn hasAlpha(src: u8s): bool {
  var n = src.len()
  var i = 3
  while i < n { if src[i] != 255 { return true } i += 4 }
  return false
}
// One row across: w pixels of tmp from o, each the weighted sum of its source pixels from row.
fn across(src: u8s, row: num, tmp: f32s, o: num, w: num, xs: i32s, xc: i32s, xw: f32s) {
  var k = 0
  for x in 0..w {
    var r = 0
    var g = 0
    var b = 0
    var p = row + xs[x] * 4
    var c = xc[x]
    for t in 0..c {
      var wt = xw[k + t]
      r += src[p] * wt
      g += src[p + 1] * wt
      b += src[p + 2] * wt
      p += 4
    }
    tmp[o] = r
    tmp[o + 1] = g
    tmp[o + 2] = b
    tmp[o + 3] = 255
    k += c
    o += 4
  }
}
fn acrossAlpha(src: u8s, row: num, tmp: f32s, o: num, w: num, xs: i32s, xc: i32s, xw: f32s) {
  var k = 0
  for x in 0..w {
    var r = 0
    var g = 0
    var b = 0
    var a = 0
    var p = row + xs[x] * 4
    var c = xc[x]
    for t in 0..c {
      var aw = src[p + 3] * xw[k + t]
      r += src[p] * aw
      g += src[p + 1] * aw
      b += src[p + 2] * aw
      a += aw
      p += 4
    }
    tmp[o] = r / 255
    tmp[o + 1] = g / 255
    tmp[o + 2] = b / 255
    tmp[o + 3] = a
    k += c
    o += 4
  }
}
fn addRow(acc: f32s, tmp: f32s, r: num, n: num, wt: num) {
  for x in 0..n { acc[x] += tmp[r + x] * wt }
}
fn store(acc: f32s, out: u8s, o: num, n: num) {
  for x in 0..n {
    var v = floor(acc[x] + 0.5)
    if v > 255 { v = 255 }
    if v < 0 { v = 0 }
    out[o + x] = v
  }
}
// premultiplied back to straight alpha
fn storeAlpha(acc: f32s, out: u8s, o: num, n: num) {
  var x = 0
  while x < n {
    var a = acc[x + 3]
    if a < 0.5 {
      out[o + x] = 0
      out[o + x + 1] = 0
      out[o + x + 2] = 0
      out[o + x + 3] = 0
    } else {
      var f = 255 / a
      out[o + x] = byteOf(acc[x] * f)
      out[o + x + 1] = byteOf(acc[x + 1] * f)
      out[o + x + 2] = byteOf(acc[x + 2] * f)
      out[o + x + 3] = byteOf(a)
    }
    x += 4
  }
}

fn byteOf(v: num): num ! {
  var r = floor(v + 0.5)
  return r < 0 ? 0 : r > 255 ? 255 : r
}

// For each of n new positions over m old ones: [first old index (i32s), how many (i32s), weights (f32s, all of them
// in order, each position's summing to 1)].
fn weights(m: num, n: num): list ! {
  var starts = i32s(n)
  var counts = i32s(n)
  var ws = []
  var scale = m / n
  for i in 0..n {
    if scale >= 1 {
      // the area [i * scale, (i + 1) * scale) covers
      var lo = i * scale
      var hi = lo + scale
      var j0 = floor(lo)
      var j1 = floor(hi)
      if j1 >= m { j1 = m - 1 }
      if hi == floor(hi) && j1 > j0 && j1 == hi { j1 -= 1 }
      starts[i] = j0
      counts[i] = j1 - j0 + 1
      for j in j0..(j1 + 1) {
        var a = j < lo ? lo : j
        var b = j + 1 > hi ? hi : j + 1
        ws.push((b - a) / scale)
      }
    } else {
      var c = (i + 0.5) * scale - 0.5
      if c < 0 { c = 0 }
      var j0 = floor(c)
      if j0 >= m - 1 { starts[i] = m - 1  counts[i] = 1  ws.push(1) continue }
      var f = c - j0
      starts[i] = j0
      counts[i] = 2
      ws.push(1 - f)
      ws.push(f)
    }
  }
  return [starts, counts, f32s(ws)]
}

// ---- reading bytes

fn be16(b: u8s, i: num): num ! { return (b[i] << 8) | b[i + 1] }
fn be32(b: u8s, i: num): num ! { return b[i] * 16777216 + ((b[i + 1] << 16) | (b[i + 2] << 8) | b[i + 3]) }

// ---- inflate (RFC 1951), for PNG's zlib streams

var LBASE = i32s([3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258])
var LEXT = i32s([0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0])
var DBASE = i32s([1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
  6145, 8193, 12289, 16385, 24577])
var DEXT = i32s([0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13])
var CLORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]

// A decoding table for the canonical Huffman code with lens[off..off + n): indexed by the next maxlen bits (first
// bit lowest), each entry symbol << 4 | its length; 0 where no code starts. Its length is 2^maxlen.
fn huffTable(lens: i32s, off: num, n: num): i32s ! {
  var count = i32s(17)
  var most = 0
  for i in 0..n {
    var l = lens[off + i]
    count[l] += 1
    if l > most { most = l }
  }
  count[0] = 0
  var next = i32s(17)
  var code = 0
  for l in 1..17 {
    code = (code + count[l - 1]) << 1
    next[l] = code
  }
  var size = 1 << most
  var t = i32s(size)
  for s in 0..n {
    var l = lens[off + s]
    if l == 0 { continue }
    var c = next[l]
    next[l] = c + 1
    if c >= (1 << l) { throw "inflate: bad code lengths" }
    var r = 0
    for k in 0..l { r = (r << 1) | ((c >> k) & 1) }
    var e = (s << 4) | l
    var step = 1 << l
    while r < size { t[r] = e  r += step }
  }
  return t
}

var fixedLit = nil
var fixedDist = nil
fn fixedTables() {
  if fixedLit != nil { return }
  var l = i32s(288)
  for i in 0..288 { l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8 }
  fixedLit = huffTable(l, 0, 288)
  var d = i32s(32)
  d.fill(5)
  fixedDist = huffTable(d, 0, 32)
}

// The inflater's state between blocks: where it is in src and out, and the bits it holds (LSB first, < 2^31).
class Inflater {
  var src: u8s? = nil
  var out: u8s? = nil
  var pos: num = 0
  var op: num = 0
  var bb: num = 0
  var bc: num = 0
  fn init(src: u8s, pos: num, size: num) { self.src = src  self.pos = pos  self.out = u8s(size) }
  // the next k (<= 16) bits
  fn bits(k: num): num {
    while self.bc < k { self.bb = self.bb | (self.src[self.pos] << self.bc)  self.pos += 1  self.bc += 8 }
    var v = self.bb & ((1 << k) - 1)
    self.bb = self.bb >> k
    self.bc -= k
    return v
  }
}

// The size bytes a zlib stream (src from start, followed by at least 8 more bytes of anything) inflates to.
fn inflate(src: u8s, start: num, size: num): u8s {
  var cmf = src[start]
  var flg = src[start + 1]
  if (cmf & 15) != 8 || ((cmf << 8) | flg) % 31 != 0 || (flg & 32) != 0 { throw "inflate: not a zlib stream" }
  fixedTables()
  var s = Inflater(src, start + 2, size)
  var last = 0
  while last == 0 {
    last = s.bits(1)
    var kind = s.bits(2)
    if kind == 0 { stored(s) }
    else if kind == 1 { codes(s, fixedLit, fixedDist) }
    else if kind == 2 { var t = dynamicTables(s)  codes(s, t[0], t[1]) }
    else { throw "inflate: bad block type" }
  }
  if s.op != size { throw "inflate: {s.op} bytes, not {size}" }
  var at = s.pos - (s.bc >> 3)
  if at + 4 > src.len() || adler32(s.out) != be32(src, at) { throw "inflate: bad checksum" }
  return s.out
}

fn adler32(b: u8s): num ! {
  var a = 1
  var c = 0
  var n = b.len()
  var i = 0
  while i < n {
    var end = i + 5552 < n ? i + 5552 : n
    for j in i..end { a += b[j]  c += a }
    a = a % 65521
    c = c % 65521
    i = end
  }
  return c * 65536 + a
}

fn stored(s: Inflater) {
  s.pos -= s.bc >> 3
  s.bb = 0
  s.bc = 0
  var src = s.src
  var pos = s.pos
  var n = src[pos] | (src[pos + 1] << 8)
  var nn = src[pos + 2] | (src[pos + 3] << 8)
  if (n ^ nn) != 0xFFFF { throw "inflate: bad stored block" }
  if s.op + n > s.out.len() { throw "inflate: too much data" }
  copyBytes(s.out, s.op, src, pos + 4, n)
  s.op += n
  s.pos = pos + 4 + n
}
fn copyBytes(dst: u8s, at: num, src: u8s, from: num, n: num) {
  for i in 0..n { dst[at + i] = src[from + i] }
}

// A dynamic block's header: [literal/length table, distance table].
fn dynamicTables(s: Inflater): list {
  var hlit = s.bits(5) + 257
  var hdist = s.bits(5) + 1
  var hclen = s.bits(4) + 4
  var cl = i32s(19)
  for i in 0..hclen { cl[CLORDER[i]] = s.bits(3) }
  var ct = huffTable(cl, 0, 19)
  var cmask = ct.len() - 1
  var total = hlit + hdist
  var lens = i32s(total)
  var i = 0
  while i < total {
    while s.bc < 16 { s.bb = s.bb | (s.src[s.pos] << s.bc)  s.pos += 1  s.bc += 8 }
    var e = ct[s.bb & cmask]
    var l = e & 15
    if l == 0 { throw "inflate: bad code" }
    s.bits(l)
    var sym = e >> 4
    if sym < 16 { lens[i] = sym  i += 1  continue }
    var rep = 0
    var v = 0
    if sym == 16 {
      if i == 0 { throw "inflate: bad repeat" }
      v = lens[i - 1]
      rep = 3 + s.bits(2)
    } else if sym == 17 {
      rep = 3 + s.bits(3)
    } else {
      rep = 11 + s.bits(7)
    }
    if i + rep > total { throw "inflate: bad repeat" }
    for j in 0..rep { lens[i + j] = v }
    i += rep
  }
  return [huffTable(lens, 0, hlit), huffTable(lens, hlit, hdist)]
}

// A Huffman-coded block's symbols, to its end code.
fn codes(s: Inflater, lt: i32s, dt: i32s) {
  var src = s.src
  var out = s.out
  var size = out.len()
  var pos = s.pos
  var op = s.op
  var bb = s.bb
  var bc = s.bc
  var lmask = lt.len() - 1
  var dmask = dt.len() - 1
  var lbase = LBASE
  var lext = LEXT
  var dbase = DBASE
  var dext = DEXT
  while true {
    while bc < 24 { bb = bb | (src[pos] << bc)  pos += 1  bc += 8 }
    var e = lt[bb & lmask]
    var l = e & 15
    if l == 0 { throw "inflate: bad code" }
    bb = bb >> l
    bc -= l
    var sym = e >> 4
    if sym < 256 {
      if op >= size { throw "inflate: too much data" }
      out[op] = sym
      op += 1
      continue
    }
    if sym == 256 { break }
    sym -= 257
    if sym >= 29 { throw "inflate: bad length" }
    var x = lext[sym]
    var n = lbase[sym] + (bb & ((1 << x) - 1))
    bb = bb >> x
    bc -= x
    while bc < 24 { bb = bb | (src[pos] << bc)  pos += 1  bc += 8 }
    e = dt[bb & dmask]
    l = e & 15
    if l == 0 { throw "inflate: bad distance code" }
    bb = bb >> l
    bc -= l
    var ds = e >> 4
    if ds >= 30 { throw "inflate: bad distance" }
    x = dext[ds]
    while bc < 24 { bb = bb | (src[pos] << bc)  pos += 1  bc += 8 }
    var dist = dbase[ds] + (bb & ((1 << x) - 1))
    bb = bb >> x
    bc -= x
    if dist > op || op + n > size { throw "inflate: bad match" }
    var from = op - dist
    var end = op + n
    while op < end { out[op] = out[from]  op += 1  from += 1 }
  }
  s.pos = pos
  s.op = op
  s.bb = bb
  s.bc = bc
}

// ---- PNG

var ADAM7 = [[0, 0, 8, 8], [4, 0, 8, 8], [0, 4, 4, 8], [2, 0, 4, 4], [0, 2, 2, 4], [1, 0, 2, 2], [0, 1, 1, 2]]

fn decodePng(b: u8s): Image {
  var n = b.len()
  var pos = 8
  var w = 0
  var h = 0
  var depth = 0
  var ctype = 0
  var interlace = 0
  var pal = u8s(1024)
  for i in 0..256 { pal[i * 4 + 3] = 255 }
  var key = -1
  var keyG = -1
  var keyB = -1
  var parts = []
  var total = 0
  var seenHeader = false
  while pos + 8 <= n {
    var len = be32(b, pos)
    var kind = be32(b, pos + 4)
    var d = pos + 8
    if d + len > n { throw "png: chunk past the end" }
    if kind == 0x49484452 {          // IHDR
      w = be32(b, d)
      h = be32(b, d + 4)
      depth = b[d + 8]
      ctype = b[d + 9]
      interlace = b[d + 12]
      seenHeader = true
    } else if kind == 0x504C5445 {   // PLTE
      for i in 0..(len / 3 < 256 ? floor(len / 3) : 256) {
        pal[i * 4] = b[d + i * 3]
        pal[i * 4 + 1] = b[d + i * 3 + 1]
        pal[i * 4 + 2] = b[d + i * 3 + 2]
      }
    } else if kind == 0x74524E53 {   // tRNS
      if ctype == 3 { for i in 0..(len < 256 ? len : 256) { pal[i * 4 + 3] = b[d + i] } }
      else if ctype == 0 && len >= 2 { key = be16(b, d) }
      else if ctype == 2 && len >= 6 { key = be16(b, d)  keyG = be16(b, d + 2)  keyB = be16(b, d + 4) }
    } else if kind == 0x49444154 {   // IDAT
      parts.push([d, len])
      total += len
    } else if kind == 0x49454E44 {   // IEND
      break
    }
    pos = d + len + 4
  }
  if !seenHeader || w == 0 || h == 0 || total == 0 { throw "png: no image" }
  var ch = ctype == 0 ? 1 : ctype == 2 ? 3 : ctype == 3 ? 1 : ctype == 4 ? 2 : ctype == 6 ? 4 : 0
  if ch == 0 { throw "png: bad color type" }
  var okDepth = depth == 8 || (depth == 16 && ctype != 3) || ((depth == 1 || depth == 2 || depth == 4) && (ctype == 0 || ctype == 3))
  if !okDepth || interlace > 1 { throw "png: bad depth" }
  if w * h > 400000000 { throw "png: too big" }
  var z = u8s(total + 16)
  var at = 0
  for p in parts {
    copyBytes(z, at, b, p[0], p[1])
    at += p[1]
  }
  var bits = ch * depth
  var bpp = (bits + 7) >> 3
  var passes = interlace == 1 ? ADAM7 : [[0, 0, 1, 1]]
  var size = 0
  for p in passes {
    var pw = floor((w - p[0] + p[2] - 1) / p[2])
    var ph = floor((h - p[1] + p[3] - 1) / p[3])
    if pw > 0 && ph > 0 { size += ph * (1 + ((pw * bits + 7) >> 3)) }
  }
  var raw = inflate(z, 0, size)
  var out = u8s(w * h * 4)
  var off = 0
  for p in passes {
    var pw = floor((w - p[0] + p[2] - 1) / p[2])
    var ph = floor((h - p[1] + p[3] - 1) / p[3])
    if pw <= 0 || ph <= 0 { continue }
    var rb = (pw * bits + 7) >> 3
    unfilter(raw, off, rb, ph, bpp)
    expand(raw, off, rb, pw, ph, p, w, ctype, depth, pal, key, keyG, keyB, out)
    off += ph * (rb + 1)
  }
  return Image(w, h, out)
}

// Undo PNG's row filters in place: rows rows of 1 filter byte then rb bytes, from off.
fn unfilter(raw: u8s, off: num, rb: num, rows: num, bpp: num) {
  for y in 0..rows {
    var p = off + y * (rb + 1)
    var f = raw[p]
    p += 1
    var q = p - rb - 1    // the row above's bytes
    if y == 0 {
      // the row above is zeros: Up does nothing, Average and Paeth are Sub (Average of half the left)
      if f == 1 || f == 4 { unSub(raw, p, rb, bpp) }
      else if f == 3 { unAvgFirst(raw, p, rb, bpp) }
      else if f > 4 { throw "png: bad filter {f}" }
    } else {
      if f == 1 { unSub(raw, p, rb, bpp) }
      else if f == 2 { unUp(raw, p, q, rb) }
      else if f == 3 { unAvg(raw, p, q, rb, bpp) }
      else if f == 4 { unPaeth(raw, p, q, rb, bpp) }
      else if f > 4 { throw "png: bad filter {f}" }
    }
  }
}
fn unSub(raw: u8s, p: num, rb: num, bpp: num) {
  for i in bpp..rb { raw[p + i] = (raw[p + i] + raw[p + i - bpp]) & 255 }
}
fn unUp(raw: u8s, p: num, q: num, rb: num) {
  for i in 0..rb { raw[p + i] = (raw[p + i] + raw[q + i]) & 255 }
}
fn unAvgFirst(raw: u8s, p: num, rb: num, bpp: num) {
  for i in bpp..rb { raw[p + i] = (raw[p + i] + (raw[p + i - bpp] >> 1)) & 255 }
}
fn unAvg(raw: u8s, p: num, q: num, rb: num, bpp: num) {
  for i in 0..bpp { raw[p + i] = (raw[p + i] + (raw[q + i] >> 1)) & 255 }
  for i in bpp..rb { raw[p + i] = (raw[p + i] + ((raw[p + i - bpp] + raw[q + i]) >> 1)) & 255 }
}
fn unPaeth(raw: u8s, p: num, q: num, rb: num, bpp: num) {
  for i in 0..bpp { raw[p + i] = (raw[p + i] + raw[q + i]) & 255 }
  for i in bpp..rb {
    var a = raw[p + i - bpp]
    var b = raw[q + i]
    var c = raw[q + i - bpp]
    var pa = b - c
    var pb = a - c
    var pc = pa + pb
    if pa < 0 { pa = -pa }
    if pb < 0 { pb = -pb }
    if pc < 0 { pc = -pc }
    var pr = c
    if pa <= pb && pa <= pc { pr = a } else if pb <= pc { pr = b }
    raw[p + i] = (raw[p + i] + pr) & 255
  }
}

// Unfiltered rows (one pass of p = [x0, y0, dx, dy]) to RGBA pixels of out (w wide). key: tRNS's color key
// (keyG, keyB for RGB), -1 for none.
fn expand(raw: u8s, off: num, rb: num, pw: num, ph: num, p: list, w: num, ctype: num, depth: num, pal: u8s,
  key: num, keyG: num, keyB: num, out: u8s) {
  var x0 = p[0]
  var y0 = p[1]
  var step = p[2] * 4
  var dy = p[3]
  for y in 0..ph {
    var s = off + y * (rb + 1) + 1
    var o = ((y0 + y * dy) * w + x0) * 4
    if depth == 8 {
      if ctype == 6 { rowRgba8(raw, s, out, o, step, pw) }
      else if ctype == 2 { rowRgb8(raw, s, out, o, step, pw, key, keyG, keyB) }
      else if ctype == 3 { rowPal8(raw, s, out, o, step, pw, pal) }
      else if ctype == 0 { rowGray8(raw, s, out, o, step, pw, key) }
      else { rowGrayA8(raw, s, out, o, step, pw) }
    } else if depth == 16 {
      row16(raw, s, out, o, step, pw, ctype, key, keyG, keyB)
    } else {
      rowLow(raw, s, out, o, step, pw, ctype, depth, pal, key)
    }
  }
}
fn rowRgba8(raw: u8s, s: num, out: u8s, o: num, step: num, pw: num) {
  for x in 0..pw {
    out[o] = raw[s]
    out[o + 1] = raw[s + 1]
    out[o + 2] = raw[s + 2]
    out[o + 3] = raw[s + 3]
    s += 4
    o += step
  }
}
fn rowRgb8(raw: u8s, s: num, out: u8s, o: num, step: num, pw: num, key: num, keyG: num, keyB: num) {
  if key < 0 {
    for x in 0..pw {
      out[o] = raw[s]
      out[o + 1] = raw[s + 1]
      out[o + 2] = raw[s + 2]
      out[o + 3] = 255
      s += 3
      o += step
    }
    return
  }
  for x in 0..pw {
    var r = raw[s]
    var g = raw[s + 1]
    var bl = raw[s + 2]
    out[o] = r
    out[o + 1] = g
    out[o + 2] = bl
    var a = 255
    if r == key && g == keyG && bl == keyB { a = 0 }
    out[o + 3] = a
    s += 3
    o += step
  }
}
fn rowPal8(raw: u8s, s: num, out: u8s, o: num, step: num, pw: num, pal: u8s) {
  for x in 0..pw {
    var i = raw[s] * 4
    out[o] = pal[i]
    out[o + 1] = pal[i + 1]
    out[o + 2] = pal[i + 2]
    out[o + 3] = pal[i + 3]
    s += 1
    o += step
  }
}
fn rowGray8(raw: u8s, s: num, out: u8s, o: num, step: num, pw: num, key: num) {
  for x in 0..pw {
    var g = raw[s]
    out[o] = g
    out[o + 1] = g
    out[o + 2] = g
    var a = 255
    if g == key { a = 0 }
    out[o + 3] = a
    s += 1
    o += step
  }
}
fn rowGrayA8(raw: u8s, s: num, out: u8s, o: num, step: num, pw: num) {
  for x in 0..pw {
    var g = raw[s]
    out[o] = g
    out[o + 1] = g
    out[o + 2] = g
    out[o + 3] = raw[s + 1]
    s += 2
    o += step
  }
}
// 16-bit samples: the high byte of each (the color key compares all 16 bits)
fn row16(raw: u8s, s: num, out: u8s, o: num, step: num, pw: num, ctype: num, key: num, keyG: num, keyB: num) {
  for x in 0..pw {
    if ctype == 6 {
      out[o] = raw[s]  out[o + 1] = raw[s + 2]  out[o + 2] = raw[s + 4]  out[o + 3] = raw[s + 6]
      s += 8
    } else if ctype == 2 {
      out[o] = raw[s]  out[o + 1] = raw[s + 2]  out[o + 2] = raw[s + 4]
      var hit = ((raw[s] << 8) | raw[s + 1]) == key && ((raw[s + 2] << 8) | raw[s + 3]) == keyG && ((raw[s + 4] << 8) | raw[s + 5]) == keyB
      out[o + 3] = hit ? 0 : 255
      s += 6
    } else if ctype == 0 {
      var g = raw[s]
      out[o] = g  out[o + 1] = g  out[o + 2] = g  out[o + 3] = ((raw[s] << 8) | raw[s + 1]) == key ? 0 : 255
      s += 2
    } else {
      var g = raw[s]
      out[o] = g  out[o + 1] = g  out[o + 2] = g  out[o + 3] = raw[s + 2]
      s += 4
    }
    o += step
  }
}
// 1, 2 and 4-bit gray or palette indexes, first pixel in the high bits
fn rowLow(raw: u8s, s: num, out: u8s, o: num, step: num, pw: num, ctype: num, depth: num, pal: u8s, key: num) {
  var mask = (1 << depth) - 1
  var scale = 255 / mask
  for x in 0..pw {
    var bit = x * depth
    var v = (raw[s + (bit >> 3)] >> (8 - depth - (bit & 7))) & mask
    if ctype == 3 {
      var i = v * 4
      out[o] = pal[i]  out[o + 1] = pal[i + 1]  out[o + 2] = pal[i + 2]  out[o + 3] = pal[i + 3]
    } else {
      var g = v * scale
      out[o] = g  out[o + 1] = g  out[o + 2] = g  out[o + 3] = v == key ? 0 : 255
    }
    o += step
  }
}

fn pngOrientation(b: u8s): num {
  var pos = 8
  var n = b.len()
  while pos + 8 <= n {
    var len = be32(b, pos)
    var kind = be32(b, pos + 4)
    if kind == 0x65584966 { return tiffOrientation(b, pos + 8, pos + 8 + len) }   // eXIf
    if kind == 0x49444154 || kind == 0x49454E44 { break }
    pos += 12 + len
  }
  return 1
}

// The orientation tag (0x0112) of the TIFF structure in b[t..end), else 1.
fn tiffOrientation(b: u8s, t: num, end: num): num {
  var little = b[t] == 0x49
  var u16 = fn(i) { return little ? b[i] | (b[i + 1] << 8) : (b[i] << 8) | b[i + 1] }
  var u32 = fn(i) { return little ? u16(i) + u16(i + 2) * 65536 : u16(i) * 65536 + u16(i + 2) }
  var ifd = t + u32(t + 4)
  if ifd + 2 > end { return 1 }
  var count = u16(ifd)
  for i in 0..count {
    var e = ifd + 2 + i * 12
    if e + 12 > end { break }
    if u16(e) == 0x0112 { return u16(e + 8) }
  }
  return 1
}

// ---- JPEG decoding

var ZZ = i32s([0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14,
  21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54,
  47, 55, 62, 63])
var AAN = [1.0, 1.387039845, 1.306562965, 1.175875602, 1.0, 0.785694958, 0.541196100, 0.275899379]

fn jpegOrientation(b: u8s): num {
  var pos = 2
  var n = b.len()
  while pos + 4 <= n {
    if b[pos] != 0xFF { break }
    var m = b[pos + 1]
    if m == 0xFF { pos += 1  continue }
    if m == 0xDA || m == 0xD9 { break }
    var len = be16(b, pos + 2)
    var d = pos + 4
    if m == 0xE1 && len >= 14 && b[d] == 0x45 && b[d + 1] == 0x78 && b[d + 2] == 0x69 && b[d + 3] == 0x66 && b[d + 4] == 0 {
      return tiffOrientation(b, d + 6, pos + 2 + len)
    }
    pos += 2 + len
  }
  return 1
}

class Comp {
  var id: num = 0
  var h: num = 1
  var v: num = 1
  var tq: num = 0
  var bw: num = 0          // blocks across, padded to whole MCUs
  var bh: num = 0
  var cw: num = 0          // blocks the component itself covers (non-interleaved scans)
  var ch: num = 0
  var coefs: i32s? = nil   // progressive: every block's coefficients, natural order
  var plane: u8s? = nil    // samples, bw * 8 wide
  var pred: num = 0
  var dc: i32s? = nil
  var ac: i32s? = nil
}

// The decoder's state: the bytes, where it is, and the entropy-coded bits it holds.
class Jpg {
  var src: u8s? = nil
  var n: num = 0
  var pos: num = 0
  var bb: num = 0
  var bc: num = 0
  var stop: bool = false    // at a marker: feed zeros
  var eof: bool = false     // ran off the end of the bytes
  var eobrun: num = 0
  fn init(src: u8s) { self.src = src  self.n = src.len() }

  fn fill() {
    var src = self.src
    while self.bc <= 24 {
      var c = 0
      if !self.stop {
        var p = self.pos
        if p >= self.n { self.stop = true  self.eof = true }
        else {
          c = src[p]
          if c == 0xFF {
            var nx = p + 1 < self.n ? src[p + 1] : 0xD9
            if nx == 0 { self.pos = p + 2 } else { self.stop = true  c = 0 }
          } else {
            self.pos = p + 1
          }
        }
      }
      self.bb = ((self.bb & 0xFFFFFF) << 8) | c
      self.bc += 8
    }
  }
  fn bits(k: num): num {
    if k == 0 { return 0 }
    if self.bc < k { self.fill() }
    self.bc -= k
    return (self.bb >> self.bc) & ((1 << k) - 1)
  }
  fn bit(): num {
    if self.bc < 1 { self.fill() }
    self.bc -= 1
    return (self.bb >> self.bc) & 1
  }
  // the k-bit value that follows, sign-extended as JPEG codes it
  fn extend(k: num): num {
    if k == 0 { return 0 }
    if self.bc < k { self.fill() }
    self.bc -= k
    var v = (self.bb >> self.bc) & ((1 << k) - 1)
    return v < (1 << (k - 1)) ? v - (1 << k) + 1 : v
  }
  fn huff(t: i32s): num {
    if self.bc < 16 { self.fill() }
    var e = t[(self.bb >> (self.bc - 16)) & 0xFFFF]
    var l = e >> 8
    if l == 0 { throw "jpeg: bad huffman code" }
    self.bc -= l
    return e & 255
  }
  // drop the bits held, and move past the restart marker that should be next
  fn restart() {
    self.bb = 0
    self.bc = 0
    self.stop = false
    self.eobrun = 0
    var src = self.src
    while self.pos + 1 < self.n {
      if src[self.pos] == 0xFF && src[self.pos + 1] >= 0xD0 && src[self.pos + 1] <= 0xD7 { self.pos += 2  return }
      if src[self.pos] == 0xFF && src[self.pos + 1] != 0 && src[self.pos + 1] != 0xFF { return }
      self.pos += 1
    }
  }
}

// A JPEG Huffman table (DHT's 16 counts at b[c], symbols after) as a 16-bit lookup: entry length << 8 | symbol.
fn jpegTable(b: u8s, c: num): i32s ! {
  var t = i32s(65536)
  var code = 0
  var k = c + 16
  for l in 1..17 {
    var cnt = b[c + l - 1]
    for i in 0..cnt {
      if code >= (1 << l) { throw "jpeg: bad huffman table" }
      var lo = code << (16 - l)
      var e = (l << 8) | b[k]
      for j in 0..(1 << (16 - l)) { t[lo + j] = e }
      code += 1
      k += 1
    }
    code = code << 1
  }
  return t
}

fn decodeJpeg(b: u8s): Image {
  var n = b.len()
  var qts = [nil, nil, nil, nil]
  var dcs = [nil, nil, nil, nil]
  var acs = [nil, nil, nil, nil]
  var comps = []
  var w = 0
  var h = 0
  var progressive = false
  var maxH = 1
  var maxV = 1
  var mcusX = 0
  var mcusY = 0
  var ri = 0
  var adobe = -1
  var frame = false
  var pos = 2
  var block = i32s(64)
  var ws = f32s(64)
  while pos < n {
    if b[pos] != 0xFF { pos += 1  continue }
    var m = b[pos + 1]
    if m == 0xFF || m == 0 || m == 0x01 || (m >= 0xD0 && m <= 0xD7) { pos += 1 + (m == 0xFF ? 0 : 1)  continue }
    if m == 0xD9 { break }
    var len = be16(b, pos + 2)
    var d = pos + 4
    var end = pos + 2 + len
    if end > n { throw "jpeg: segment past the end" }
    if m == 0xDB {
      var p = d
      while p < end {
        var pq = b[p] >> 4
        var tq = b[p] & 15
        var q = i32s(64)
        p += 1
        for i in 0..64 {
          q[ZZ[i]] = pq == 0 ? b[p + i] : be16(b, p + 2 * i)
        }
        p += pq == 0 ? 64 : 128
        if tq > 3 { throw "jpeg: bad table" }
        qts[tq] = q
      }
    } else if m == 0xC4 {
      var p = d
      while p < end {
        var tc = b[p] >> 4
        var th = b[p] & 15
        if th > 3 { throw "jpeg: bad table" }
        var t = jpegTable(b, p + 1)
        var cnt = 0
        for i in 0..16 { cnt += b[p + 1 + i] }
        if tc == 0 { dcs[th] = t } else { acs[th] = t }
        p += 17 + cnt
      }
    } else if m == 0xC0 || m == 0xC1 || m == 0xC2 {
      if b[d] != 8 { throw "jpeg: only 8-bit samples" }
      progressive = m == 0xC2
      h = be16(b, d + 1)
      w = be16(b, d + 3)
      if w == 0 || h == 0 { throw "jpeg: no size" }
      var nc = b[d + 5]
      if nc != 1 && nc != 3 && nc != 4 { throw "jpeg: {nc} components" }
      for i in 0..nc {
        var c = Comp()
        c.id = b[d + 6 + i * 3]
        c.h = b[d + 7 + i * 3] >> 4
        c.v = b[d + 7 + i * 3] & 15
        c.tq = b[d + 8 + i * 3]
        if c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4 || c.tq > 3 { throw "jpeg: bad component" }
        if c.h > maxH { maxH = c.h }
        if c.v > maxV { maxV = c.v }
        comps.push(c)
      }
      mcusX = floor((w + 8 * maxH - 1) / (8 * maxH))
      mcusY = floor((h + 8 * maxV - 1) / (8 * maxV))
      for c in comps {
        c.bw = mcusX * c.h
        c.bh = mcusY * c.v
        c.cw = floor((floor((w * c.h + maxH - 1) / maxH) + 7) / 8)
        c.ch = floor((floor((h * c.v + maxV - 1) / maxV) + 7) / 8)
        c.plane = u8s(c.bw * c.bh * 64)
        if progressive { c.coefs = i32s(c.bw * c.bh * 64) }
      }
      frame = true
    } else if m >= 0xC3 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC {
      throw "jpeg: unsupported coding"
    } else if m == 0xDD {
      ri = be16(b, d)
    } else if m == 0xEE && len >= 14 && b[d] == 0x41 && b[d + 1] == 0x64 && b[d + 2] == 0x6F && b[d + 3] == 0x62 && b[d + 4] == 0x65 {
      adobe = b[d + 11]
    } else if m == 0xDA {
      if !frame { throw "jpeg: scan before frame" }
      var ns = b[d]
      var sc = []
      for i in 0..ns {
        var id = b[d + 1 + i * 2]
        var t = b[d + 2 + i * 2]
        var c = nil
        for x in comps { if x.id == id { c = x } }
        if c == nil { throw "jpeg: bad scan component" }
        c.dc = dcs[t >> 4]
        c.ac = acs[t & 15]
        sc.push(c)
      }
      var ss = b[d + 1 + ns * 2]
      var se = b[d + 2 + ns * 2]
      var ah = b[d + 3 + ns * 2] >> 4
      var al = b[d + 3 + ns * 2] & 15
      var r = Jpg(b)
      r.pos = end
      scan(r, sc, ns, progressive, ss, se, ah, al, ri, mcusX, mcusY, qts, block, ws)
      if r.eof { throw "jpeg: truncated" }
      // on to the next marker
      pos = r.pos
      while pos + 1 < n && !(b[pos] == 0xFF && b[pos + 1] != 0 && !(b[pos + 1] >= 0xD0 && b[pos + 1] <= 0xD7)) { pos += 1 }
      continue
    }
    pos = end
  }
  if !frame { throw "jpeg: no frame" }
  if progressive {
    for c in comps {
      var q = qts[c.tq]
      if q == nil { throw "jpeg: no quantization table" }
      var fq = scaledQuant(q)
      var co = c.coefs
      var pl = c.plane
      var stride = c.bw * 8
      for by in 0..c.bh {
        for bx in 0..c.bw {
          idct(co, (by * c.bw + bx) * 64, fq, pl, by * 8 * stride + bx * 8, stride, ws)
        }
      }
    }
  }
  return colors(comps, w, h, maxH, maxV, adobe)
}

// A quantization table times the AAN IDCT's scale factors, as the IDCT wants it.
fn scaledQuant(q: i32s): f32s ! {
  var f = f32s(64)
  for i in 0..64 { f[i] = q[i] * AAN[i >> 3] * AAN[i & 7] }
  return f
}

// One scan: its MCUs, each component's blocks in them.
fn scan(r: Jpg, sc: list, ns: num, progressive: bool, ss: num, se: num, ah: num, al: num, ri: num, mcusX: num, mcusY: num,
  qts: list, block: i32s, ws: f32s) {
  var fqs = []
  for c in sc {
    c.pred = 0
    var q = qts[c.tq]
    if !progressive && q == nil { throw "jpeg: no quantization table" }
    fqs.push(progressive ? nil : scaledQuant(q))
    if (!progressive || ss == 0) && ah == 0 && c.dc == nil { throw "jpeg: no huffman table" }
    if (!progressive || ss > 0) && c.ac == nil { throw "jpeg: no huffman table" }
  }
  var single = ns == 1
  var total = single ? sc[0].cw * sc[0].ch : mcusX * mcusY
  var mode = !progressive ? 0 : ss == 0 ? (ah == 0 ? 1 : 2) : (ah == 0 ? 3 : 4)
  var done = 0
  while done < total {
    var count = ri > 0 ? ri : total
    if done + count > total { count = total - done }
    for i in 0..count {
      var mcu = done + i
      if single {
        var c = sc[0]
        var by = floor(mcu / c.cw)
        var bx = mcu - by * c.cw
        decodeBlock(r, c, by * c.bw + bx, mode, ss, se, al, block, fqs[0], ws)
      } else {
        var my = floor(mcu / mcusX)
        var mx = mcu - my * mcusX
        for k in 0..ns {
          var c = sc[k]
          for v in 0..c.v {
            for u in 0..c.h {
              decodeBlock(r, c, (my * c.v + v) * c.bw + mx * c.h + u, mode, ss, se, al, block, fqs[k], ws)
            }
          }
        }
      }
    }
    done += count
    if ri > 0 && done < total {
      r.restart()
      for c in sc { c.pred = 0 }
    }
  }
}

// Block number bi of c: decoded (mode 0, then put through the IDCT into c's plane) or one progressive pass of it.
fn decodeBlock(r: Jpg, c: Comp, bi: num, mode: num, ss: num, se: num, al: num, block: i32s, fq: f32s?, ws: f32s) {
  if mode == 0 {
    block.fill(0)
    var t = r.huff(c.dc)
    c.pred += r.extend(t)
    block[0] = c.pred
    var ac = c.ac
    var k = 1
    while k < 64 {
      var rs = r.huff(ac)
      var s = rs & 15
      var run = rs >> 4
      if s == 0 {
        if run < 15 { break }
        k += 16
        continue
      }
      k += run
      if k > 63 { throw "jpeg: bad block" }
      block[ZZ[k]] = r.extend(s)
      k += 1
    }
    var stride = c.bw * 8
    var by = floor(bi / c.bw)
    var bx = bi - by * c.bw
    if fq == nil { throw "jpeg: a sequential block without its quantization table" }  // (a progressive scan has none: mode isn't 0)
    idct(block, 0, fq, c.plane, by * 8 * stride + bx * 8, stride, ws)
    return
  }
  var co = c.coefs
  var o = bi * 64
  if mode == 1 {
    var t = r.huff(c.dc)
    c.pred += r.extend(t)
    co[o] = c.pred * (1 << al)
  } else if mode == 2 {
    if r.bit() == 1 { co[o] += 1 << al }
  } else if mode == 3 {
    if r.eobrun > 0 { r.eobrun -= 1  return }
    var ac = c.ac
    var k = ss
    while k <= se {
      var rs = r.huff(ac)
      var s = rs & 15
      var run = rs >> 4
      if s == 0 {
        if run < 15 { r.eobrun = (1 << run) - 1 + r.bits(run)  break }
        k += 16
        continue
      }
      k += run
      if k > 63 { throw "jpeg: bad block" }
      co[o + ZZ[k]] = r.extend(s) * (1 << al)
      k += 1
    }
  } else {
    var bit = 1 << al
    var k = ss
    if r.eobrun > 0 {
      r.eobrun -= 1
      while k <= se {
        var z = o + ZZ[k]
        if co[z] != 0 && r.bit() == 1 { co[z] += co[z] > 0 ? bit : -bit }
        k += 1
      }
      return
    }
    var ac = c.ac
    while k <= se {
      var rs = r.huff(ac)
      var s = rs & 15
      var run = rs >> 4
      var val = 0
      if s == 0 {
        if run < 15 {
          r.eobrun = (1 << run) - 1 + r.bits(run)
          run = 64
        }
      } else {
        if s != 1 { throw "jpeg: bad refinement" }
        val = r.bit() == 1 ? bit : -bit
      }
      while k <= se {
        var z = o + ZZ[k]
        k += 1
        if co[z] != 0 {
          if r.bit() == 1 { co[z] += co[z] > 0 ? bit : -bit }
        } else {
          if run == 0 {
            co[z] = val
            break
          }
          run -= 1
        }
      }
    }
  }
}

// The 8x8 inverse DCT (AAN, as libjpeg's float one) of coefficients co[o..o + 64) with scaled quantization fq,
// into out at oo, rows stride apart.
fn idct(co: i32s, o: num, fq: f32s, out: u8s, oo: num, stride: num, ws: f32s) {
  for c in 0..8 {
    var i = o + c
    if co[i + 8] == 0 && co[i + 16] == 0 && co[i + 24] == 0 && co[i + 32] == 0 && co[i + 40] == 0 && co[i + 48] == 0 && co[i + 56] == 0 {
      var dc = co[i] * fq[c]
      ws[c] = dc  ws[c + 8] = dc  ws[c + 16] = dc  ws[c + 24] = dc  ws[c + 32] = dc  ws[c + 40] = dc  ws[c + 48] = dc  ws[c + 56] = dc
      continue
    }
    var t0 = co[i] * fq[c]
    var t1 = co[i + 16] * fq[c + 16]
    var t2 = co[i + 32] * fq[c + 32]
    var t3 = co[i + 48] * fq[c + 48]
    var t10 = t0 + t2
    var t11 = t0 - t2
    var t13 = t1 + t3
    var t12 = (t1 - t3) * 1.414213562 - t13
    t0 = t10 + t13
    t3 = t10 - t13
    t1 = t11 + t12
    t2 = t11 - t12
    var t4 = co[i + 8] * fq[c + 8]
    var t5 = co[i + 24] * fq[c + 24]
    var t6 = co[i + 40] * fq[c + 40]
    var t7 = co[i + 56] * fq[c + 56]
    var z13 = t6 + t5
    var z10 = t6 - t5
    var z11 = t4 + t7
    var z12 = t4 - t7
    t7 = z11 + z13
    t11 = (z11 - z13) * 1.414213562
    var z5 = (z10 + z12) * 1.847759065
    t10 = 1.082392200 * z12 - z5
    t12 = -2.613125930 * z10 + z5
    t6 = t12 - t7
    t5 = t11 - t6
    t4 = t10 + t5
    ws[c] = t0 + t7
    ws[c + 56] = t0 - t7
    ws[c + 8] = t1 + t6
    ws[c + 48] = t1 - t6
    ws[c + 16] = t2 + t5
    ws[c + 40] = t2 - t5
    ws[c + 32] = t3 + t4
    ws[c + 24] = t3 - t4
  }
  for rr in 0..8 {
    var i = rr * 8
    var t10 = ws[i] + ws[i + 4]
    var t11 = ws[i] - ws[i + 4]
    var t13 = ws[i + 2] + ws[i + 6]
    var t12 = (ws[i + 2] - ws[i + 6]) * 1.414213562 - t13
    var t0 = t10 + t13
    var t3 = t10 - t13
    var t1 = t11 + t12
    var t2 = t11 - t12
    var z13 = ws[i + 5] + ws[i + 3]
    var z10 = ws[i + 5] - ws[i + 3]
    var z11 = ws[i + 1] + ws[i + 7]
    var z12 = ws[i + 1] - ws[i + 7]
    var t7 = z11 + z13
    t11 = (z11 - z13) * 1.414213562
    var z5 = (z10 + z12) * 1.847759065
    t10 = 1.082392200 * z12 - z5
    t12 = -2.613125930 * z10 + z5
    var t6 = t12 - t7
    var t5 = t11 - t6
    var t4 = t10 + t5
    var d = oo + rr * stride
    out[d] = sample(t0 + t7)
    out[d + 7] = sample(t0 - t7)
    out[d + 1] = sample(t1 + t6)
    out[d + 6] = sample(t1 - t6)
    out[d + 2] = sample(t2 + t5)
    out[d + 5] = sample(t2 - t5)
    out[d + 4] = sample(t3 + t4)
    out[d + 3] = sample(t3 - t4)
  }
}
fn sample(v: num): num ! {
  var s = floor(v / 8 + 128.5)
  return s < 0 ? 0 : s > 255 ? 255 : s
}

// The components' planes to RGBA: each sampled at its resolution (nearest), YCbCr (or Adobe's RGB, CMYK, YCCK) to RGB.
fn colors(comps: list, w: num, h: num, maxH: num, maxV: num, adobe: num): Image {
  var out = u8s(w * h * 4)
  var nc = comps.len()
  var xmaps = []
  for c in comps {
    var m = i32s(w)
    for x in 0..w { m[x] = floor(x * c.h / maxH) }
    xmaps.push(m)
  }
  var rows = []
  for c in comps { rows.push(0) }
  // YCbCr unless Adobe says otherwise (or, without an Adobe marker, the ids are R G B)
  var transform = nc == 3 ? adobe != 0 : adobe == 2
  if nc == 3 && adobe < 0 && comps[0].id == 82 && comps[1].id == 71 && comps[2].id == 66 { transform = false }
  for y in 0..h {
    for i in 0..nc { var c = comps[i]  rows[i] = floor(y * c.v / maxV) * c.bw * 8 }
    var o = y * w * 4
    if nc == 1 { grayRow(comps[0].plane, rows[0], xmaps[0], out, o, w) }
    else if nc == 3 && transform {
      yccRow(comps[0].plane, rows[0], xmaps[0], comps[1].plane, rows[1], xmaps[1], comps[2].plane, rows[2], xmaps[2], out, o, w)
    } else if nc == 3 {
      rgbRow(comps[0].plane, rows[0], xmaps[0], comps[1].plane, rows[1], xmaps[1], comps[2].plane, rows[2], xmaps[2], out, o, w)
    } else {
      cmykRow(comps, rows, xmaps, transform, out, o, w)
    }
  }
  return Image(w, h, out)
}
fn grayRow(p: u8s, r: num, m: i32s, out: u8s, o: num, w: num) {
  for x in 0..w {
    var g = p[r + m[x]]
    out[o] = g
    out[o + 1] = g
    out[o + 2] = g
    out[o + 3] = 255
    o += 4
  }
}
// libjpeg's YCbCr -> RGB tables (jdcolor.c): Cr's part of R, Cb's of B, and Cb's and Cr's of G (in 1/65536ths);
// and a clamp to 0..255 of v at v + 384.
var CR_R = nil
var CB_B = nil
var CB_G = nil
var CR_G = nil
var CLAMP = nil
fn yccTables() {
  if CR_R != nil { return }
  CR_R = i32s(256)
  CB_B = i32s(256)
  CB_G = i32s(256)
  CR_G = i32s(256)
  for i in 0..256 {
    var x = i - 128
    CR_R[i] = floor(1.40200 * 65536 * x + 32768) >> 16
    CB_B[i] = floor(1.77200 * 65536 * x + 32768) >> 16
    CB_G[i] = -floor(0.34414 * 65536 + 0.5) * x
    CR_G[i] = -floor(0.71414 * 65536 + 0.5) * x + 32768
  }
  CLAMP = u8s(1024)
  for i in 0..1024 { var v = i - 384  CLAMP[i] = v < 0 ? 0 : v > 255 ? 255 : v }
}
fn yccRow(p0: u8s, r0: num, m0: i32s, p1: u8s, r1: num, m1: i32s, p2: u8s, r2: num, m2: i32s, out: u8s, o: num, w: num) {
  yccTables()
  var crr = CR_R
  var cbb = CB_B
  var cbg = CB_G
  var crg = CR_G
  var cl = CLAMP
  for x in 0..w {
    var y = p0[r0 + m0[x]] + 384
    var cb = p1[r1 + m1[x]]
    var cr = p2[r2 + m2[x]]
    out[o] = cl[y + crr[cr]]
    out[o + 1] = cl[y + ((cbg[cb] + crg[cr]) >> 16)]
    out[o + 2] = cl[y + cbb[cb]]
    out[o + 3] = 255
    o += 4
  }
}
fn rgbRow(p0: u8s, r0: num, m0: i32s, p1: u8s, r1: num, m1: i32s, p2: u8s, r2: num, m2: i32s, out: u8s, o: num, w: num) {
  for x in 0..w {
    out[o] = p0[r0 + m0[x]]
    out[o + 1] = p1[r1 + m1[x]]
    out[o + 2] = p2[r2 + m2[x]]
    out[o + 3] = 255
    o += 4
  }
}
// CMYK (Adobe's, stored inverted) or YCCK
fn cmykRow(comps: list, rows: list, xmaps: list, ycck: bool, out: u8s, o: num, w: num) {
  var p0 = comps[0].plane
  var p1 = comps[1].plane
  var p2 = comps[2].plane
  var p3 = comps[3].plane
  var m0 = xmaps[0]
  var m1 = xmaps[1]
  var m2 = xmaps[2]
  var m3 = xmaps[3]
  for x in 0..w {
    var c = p0[rows[0] + m0[x]]
    var m = p1[rows[1] + m1[x]]
    var yy = p2[rows[2] + m2[x]]
    var k = p3[rows[3] + m3[x]]
    if ycck {
      var cb = m - 128
      var cr = yy - 128
      var y = c
      c = 255 - byteOf(y + 1.402 * cr)
      m = 255 - byteOf(y - 0.344136 * cb - 0.714136 * cr)
      yy = 255 - byteOf(y + 1.772 * cb)
    }
    out[o] = byteOf(c * k / 255)
    out[o + 1] = byteOf(m * k / 255)
    out[o + 2] = byteOf(yy * k / 255)
    out[o + 3] = 255
    o += 4
  }
}

// ---- JPEG encoding

var QLUMA = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51,
  87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92,
  95, 98, 112, 100, 103, 99]
var QCHROMA = [17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99,
  99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
  99, 99, 99, 99, 99]
// The standard Huffman tables (JPEG Annex K.3): 16 counts, then the symbols.
var DC_LUMA = [0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]
var DC_CHROMA = [0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]
var AC_LUMA = [0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d,
  0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
  0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18,
  0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
  0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
  0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
  0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
  0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5,
  0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa]
var AC_CHROMA = [0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77,
  0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
  0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25,
  0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
  0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
  0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
  0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
  0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4,
  0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa]

// Codes for a table spec as above: i32s of 256 entries, each code << 5 | length (0: no code).
fn encodeTable(spec: list): i32s ! {
  var t = i32s(256)
  var code = 0
  var k = 16
  for l in 1..17 {
    for i in 0..spec[l - 1] {
      t[spec[k]] = (code << 5) | l
      code += 1
      k += 1
    }
    code = code << 1
  }
  return t
}

// libjpeg's quality scaling of a base table (natural order, as the result).
fn quantTable(base: list, quality: num): i32s ! {
  var q = quality < 1 ? 1 : quality > 100 ? 100 : floor(quality)
  var scale = q < 50 ? floor(5000 / q) : 200 - q * 2
  var t = i32s(64)
  for i in 0..64 {
    var v = floor((base[i] * scale + 50) / 100)
    t[i] = v < 1 ? 1 : v > 255 ? 255 : v
  }
  return t
}

// The entropy coder's output: bytes, and the bits not yet a whole byte.
class Out {
  var buf: u8s? = nil
  var n: num = 0
  var bb: num = 0
  var bc: num = 0
  fn init(cap: num) { self.buf = u8s(cap) }
  fn byte(v: num) {
    if self.n >= self.buf.len() { self.grow() }
    self.buf[self.n] = v
    self.n += 1
  }
  fn grow() {
    var nb = u8s(self.buf.len() * 2 + 1024)
    copyBytes(nb, 0, self.buf, 0, self.n)
    self.buf = nb
  }
  fn word(v: num) { self.byte(v >> 8)  self.byte(v & 255) }
  // code: c << 5 | length
  fn code(c: num) { self.put(c >> 5, c & 31) }
  fn put(v: num, k: num) {
    self.bb = (self.bb << k) | v
    self.bc += k
    while self.bc >= 8 {
      self.bc -= 8
      var x = (self.bb >> self.bc) & 255
      self.byte(x)
      if x == 255 { self.byte(0) }
    }
    self.bb = self.bb & ((1 << self.bc) - 1)
  }
  fn flush() { if self.bc > 0 { self.put((1 << (8 - self.bc)) - 1, 8 - self.bc) } }
}

// img as a baseline JPEG: 4:2:0, libjpeg's standard tables scaled for quality (1..100), alpha over white.
pub fn encodeJpeg(img: Image, quality: num): u8s ! {
  var w = img.width
  var h = img.height
  if w < 1 || h < 1 || w > 65535 || h > 65535 { throw "encodeJpeg: can't encode {w}x{h} [image]" }
  var ql = quantTable(QLUMA, quality)
  var qc = quantTable(QCHROMA, quality)
  // divisors in natural order, with the AAN scale folded in
  var dl = f32s(64)
  var dch = f32s(64)
  for i in 0..64 {
    var s = AAN[i >> 3] * AAN[i & 7] * 8
    dl[i] = 1 / (ql[i] * s)
    dch[i] = 1 / (qc[i] * s)
  }
  // planes padded to whole 16x16 MCUs (edges repeated), level-shifted
  var pw = (w + 15) >> 4 << 4
  var ph = (h + 15) >> 4 << 4
  var cw = pw >> 1
  var Y = f32s(pw * ph)
  var Cb = f32s(cw * (ph >> 1))
  var Cr = f32s(cw * (ph >> 1))
  var src = img.data
  for y in 0..ph { toYcc(src, ((y < h ? y : h - 1)) * w * 4, w, pw, Y, y * pw, Cb, Cr, (y >> 1) * cw) }
  var o = Out(1024 + floor(w * h / 2))
  o.word(0xFFD8)
  o.word(0xFFE0) o.word(16) o.byte(0x4A) o.byte(0x46) o.byte(0x49) o.byte(0x46) o.byte(0) o.byte(1) o.byte(1) o.byte(0)
  o.word(1) o.word(1) o.byte(0) o.byte(0)
  o.word(0xFFDB) o.word(132)
  o.byte(0) for i in 0..64 { o.byte(ql[ZZ[i]]) }   // DQT: zigzag order
  o.byte(1) for i in 0..64 { o.byte(qc[ZZ[i]]) }
  o.word(0xFFC0) o.word(17) o.byte(8) o.word(h) o.word(w) o.byte(3)
  o.byte(1) o.byte(0x22) o.byte(0)
  o.byte(2) o.byte(0x11) o.byte(1)
  o.byte(3) o.byte(0x11) o.byte(1)
  var specs = [DC_LUMA, AC_LUMA, DC_CHROMA, AC_CHROMA]
  var classes = [0x00, 0x10, 0x01, 0x11]
  var size = 2
  for s in specs { size += s.len() + 1 }
  o.word(0xFFC4) o.word(size)
  for i in 0..4 { o.byte(classes[i]) for v in specs[i] { o.byte(v) } }
  o.word(0xFFDA) o.word(12) o.byte(3) o.byte(1) o.byte(0) o.byte(2) o.byte(0x11) o.byte(3) o.byte(0x11) o.byte(0) o.byte(63) o.byte(0)
  var dcl = encodeTable(DC_LUMA)
  var acl = encodeTable(AC_LUMA)
  var dcc = encodeTable(DC_CHROMA)
  var acc = encodeTable(AC_CHROMA)
  var blk = f32s(64)
  var q = i32s(64)
  var preds = [0, 0, 0]
  var ch2 = ph >> 1
  for my in 0..(ph >> 4) {
    for mx in 0..(pw >> 4) {
      for k in 0..4 {
        load(Y, pw, mx * 16 + (k & 1) * 8, my * 16 + (k >> 1) * 8, blk)
        preds[0] = encodeBlock(o, blk, dl, q, preds[0], dcl, acl)
      }
      load(Cb, cw, mx * 8, my * 8, blk)
      preds[1] = encodeBlock(o, blk, dch, q, preds[1], dcc, acc)
      load(Cr, cw, mx * 8, my * 8, blk)
      preds[2] = encodeBlock(o, blk, dch, q, preds[2], dcc, acc)
    }
  }
  o.flush()
  o.word(0xFFD9)
  return o.buf.slice(0, o.n)
}

// One row of RGBA pixels (w of them, repeated to pw) to Y, and a quarter of it added to the chroma at ci.
fn toYcc(src: u8s, row: num, w: num, pw: num, Y: f32s, yo: num, Cb: f32s, Cr: f32s, ci: num) {
  for x in 0..pw {
    var p = row + (x < w ? x : w - 1) * 4
    var a = src[p + 3]
    var r = src[p]
    var g = src[p + 1]
    var b = src[p + 2]
    if a != 255 {
      var k = 255 - a
      r = (r * a + 255 * k) / 255
      g = (g * a + 255 * k) / 255
      b = (b * a + 255 * k) / 255
    }
    Y[yo + x] = 0.299 * r + 0.587 * g + 0.114 * b - 128
    var c = ci + (x >> 1)
    Cb[c] += (-0.168736 * r - 0.331264 * g + 0.5 * b) * 0.25
    Cr[c] += (0.5 * r - 0.418688 * g - 0.081312 * b) * 0.25
  }
}

fn load(p: f32s, stride: num, x: num, y: num, blk: f32s) {
  var k = 0
  for r in 0..8 {
    var i = (y + r) * stride + x
    for c in 0..8 { blk[k] = p[i + c]  k += 1 }
  }
}

// One block: forward DCT (AAN, as libjpeg's float one), quantize, Huffman code. The block's DC, for the next.
fn encodeBlock(o: Out, d: f32s, div: f32s, q: i32s, pred: num, dct: i32s, act: i32s): num {
  for r in 0..8 {
    var i = r * 8
    var t0 = d[i] + d[i + 7]
    var t7 = d[i] - d[i + 7]
    var t1 = d[i + 1] + d[i + 6]
    var t6 = d[i + 1] - d[i + 6]
    var t2 = d[i + 2] + d[i + 5]
    var t5 = d[i + 2] - d[i + 5]
    var t3 = d[i + 3] + d[i + 4]
    var t4 = d[i + 3] - d[i + 4]
    var t10 = t0 + t3
    var t13 = t0 - t3
    var t11 = t1 + t2
    var t12 = t1 - t2
    d[i] = t10 + t11
    d[i + 4] = t10 - t11
    var z1 = (t12 + t13) * 0.707106781
    d[i + 2] = t13 + z1
    d[i + 6] = t13 - z1
    t10 = t4 + t5
    t11 = t5 + t6
    t12 = t6 + t7
    var z5 = (t10 - t12) * 0.382683433
    var z2 = 0.541196100 * t10 + z5
    var z4 = 1.306562965 * t12 + z5
    var z3 = t11 * 0.707106781
    var z11 = t7 + z3
    var z13 = t7 - z3
    d[i + 5] = z13 + z2
    d[i + 3] = z13 - z2
    d[i + 1] = z11 + z4
    d[i + 7] = z11 - z4
  }
  for c in 0..8 {
    var t0 = d[c] + d[c + 56]
    var t7 = d[c] - d[c + 56]
    var t1 = d[c + 8] + d[c + 48]
    var t6 = d[c + 8] - d[c + 48]
    var t2 = d[c + 16] + d[c + 40]
    var t5 = d[c + 16] - d[c + 40]
    var t3 = d[c + 24] + d[c + 32]
    var t4 = d[c + 24] - d[c + 32]
    var t10 = t0 + t3
    var t13 = t0 - t3
    var t11 = t1 + t2
    var t12 = t1 - t2
    d[c] = t10 + t11
    d[c + 32] = t10 - t11
    var z1 = (t12 + t13) * 0.707106781
    d[c + 16] = t13 + z1
    d[c + 48] = t13 - z1
    t10 = t4 + t5
    t11 = t5 + t6
    t12 = t6 + t7
    var z5 = (t10 - t12) * 0.382683433
    var z2 = 0.541196100 * t10 + z5
    var z4 = 1.306562965 * t12 + z5
    var z3 = t11 * 0.707106781
    var z11 = t7 + z3
    var z13 = t7 - z3
    d[c + 40] = z13 + z2
    d[c + 24] = z13 - z2
    d[c + 8] = z11 + z4
    d[c + 56] = z11 - z4
  }
  for i in 0..64 { q[i] = floor(d[i] * div[i] + 0.5) }
  return entropy(o, q, pred, dct, act)
}

// A quantized block's Huffman codes (each table entry code << 5 | length) and bits, after the bytes in o, with
// 0xFF stuffed. Its DC, for the next block's prediction.
fn entropy(o: Out, q: i32s, pred: num, dct: i32s, act: i32s): num {
  if o.n + 1024 > o.buf.len() { o.grow() }
  var buf = o.buf
  var n = o.n
  var bb = o.bb
  var bc = o.bc
  var dc = q[0]
  var diff = dc - pred
  var a = diff < 0 ? -diff : diff
  var nb = 0
  while a > 0 { a = a >> 1  nb += 1 }
  var e = dct[nb]
  bb = (bb << (e & 31)) | (e >> 5)
  bc += e & 31
  if nb > 0 { bb = (bb << nb) | (diff < 0 ? diff + (1 << nb) - 1 : diff)  bc += nb }
  while bc >= 8 { bc -= 8  var x = (bb >> bc) & 255  buf[n] = x  n += 1  if x == 255 { buf[n] = 0  n += 1 } }  bb = bb & ((1 << bc) - 1)
  var run = 0
  var zz = ZZ
  for k in 1..64 {
    var v = q[zz[k]]
    if v == 0 { run += 1  continue }
    while run > 15 {
      e = act[0xF0]
      bb = (bb << (e & 31)) | (e >> 5)
      bc += e & 31
      while bc >= 8 { bc -= 8  var x = (bb >> bc) & 255  buf[n] = x  n += 1  if x == 255 { buf[n] = 0  n += 1 } }  bb = bb & ((1 << bc) - 1)
      run -= 16
    }
    var m = v < 0 ? -v : v
    var sz = 0
    while m > 0 { m = m >> 1  sz += 1 }
    e = act[(run << 4) | sz]
    bb = (bb << (e & 31)) | (e >> 5)
    bc += e & 31
    while bc >= 8 { bc -= 8  var x = (bb >> bc) & 255  buf[n] = x  n += 1  if x == 255 { buf[n] = 0  n += 1 } }  bb = bb & ((1 << bc) - 1)
    bb = (bb << sz) | (v < 0 ? v + (1 << sz) - 1 : v)
    bc += sz
    while bc >= 8 { bc -= 8  var x = (bb >> bc) & 255  buf[n] = x  n += 1  if x == 255 { buf[n] = 0  n += 1 } }  bb = bb & ((1 << bc) - 1)
    run = 0
  }
  if run > 0 {
    e = act[0]
    bb = (bb << (e & 31)) | (e >> 5)
    bc += e & 31
    while bc >= 8 { bc -= 8  var x = (bb >> bc) & 255  buf[n] = x  n += 1  if x == 255 { buf[n] = 0  n += 1 } }  bb = bb & ((1 << bc) - 1)
  }
  o.n = n
  o.bb = bb
  o.bc = bc
  return dc
}
