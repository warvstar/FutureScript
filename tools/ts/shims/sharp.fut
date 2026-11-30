// sharp for translated TypeScript, over std/image (written in fut, not libvips): sharp(input, opts) with rotate,
// clone, resize, jpeg, webp, toBuffer and metadata. Reads PNG and JPEG (std/image's decode); writes JPEG only:
// webp() and jpeg() both give a baseline 4:2:0 JPEG at opts.quality (default 80), and info.format says "jpeg".
// Whatever reads the output must sniff the bytes, not trust the call. Not here: other output formats, toFile,
// extract, composite, the fit "contain", stats, streams. The input is a u8s (Node's Buffer here) or a file's path.
// Like sharp's, the work happens in toBuffer/metadata; it's done there and then (no thread pool), and the decoded
// image is kept for the clones of one sharp(input), so decoding happens once.

import "std/js"
import "std/image"

var UNSUPPORTED = "Input buffer contains unsupported image format"

// what clones share: the input and, once decoded, its image (and its turned versions)
class Source {
  var bytes: any = nil
  var limit: num = 0          // most pixels; 0: no limit
  var decoded: any = nil
  var failed: any = nil       // the error decoding gave, once it has
  var turned: map = {}        // orientation -> image
  fn init(bytes: any, limit: num) { self.bytes = bytes  self.limit = limit }

  // the decoded image (throws a js.Error when it can't be)
  fn image(): image.Image {
    if self.failed != nil { throw self.failed }
    if self.decoded == nil {
      var i = image.info(self.bytes)
      if i == nil { self.fail(UNSUPPORTED) }
      if self.limit > 0 && i.width * i.height > self.limit { self.fail("Input image exceeds pixel limit") }
      var img = image.decode(self.bytes)
      if img == nil { self.fail(UNSUPPORTED) }
      self.decoded = img
    }
    return self.decoded
  }
  // the image turned by EXIF orientation o (1..8)
  fn oriented(o: num): image.Image {
    var img = self.image()
    if o == 1 { return img }
    var k = str(o)
    if !self.turned.has(k) { self.turned[k] = image.oriented(img, o) }
    return self.turned[k]
  }
  fn fail(msg: str) {
    self.failed = js.thrown(js.Error(msg))
    throw self.failed
  }
}

// sharp(input, options): input a Buffer (u8s) or a path; options.limitInputPixels (default 268402689, 0 or false:
// none). Other options (animated, failOn, ...) are accepted and ignored.
pub fn sharp(input: any, opts?: any): Sharp {
  var limit = 268402689
  if js.typeof(opts) == "object" && opts != nil && opts["limitInputPixels"] != nil {
    var l = opts["limitInputPixels"]
    limit = l == false ? 0 : l == true ? 268402689 : js.toNumber(l)
  }
  var s = Sharp()
  if js.typeof(input) == "string" {
    var t = readFile(input)
    if t == nil { s.error = "Input file is missing: " + input } else { s.src = Source(js.bufferFrom(t), limit) }
  } else if typeOf(input) == "u8s" {
    s.src = Source(input, limit)
  } else {
    s.error = "Input file is missing"
  }
  return s
}

pub class Sharp {
  var src: any = nil              // the Source
  var error: any = nil            // why there's no input
  var autoOrient: bool = false
  var angle: num = 0              // 0 90 180 270, clockwise, after autoOrient
  var flipV: bool = false
  var flopH: bool = false
  var width: any = nil
  var height: any = nil
  var fit: str = "cover"
  var withoutEnlargement: bool = false
  var withoutReduction: bool = false
  var quality: num = 80

  // rotate(): turn the image upright by its EXIF orientation. rotate(angle): by a multiple of 90 degrees, clockwise.
  fn rotate(angle?: any, opts?: any): Sharp {
    if angle == nil || js.typeof(angle) == "object" { self.autoOrient = true  return self }
    var a = js.toNumber(angle)
    if a % 90 != 0 { throw js.thrown(js.Error("Unsupported angle: only multiples of 90 degrees ({a})")) }
    self.angle = ((self.angle + a) % 360 + 360) % 360
    return self
  }
  fn autoOrient_(): Sharp { self.autoOrient = true  return self }
  fn flip(on?: any): Sharp { self.flipV = on != false  return self }
  fn flop(on?: any): Sharp { self.flopH = on != false  return self }

  // A new Sharp with these settings and the same input (decoded once for all of them).
  fn clone(): Sharp {
    var c = Sharp()
    c.src = self.src
    c.error = self.error
    c.autoOrient = self.autoOrient
    c.angle = self.angle
    c.flipV = self.flipV
    c.flopH = self.flopH
    c.width = self.width
    c.height = self.height
    c.fit = self.fit
    c.withoutEnlargement = self.withoutEnlargement
    c.withoutReduction = self.withoutReduction
    c.quality = self.quality
    return c
  }

  // resize(width, height, options) or resize(options): {width, height, fit: cover (default) | inside | outside |
  // fill, withoutEnlargement, withoutReduction}. One of width and height alone keeps the aspect ratio.
  fn resize(a?: any, b?: any, c?: any): Sharp {
    var o = {}
    if js.typeof(a) == "object" && a != nil { o = a }
    else {
      if js.typeof(c) == "object" && c != nil { o = c }
      o = js.assign({}, o)
      if a != nil { o["width"] = a }
      if b != nil { o["height"] = b }
    }
    self.width = o["width"] == nil ? nil : js.toNumber(o["width"])
    self.height = o["height"] == nil ? nil : js.toNumber(o["height"])
    var fit = o["fit"] ?? "cover"
    if fit == "contain" { throw js.thrown(js.Error("resize: fit \"contain\" isn't supported in fut's sharp")) }
    if fit != "cover" && fit != "inside" && fit != "outside" && fit != "fill" { throw js.thrown(js.Error("Expected valid fit but received {fit}")) }
    self.fit = fit
    self.withoutEnlargement = js.truthy(o["withoutEnlargement"])
    self.withoutReduction = js.truthy(o["withoutReduction"])
    return self
  }

  // JPEG output at options.quality (1..100, default 80)
  fn jpeg(opts?: any): Sharp { self.quality = qualityOf(opts)  return self }
  // also JPEG (no WebP encoder here): options.quality as jpeg's
  fn webp(opts?: any): Sharp { self.quality = qualityOf(opts)  return self }

  // A promise of the JPEG's bytes, or with {resolveWithObject: true} of {data, info: {format, width, height,
  // channels, size}}. A failure rejects it with an Error.
  fn toBuffer(opts?: any): js.Promise {
    var out = nil
    var data = nil
    try {
      out = self.render()
      data = image.encodeJpeg(out, self.quality)
    } catch e {
      return js.promiseReject(js.caught(e))
    }
    if js.typeof(opts) == "object" && opts != nil && js.truthy(opts["resolveWithObject"]) {
      return js.promiseResolve({data: data, info: {format: "jpeg", width: out.width, height: out.height, channels: 3,
        premultiplied: false, size: data.len()}})
    }
    return js.promiseResolve(data)
  }

  // A promise of {format, width, height, orientation, size, channels, hasAlpha} of the input, as stored (orientation
  // 1..8; 5..8 mean width and height swap when shown). Only the header is read.
  fn metadata(): js.Promise {
    if self.error != nil { return js.promiseReject(js.Error(self.error)) }
    var b = self.src.bytes
    var i = image.info(b)
    if i == nil { return js.promiseReject(js.Error(UNSUPPORTED)) }
    var hasAlpha = i.format == "png" && pngAlpha(b)
    return js.promiseResolve({format: i.format, width: i.width, height: i.height, orientation: image.orientation(b),
      size: b.len(), channels: hasAlpha ? 4 : 3, hasAlpha: hasAlpha})
  }

  // the image these settings make
  fn render(): image.Image {
    if self.error != nil { throw js.thrown(js.Error(self.error)) }
    var o = self.autoOrient ? image.orientation(self.src.bytes) : 1
    var img = self.src.oriented(o)
    if self.angle != 0 { img = image.oriented(img, self.angle == 90 ? 6 : self.angle == 180 ? 3 : 8) }
    if self.flipV { img = image.oriented(img, 4) }
    if self.flopH { img = image.oriented(img, 2) }
    return self.sized(img)
  }
  fn sized(img: image.Image): image.Image {
    if self.width == nil && self.height == nil { return img }
    var sw = img.width
    var sh = img.height
    var w = self.width
    var h = self.height
    // the scale for each side; one side alone: both the same
    var fx = w == nil ? h / sh : w / sw
    var fy = h == nil ? w / sw : h / sh
    if self.fit == "inside" { fx = fx < fy ? fx : fy  fy = fx }
    else if self.fit == "outside" || self.fit == "cover" { fx = fx > fy ? fx : fy  fy = fx }
    if self.withoutEnlargement { if fx > 1 { fx = 1 } if fy > 1 { fy = 1 } }
    if self.withoutReduction { if fx < 1 { fx = 1 } if fy < 1 { fy = 1 } }
    var nw = js.max(1, js.round(sw * fx))
    var nh = js.max(1, js.round(sh * fy))
    // inside: the side that limits is exactly the box's
    if self.fit == "inside" && w != nil && h != nil && !self.withoutEnlargement && !self.withoutReduction {
      if w / sw <= h / sh { nw = w } else { nh = h }
    }
    var out = nw == sw && nh == sh ? img : image.resize(img, nw, nh)
    if self.fit == "cover" && w != nil && h != nil && (nw > w || nh > h) {
      out = crop(out, w < nw ? w : nw, h < nh ? h : nh)
    }
    return out
  }
}

fn qualityOf(opts: any): num {
  if js.typeof(opts) != "object" || opts == nil || opts["quality"] == nil { return 80 }
  var q = js.toNumber(opts["quality"])
  if !(q >= 1 && q <= 100) { throw js.thrown(js.Error("Expected integer between 1 and 100 for quality but received {q}")) }
  return floor(q)
}

// the middle w x h of img
fn crop(img: image.Image, w: num, h: num): image.Image {
  var x0 = floor((img.width - w) / 2)
  var y0 = floor((img.height - h) / 2)
  var out = image.Image(w, h)
  var src = img.data
  var dst = out.data
  for y in 0..h {
    var s = ((y0 + y) * img.width + x0) * 4
    var d = y * w * 4
    for i in 0..w * 4 { dst[d + i] = src[s + i] }
  }
  return out
}

// does a PNG say it has alpha (an alpha channel, or tRNS)?
fn pngAlpha(b: any): bool {
  if b.len() < 26 { return false }
  var ct = b[25]
  if ct == 4 || ct == 6 { return true }
  var pos = 8
  while pos + 8 <= b.len() {
    var n = b[pos] * 16777216 + b[pos + 1] * 65536 + b[pos + 2] * 256 + b[pos + 3]
    var t = js.fromCharCode(b[pos + 4], b[pos + 5], b[pos + 6], b[pos + 7])
    if t == "tRNS" { return true }
    if t == "IDAT" || t == "IEND" { return false }
    pos += 12 + n
  }
  return false
}
