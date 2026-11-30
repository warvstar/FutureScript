import "./image.fut"

// A fixture's bytes (tests run from the repository root or from std/image)
fn fixture(name: str): u8s {
  var s = readFile("std/image/testdata/" + name) ?? readFile("testdata/" + name)
  if s == nil { throw "no fixture {name}" }
  var b = u8s(s.len())
  for i in 0..s.len() { b[i] = s.byte(i) }
  return b
}
fn bytesOf(l: list): u8s { return u8s(l) }
// [mean, max] absolute difference of the R G B bytes of two images of one size
fn diff(a: Image, b: Image): list {
  var sum = 0
  var most = 0
  for i in 0..a.data.len() {
    if i % 4 == 3 { continue }
    var d = a.data[i] - b.data[i]
    if d < 0 { d = -d }
    sum += d
    if d > most { most = d }
  }
  return [sum / (a.width * a.height * 3), most]
}
fn solid(w: num, h: num, rgba: list): Image {
  var img = Image(w, h)
  for i in 0..w * h { for c in 0..4 { img.data[i * 4 + c] = rgba[c] } }
  return img
}
fn px(img: Image, x: num, y: num): list { var i = (y * img.width + x) * 4  return img.data.slice(i, i + 4).toList() }

test "png: every color type and depth, palettes, tRNS, Adam7, stored and fixed blocks" {
  // 13x9 fixtures written by a Python script (zlib, each row a different filter); png_expected.json is its pixels as RGBA
  var expected = parseJson(readFile("std/image/testdata/png_expected.json") ?? readFile("testdata/png_expected.json"))
  var names = expected.keys()
  expect names.len() == 23
  for name in names {
    var img = decode(fixture(name + ".png"))
    expect img != nil
    expect img.width == 13 && img.height == 9
    expect img.data.toList() == expected[name]
  }
}

test "jpeg: baseline 4:2:0 4:2:2 4:4:4, gray, restarts, progressive, Adobe CMYK, as libjpeg decodes them" {
  // each *_ref.png is djpeg's float IDCT output (without fancy upsampling) of the fixture
  for name in ["j420", "j422", "j444", "jgray", "jrestart", "jprog", "jprog444", "sips", "cmyk"] {
    var img = decode(fixture(name + ".jpg"))
    var ref = decode(fixture(name + "_ref.png"))
    expect img != nil
    expect img.width == 35 && img.height == 27
    var d = diff(img, ref)
    expect d[1] <= 2
  }
}

test "format, info" {
  expect format(fixture("rgba8.png")) == "png" && format(fixture("j420.jpg")) == "jpeg" && format(u8s(10)) == nil
  expect info(fixture("rgb16_adam7.png")) == {format: "png", width: 13, height: 9}
  expect info(fixture("exif6.jpg")) == {format: "jpeg", width: 35, height: 27}
  expect info(fixture("jprog.jpg")) == {format: "jpeg", width: 35, height: 27}
  expect info(bytesOf([0xFF, 0xD8, 0xFF])) == nil
}

test "garbage, truncated and unsupported input: nil" {
  expect decode(u8s(0)) == nil
  expect decode(bytesOf([1, 2, 3, 4, 5, 6, 7, 8, 9, 10])) == nil
  var png = fixture("rgba8.png")
  expect decode(png.slice(0, 60)) == nil
  var jpg = fixture("j420.jpg")
  expect decode(jpg.slice(0, 500)) == nil
  // a GIF's header
  expect decode(bytesOf([0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 1, 0, 1, 0, 0, 0, 0])) == nil
  // PNG with a corrupt zlib stream
  var bad = png.slice(0, png.len())
  for i in 45..70 { bad[i] = 0xAA }
  expect decode(bad) == nil
}

test "orientation from EXIF" {
  expect orientation(fixture("exif6.jpg")) == 6      // big-endian TIFF
  expect orientation(fixture("exif3le.jpg")) == 3    // little-endian
  expect orientation(fixture("j420.jpg")) == 1
  expect orientation(fixture("rgba8.png")) == 1
  expect orientation(u8s(3)) == 1
  // the EXIF segment doesn't change the pixels
  var plain = decode(fixture("j420.jpg"))
  var six = decode(fixture("exif6.jpg"))
  expect plain.data.toList() == six.data.toList()
}

test "oriented: the eight orientations" {
  // 3x2: pixel values 0..5 in red, as
  //   0 1 2
  //   3 4 5
  var img = Image(3, 2)
  for i in 0..6 { img.data[i * 4] = i  img.data[i * 4 + 3] = 255 }
  var red = fn(o) { var r = oriented(img, o)  var out = []  for i in 0..6 { out.push(r.data[i * 4]) }  return [r.width, r.height, out] }
  expect red(1) == [3, 2, [0, 1, 2, 3, 4, 5]]
  expect red(2) == [3, 2, [2, 1, 0, 5, 4, 3]]
  expect red(3) == [3, 2, [5, 4, 3, 2, 1, 0]]
  expect red(4) == [3, 2, [3, 4, 5, 0, 1, 2]]
  expect red(5) == [2, 3, [0, 3, 1, 4, 2, 5]]
  expect red(6) == [2, 3, [3, 0, 4, 1, 5, 2]]
  expect red(7) == [2, 3, [5, 2, 4, 1, 3, 0]]
  expect red(8) == [2, 3, [2, 5, 1, 4, 0, 3]]
  var six = decode(fixture("exif6.jpg"))
  var up = oriented(six, orientation(fixture("exif6.jpg")))
  expect up.width == 27 && up.height == 35
  expect px(up, 26, 0) == px(six, 0, 0)    // the top left went to the top right
}

test "fitInside" {
  expect fitInside(3200, 2000, 1600) == [1600, 1000]
  expect fitInside(2000, 3200, 1600) == [1000, 1600]
  expect fitInside(800, 600, 1600) == [800, 600]          // never enlarged
  expect fitInside(1601, 10, 1600) == [1600, 10]
  expect fitInside(4032, 3024, 600) == [600, 450]
  expect fitInside(10000, 3, 600) == [600, 1]               // at least 1
  expect fitInside(1000, 500, 400, 100) == [200, 100]
  expect fitInside(1600, 1600, 1600) == [1600, 1600]
}

test "resize: sizes, area averages, alpha" {
  var j = decode(fixture("j444.jpg"))
  var small = resize(j, 10, 8)
  expect small.width == 10 && small.height == 8 && small.data.len() == 320
  var big = resize(j, 70, 54)
  expect big.width == 70 && big.height == 54
  expect resize(j, 1, 1).data.len() == 4
  // a solid color stays that color
  var s = resize(solid(37, 23, [10, 200, 30, 255]), 5, 3)
  for i in 0..15 { expect px(s, i % 5, floor(i / 5)) == [10, 200, 30, 255] }
  // 2x2 down to 1: the average
  var q = Image(2, 2)
  var vals = [0, 100, 200, 255]
  for i in 0..4 { q.data[i * 4] = vals[i]  q.data[i * 4 + 1] = 50  q.data[i * 4 + 3] = 255 }
  expect px(resize(q, 1, 1), 0, 0) == [139, 50, 0, 255]
  // a stripe of 1-pixel black and white columns averages to gray, with no aliasing
  var st = Image(64, 4)
  for y in 0..4 { for x in 0..64 { var v = x % 2 == 0 ? 0 : 255  var i = (y * 64 + x) * 4  st.data[i] = v  st.data[i + 1] = v  st.data[i + 2] = v  st.data[i + 3] = 255 } }
  var g = resize(st, 10, 1)
  for x in 0..10 { var v = px(g, x, 0)[0]  expect v >= 120 && v <= 135 }
  // a transparent pixel's color doesn't bleed into its opaque neighbour
  var t = Image(2, 1)
  t.data[0] = 255  t.data[3] = 0                      // transparent red
  t.data[5] = 255  t.data[7] = 255                    // opaque green
  expect px(resize(t, 1, 1), 0, 0) == [0, 255, 0, 128]
  expect throws { resize(j, 0, 5) }
}

test "encodeJpeg: a valid baseline JPEG that decodes close to its source" {
  var src = decode(fixture("j444.jpg"))
  var out = encodeJpeg(src, 90)
  expect format(out) == "jpeg"
  expect out[out.len() - 2] == 0xFF && out[out.len() - 1] == 0xD9
  var back = decode(out)
  expect back.width == 35 && back.height == 27
  var d = diff(src, back)
  expect d[0] < 5      // cjpeg -quality 90 -sample 2x2 -dct float of this source: 4.49 (900 bytes); ours 4.52 (898)
  expect d[1] < 60
  // lower quality: smaller, still close
  var low = encodeJpeg(src, 30)
  expect low.len() < out.len()
  expect diff(src, decode(low))[0] < 7.5   // cjpeg: 7.02
  // sizes that aren't whole MCUs, and the smallest
  for wh in [[1, 1], [17, 9], [16, 16], [8, 31]] {
    var img = resize(src, wh[0], wh[1])
    var b = decode(encodeJpeg(img, 80))
    expect b.width == wh[0] && b.height == wh[1]
  }
  // alpha goes over white
  var clear = solid(20, 20, [0, 0, 0, 0])
  var w = decode(encodeJpeg(clear, 80))
  expect px(w, 10, 10)[0] >= 250 && px(w, 10, 10)[1] >= 250
  var half = decode(encodeJpeg(solid(16, 16, [0, 0, 0, 128]), 95))
  var v = px(half, 8, 8)[0]
  expect v >= 122 && v <= 132
  // libjpeg's quality scaling: q 50 is the base table
  expect out.len() > 200
}
