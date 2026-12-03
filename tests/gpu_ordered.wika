// Run outside a test transaction so this exercises the compiled dispatch.
import "std/math"

type Words = {a: storage<list<u32>>, b: storage<list<u32>>}
gpu compute(4) fn shift(id: ComputeIn, io: Words) {
  io.b[id.x] = io.a[id.x] + 10
  io.a[id.x] = io.b[id.x] * 2
}

fn dispatch(words, lanes, length) {
  var views = {a: words.as(u32s, 0, 8), b: words.as(u32s, 4, length)}
  gpuDispatch(shift, {workgroups: 2, groups: {Words: views}, threads: 1, lanes: lanes})
}

var words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
dispatch(words, 4, 8)
print(words)  // expect: u32s[22, 24, 26, 28, 48, 32, 34, 36, 18]
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
dispatch(words, 8, 8)
print(words)  // expect: u32s[22, 24, 26, 28, 30, 32, 34, 36, 18]

// The second batch writes two lanes before hitting the short view.
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
try { dispatch(words, 4, 6) }
catch e { print(e.has("index 6 of a storage list of 6")) }  // expect: true
print(words)  // expect: u32s[22, 24, 26, 28, 14, 24, 16, 8, 9]

var separate = {a: u32s([1, 2, 3, 4, 5, 6, 7, 8]), b: u32s(6)}
try { gpuDispatch(shift, {workgroups: 2, groups: {Words: separate}, lanes: 4}) }
catch e { print(e.has("index 6 of a storage list of 6")) }  // expect: true
print(separate.a)  // expect: u32s[22, 24, 26, 28, 5, 6, 7, 8]
print(separate.b)  // expect: u32s[11, 12, 13, 14, 15, 16]

gpu compute(4) fn branch(id: ComputeIn, io: Words) {
  var seed = io.a[id.x]
  if (id.x & 1) == 0 {
    io.b[id.x] = seed + 10
    seed += 1
  } else if io.a[id.x] > seed {
    io.b[id.x] = io.a[id.x] + 20
    seed += 2
  }
  io.a[id.x] = io.b[id.x] * 2 + seed
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
gpuDispatch(branch, {workgroups: 2, groups: {Words: {a: words.as(u32s, 0, 8), b: words.as(u32s, 4, 8)}}, threads: 1, lanes: 4})
print(words)  // expect: u32s[24, 66, 30, 72, 120, 134, 42, 84, 37]

words = u32s(65)
for i in 0..65 { words[i] = i + 1 }
gpuDispatch(branch, {workgroups: 16, groups: {Words: {a: words.as(u32s, 0, 64), b: words.as(u32s, 4, 64)}}, threads: 1, lanes: 64})
print([words[0], words[31], words[63], words[64]])  // expect: [24, 156, 252, 93]

gpu compute(4) fn loop(id: ComputeIn, io: Words) {
  for i in 0..(id.x % 3 + 1) {
    if i == 0 && id.x == 2 { continue }
    io.b[id.x] = io.a[id.x] + i + 10
    if id.x == 1 { break }
    if id.x == 3 { return }
    io.a[id.x] = io.b[id.x] * 2
  }
  var once: u32 = 0
  while once < (id.x & 1) {
    once += 1
    io.a[id.x] = io.b[id.x] + 1
  }
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
gpuDispatch(loop, {workgroups: 2, groups: {Words: {a: words.as(u32s, 0, 8), b: words.as(u32s, 4, 8)}}, threads: 1, lanes: 4})
print(words)  // expect: u32s[22, 117, 116, 58, 118, 99, 98, 48, 47]

gpu compute(4) fn localStage(id: ComputeIn, io: Words) {
  var weights = u32s(3)
  weights[id.x % 3] = io.a[id.x] + 10
  io.b[id.x] = weights[id.x % 3]
  io.a[id.x] = io.b[id.x] * 2
}
words = u32s([1, 2, 3, 4, 5])
gpuDispatch(localStage, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4})
print(words)  // expect: u32s[22, 24, 26, 28, 14]

gpu compute(4) fn localFault(id: ComputeIn, io: Words) {
  var weights = u32s(2)
  io.a[id.x] += 10
  weights[id.x % 3] = io.b[id.x]
  io.b[id.x] = weights[0]
}
words = u32s([1, 2, 3, 4, 5])
try { gpuDispatch(localFault, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4}) }
catch e { print(e.has("index 2 of a list of 2")) }  // expect: true
print(words)  // expect: u32s[11, 12, 13, 14, 5]

gpu fn score(io: Words, i: u32, seed: u32): u32 {
  var value = io.b[i] * 2
  return value + seed
}
gpu compute(4) fn withHelper(id: ComputeIn, io: Words) {
  var seed = io.a[id.x]
  io.b[id.x] = seed + 10
  io.a[id.x] = score(io, id.x, seed)
}
words = u32s([1, 2, 3, 4, 5])
gpuDispatch(withHelper, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4})
print(words)  // expect: u32s[23, 26, 29, 32, 14]

type Floats = {a: storage<list<f32>>, b: storage<list<f32>>}
gpu compute(4) fn floatShift(id: ComputeIn, io: Floats) {
  var value = io.a[id.x]
  if value > 0.0 { value = -(-value) }
  io.b[id.x] = math.abs(value) * 2.0
  var shifted = io.b[id.x]
  io.a[id.x] = f32FromBits(f32Bits(shifted + 0.0))
}
fn floatWords() {
  var bits = u32s([0x7fa12345, 0xffc12345, 0x80000000, 0x3f800000, 0x40000000])
  var views = {a: bits.as(f32s, 0, 4), b: bits.as(f32s, 4, 4)}
  gpuDispatch(floatShift, {workgroups: 1, groups: {Floats: views}, lanes: 4})
  return bits
}
var floats = floatWords()
var reference
atomic { reference = floatWords() }
var different = 0
for i in 0..floats.len() { if floats[i] != reference[i] { different += 1 } }
print(different)  // expect: 0
print([floats[2], floats[3], floats[4]])  // expect: [0, 1073741824, 1073741824]

gpu compute(4) fn floatPairs(id: ComputeIn, io: Floats) {
  var pair = vec2f(io.a[id.x], io.b[id.x])
  var a = pair.x
  var b = pair[1]
  if id.x == 0 { io.b[id.x] = f32FromBits(f32Bits(a + b)) }
  if id.x == 1 { io.b[id.x] = f32FromBits(f32Bits(a - b)) }
  if id.x == 2 { io.b[id.x] = f32FromBits(f32Bits(a * b)) }
  if id.x == 3 { io.b[id.x] = f32FromBits(f32Bits(a / b)) }
  if id.x == 4 { io.b[id.x] = f32FromBits(f32Bits(a % b)) }
  if id.x == 5 { io.b[id.x] = f32FromBits(f32Bits(math.min(a, b))) }
  if id.x == 6 { io.b[id.x] = f32FromBits(f32Bits(math.clamp(a, b, 0.5))) }
  if id.x == 7 { io.b[id.x] = f32FromBits(f32Bits(math.mix(a, b, 0.5))) }
}
fn pairWords() {
  var bits = u32s([0x7fa12345, 0xffc23456, 0x7fc34567, 0xffa45678, 0x7fc56789, 0x7fa23456, 0, 0xffa45678,
                   0xffc65432, 0x7fa76543, 0xffa87654, 0x7fc98765, 0xffaa9876, 0x80000000, 0x80000000, 0x7fc87654])
  var views = {a: bits.as(f32s, 0, 8), b: bits.as(f32s, 32, 8)}
  gpuDispatch(floatPairs, {workgroups: 2, groups: {Floats: views}, lanes: 4})
  return bits.as(u32s, 32, 8)
}
var pairs = pairWords()
atomic { reference = pairWords() }
var mismatches = 0
for i in 0..pairs.len() { if pairs[i] != reference[i] { mismatches += 1 } }
print(mismatches)  // expect: 0

type Image = {source: texture2d<u32>}
type Pixels = {dest: storage<list<u32>>}
gpu compute(4) fn shade(id: ComputeIn, image: Image, pixels: Pixels) {
  pixels.dest[id.x] = image.source.load(id.x, 0, 0) + 10
}
fn shadeWords(bits, width) {
  var image = {source: {width: width, height: 1, format: "r32uint", levels: [bits.as(u8s, 0, width * 4)]}}
  var pixels = {dest: bits.as(u32s, 4, 8)}
  gpuDispatch(shade, {workgroups: 2, groups: {Image: image, Pixels: pixels}, lanes: 4})
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
shadeWords(words, 8)
print(words)  // expect: u32s[1, 11, 12, 13, 14, 24, 16, 17, 18]

words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
try { shadeWords(words, 6) }
catch e { print(e.has("texel (6, 0) of a texture whose level is smaller")) }  // expect: true
print(words)  // expect: u32s[1, 11, 12, 13, 14, 6, 7, 8, 9]

type TexturePair = {source: texture2d<u32>, bias: texture2d<u32>}
type TextureCoords = {ids: storage<list<u32>>}
gpu fn biasAt(images: TexturePair, x: u32): u32 { return images.bias.load(x, 0, 0) }
gpu compute(4) fn shadePair(id: ComputeIn, images: TexturePair, coords: TextureCoords, pixels: Pixels) {
  pixels.dest[id.x] += 1
  pixels.dest[id.x] = images.source.load(coords.ids[id.x], 0, 0) + biasAt(images, id.x)
}
fn shadePairWords(bits, sourceWidth, biasWidth, ids) {
  var source = {width: sourceWidth, height: 1, format: "r32uint", levels: [bits.as(u32s, 0, 4)]}
  var bias = {width: biasWidth, height: 1, format: "r32uint", levels: [u32s([10, 20, 30, 40])]}
  gpuDispatch(shadePair, {workgroups: 1, groups: {TexturePair: {source: source, bias: bias},
               TextureCoords: {ids: u32s(ids)}, Pixels: {dest: bits.as(u32s, 4, 4)}}, lanes: 4})
}
words = u32s([1, 2, 3, 4, 5])
shadePairWords(words, 4, 4, [0, 1, 2, 3])
print(words)  // expect: u32s[1, 11, 23, 34, 45]

words = u32s([1, 2, 3, 4, 5])
try { shadePairWords(words, 3, 1, [0, 1, 2, 3]) }
catch e { print(e.has("texel (3, 0) of a texture whose level is smaller")) }  // expect: true
print(words)  // expect: u32s[1, 3, 4, 5, 6]

words = u32s([1, 2, 3, 4, 5])
try { shadePairWords(words, 4, 1, [0, 1, 2, 3]) }
catch e { print(e.has("texel (1, 0) of a texture whose level is smaller") && e.has("in gpu fn biasAt")) }  // expect: true
print(words)  // expect: u32s[1, 3, 4, 5, 6]

words = u32s([1, 2, 3, 4, 5])
try { shadePairWords(words, 4, 4, [4, 1, 2]) }
catch e { print(e.has("texel (4, 0) of a texture whose level is smaller")) }  // expect: true
print(words)  // expect: u32s[1, 3, 4, 5, 6]

gpu compute(4) fn textureScatter(id: ComputeIn, image: Image, pixels: Pixels) {
  pixels.dest[image.source.load(id.x, 0, 0)] = id.x + 2
}
words = u32s([0, 1, 2, 8, 9])
var indices = {source: {width: 3, height: 1, format: "r32uint", levels: [words.as(u32s, 0, 3)]}}
try { gpuDispatch(textureScatter, {workgroups: 1, groups: {Image: indices, Pixels: {dest: words.as(u32s, 4, 4)}}, lanes: 4}) }
catch e { print(e.has("texel (3, 0) of a texture whose level is smaller")) }  // expect: true
print(words)  // expect: u32s[0, 2, 2, 4, 9]

type FloatImages = {source: texture2d, images: table<texture2d, 2>, nearest: sampler}
type ColorPixels = {dest: storage<list<vec4f>>}
gpu compute(4) fn shadeFloatWords(id: ComputeIn, textures: FloatImages, pixels: ColorPixels) {
  var color = textures.source.load(id.x, 0, 0)
  var sample = textures.images[id.x % 2].sampleLevel(textures.nearest, vec2f(0.625, 0.5), 0)
  pixels.dest[id.x] = vec4f(color.x, sample.x, color.zw)
}
words = u32s(17)
words[0] = 0x7fa12345
words[1] = 0x80000000
words[2] = 0x40000000
words[3] = 0x3f800000
var floatImage = {width: 4, height: 1, format: "r32float", levels: [words.as(u32s, 0, 4)]}
gpuDispatch(shadeFloatWords, {workgroups: 1, groups: {FloatImages: {source: floatImage, images: [floatImage, nil], nearest: {}},
             ColorPixels: {dest: words.as(f32s, 4, 16)}}, lanes: 4})
print([words[1], words[2], words[5], words[6], words[9], words[10], words[13]])  // expect: [2141266757, 1073741824, 2147483648, 0, 1073741824, 1073741824, 1065353216]

type Record = {tag: u32, total: u64}
type Records = {a: storage<list<Record>>, b: storage<list<Record>>}
gpu compute(4) fn records(id: ComputeIn, io: Records) {
  io.b[id.x] = {tag: io.a[id.x].tag + 10, total: io.a[id.x].total + u64(100)}
  io.a[id.x].tag = io.b[id.x].tag * 2
}
var packed = u32s([1, 100, 31, 0, 2, 101, 32, 0, 3, 102, 33, 0, 4, 103, 34, 0, 5, 104, 35, 0])
var recordsIo = {a: packed.as(u8s, 0, 64), b: packed.as(u8s, 16, 64)}
gpuDispatch(records, {workgroups: 1, groups: {Records: recordsIo}, lanes: 4})
print(packed)  // expect: u32s[22, 100, 31, 0, 24, 101, 131, 0, 26, 102, 132, 0, 28, 103, 133, 0, 14, 104, 134, 0]

type FloatRecord = {key: u32, uv: vec2f}
type FloatRecords = {a: storage<list<FloatRecord>>, b: storage<list<FloatRecord>>}
gpu compute(4) fn copyFloats(id: ComputeIn, io: FloatRecords) {
  var even = (id.x & 1) == 0
  io.b[id.x] = {key: even ? io.a[id.x].key : io.a[id.x].key + 10, uv: even ? io.a[id.x].uv : io.a[id.x].uv.yx}
  io.a[id.x].key = io.b[id.x].key * 2
}
var packedFloats = u32s([
  1, 100, 0x7fa12345, 0x80000000,
  2, 101, 0xffa12345, 0x7fc12345,
  3, 102, 0x7f800000, 0x3f800000,
  4, 103, 0xffc12345, 0xff800000,
  5, 104, 0, 0
])
var floatRecords = {a: packedFloats.as(u8s, 0, 64), b: packedFloats.as(u8s, 16, 64)}
gpuDispatch(copyFloats, {workgroups: 1, groups: {FloatRecords: floatRecords}, lanes: 4})
print(packedFloats)  // expect: u32s[2, 100, 2141266757, 2147483648, 24, 101, 2141266757, 2147483648, 6, 102, 2143363909, 4288750405, 28, 103, 2139095040, 1065353216, 14, 104, 4286578688, 4290847557]

type Channels = {raw: storage<list<u32>>, colors: storage<list<vec4f>>}
gpu compute(4) fn shiftComponents(id: ComputeIn, io: Channels) {
  io.colors[(id.x + 1) % 4].x = f32FromBits(io.raw[id.x * 4])
  io.colors[id.x].w = io.colors[(id.x + 3) % 4].x
}
words = u32s(16)
words[0] = 0x7fa12345
words[4] = 0x80000000
words[8] = 0x7fc12345
words[12] = 0x3f800000
gpuDispatch(shiftComponents, {workgroups: 1, groups: {Channels: {raw: words, colors: words.as(f32s)}}, lanes: 4})
print([words[0], words[4], words[8], words[12], words[3], words[7], words[11], words[15]])  // expect: [1065353216, 2141266757, 2147483648, 2143363909, 2143363909, 1065353216, 2141266757, 2147483648]

type Matrices = {data: storage<list<mat3x3f>>}
gpu compute(4) fn writeMatrixComponents(id: ComputeIn, io: Matrices) {
  io.data[0][id.x][2 - id.x % 3] = f32FromBits(0x7fa12345 + id.x)
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12])
try { gpuDispatch(writeMatrixComponents, {workgroups: 1, groups: {Matrices: {data: words.as(f32s)}}, lanes: 4}) }
catch e { print(e.has("index 3 of a matrix of 3 columns")) }  // expect: true
print(words)  // expect: u32s[1, 2, 2141266757, 4, 5, 2141266758, 7, 8, 2141266759, 10, 11, 12]

type UniformOffset = {start: u32}
type UniformAlias = {data: storage<list<u32>>, offset: uniform<UniformOffset>}
gpu compute(4) fn shiftUniform(id: ComputeIn, io: UniformAlias) {
  io.data[0] = 10 + id.x
  io.data[id.x + 1] = io.offset.start + id.x
}
words = u32s([3, 4, 5, 6, 7])
gpuDispatch(shiftUniform, {workgroups: 1, groups: {UniformAlias: {offset: words.as(u32s, 0, 1), data: words}}, lanes: 4})
print(words)  // expect: u32s[13, 13, 14, 15, 16]

words = u32s([3, 4, 5, 6, 7])
gpuDispatch(shiftUniform, {workgroups: 1, groups: {UniformAlias: {offset: {start: 3}, data: words}}, lanes: 4})
print(words)  // expect: u32s[13, 3, 4, 5, 6]

gpu compute(4) fn scatterUniform(id: ComputeIn, io: UniformAlias) {
  io.data[io.offset.start] = 1 + id.x
}
words = u32s([0, 4, 5, 6, 7])
gpuDispatch(scatterUniform, {workgroups: 1, groups: {UniformAlias: {offset: words.as(u32s, 0, 1), data: words}}, lanes: 4})
print(words)  // expect: u32s[1, 4, 5, 6, 7]

type UniformColor = {color: vec4f}
type UniformBits = {raw: storage<list<u32>>, spec: uniform<UniformColor>, dest: storage<list<vec4f>>}
gpu compute(4) fn copyUniformBits(id: ComputeIn, io: UniformBits) {
  io.raw[0] = 0x7fa12345 + id.x
  if io.spec.color.w > 0 {
    var color = io.spec.color.zxyw
    io.dest[id.x] = vec4f(color.x, f32FromBits(f32Bits(color.y)), color.zw)
  }
}
fn readUniformBits(raw, spec) {
  var out = u32s(16)
  gpuDispatch(copyUniformBits, {workgroups: 1, groups: {UniformBits: {raw: raw, spec: spec, dest: out.as(f32s)}}, lanes: 4})
  return [out[0], out[1], out[2], out[3], out[13]]
}
words = u32s([0xffa12345, 0x80000000, 0x7fc12345, 0x3f800000])
var uniformResult = readUniformBits(u32s(1), words)
print(uniformResult)  // expect: [2143363909, 4288750405, 2147483648, 1065353216, 4288750405]
uniformResult = readUniformBits(words, words)
print(uniformResult)  // expect: [2143363909, 2141266760, 2147483648, 1065353216, 2141266760]
uniformResult = readUniformBits(u32s(1), {color: vec4f(1, -0.0, 2, 1)})
print(uniformResult)  // expect: [1073741824, 1065353216, 2147483648, 1065353216, 1065353216]

gpu compute(4) fn parameterWords(c: ComputeIn, pixels: Pixels, sign: const<f32>, payload: immediate<UniformColor>) {
  var bits = f32Bits(sign)
  if c.x > 1 { bits = bits ^ f32Bits(payload.color.x) }
  pixels.dest[c.x] = bits | f32Bits(payload.color.y)
}
gpu compute(4) fn replaceParameter(c: ComputeIn, pixels: Pixels, initial: immediate<vec4f>) {
  initial.y = f32(c.x) + 1
  pixels.dest[c.x] = u32(initial.y) + u32(initial.z)
}
gpu compute(4) fn replaceParameterBits(c: ComputeIn, pixels: Pixels, initial: immediate<vec4f>) {
  initial.y = f32(c.x) + 1
  pixels.dest[c.x] = f32Bits(initial.y)
}
words = u32s(4)
gpuDispatch(parameterWords, {workgroups: 1, groups: {Pixels: {dest: words}}, consts: {sign: -0.0},
             immediates: {color: vec4f(-0.0, 0, 4, 1)}, lanes: 4})
print(words)  // expect: u32s[2147483648, 2147483648, 0, 0]
gpuDispatch(replaceParameter, {workgroups: 1, groups: {Pixels: {dest: words}}, immediates: vec4f(3, 0, 8, 0), lanes: 4})
print(words)  // expect: u32s[9, 10, 11, 12]
gpuDispatch(replaceParameterBits, {workgroups: 1, groups: {Pixels: {dest: words}}, immediates: vec4f(3, 0, 8, 0), lanes: 4})
print(words)  // expect: u32s[1065353216, 1073741824, 1077936128, 1082130432]

type ScalarAlias = {head: storage<u32>, rest: storage<list<u32>>}
gpu compute(4) fn scalarAlias(id: ComputeIn, io: ScalarAlias) {
  io.head = io.rest[id.x] + 10
  io.rest[id.x] = io.head + id.x
  io.head = io.rest[id.x] * 2
}
words = u32s([1, 2, 3, 4])
gpuDispatch(scalarAlias, {workgroups: 1, groups: {ScalarAlias: {head: words.as(u32s, 0, 1), rest: words}}, lanes: 4})
print(words)  // expect: u32s[34, 15, 16, 17]

gpu compute(4) fn matched(id: ComputeIn, io: Words) {
  match io.a[id.x] % 2 {
    1 { io.b[id.x] = io.a[id.x] + 10 }
    0 { io.b[id.x] = io.a[id.x] + 20 }
  }
  io.a[id.x] = io.b[id.x] * 2
}
words = u32s([1, 2, 3, 4, 5])
gpuDispatch(matched, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4})
print(words)  // expect: u32s[22, 62, 26, 66, 33]

gpu compute(4) fn gatherScatter(id: ComputeIn, io: Words) {
  io.b[3 - id.x] = io.a[3 - id.x] + 10
  io.a[id.x] = io.b[id.x] * 2
}
words = u32s([1, 2, 3, 4, 5])
gpuDispatch(gatherScatter, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4})
print(words)  // expect: u32s[22, 24, 26, 28, 14]

gpu compute(4) fn distantScatter(id: ComputeIn, io: Words) {
  io.a[id.x + 4] = io.b[(id.x + 3) % 4] + 10
  io.b[id.x] = io.a[(id.x + 1) % 4 + 4] * 2
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8])
gpuDispatch(distantScatter, {workgroups: 1, groups: {Words: {a: words, b: words.as(u32s, 16, 4)}}, lanes: 4})
print(words)  // expect: u32s[1, 2, 3, 4, 30, 32, 34, 36]

type InPlace = {data: storage<list<u32>>}
gpu compute(4) fn reverseGroup(id: ComputeIn, io: InPlace) {
  io.data[id.x] = io.data[3 - id.x]
}
words = u32s([1, 2, 3, 4])
gpuDispatch(reverseGroup, {workgroups: 1, groups: {InPlace: {data: words}}, lanes: 4})
print(words)  // expect: u32s[4, 3, 2, 1]

var ordinary = [1, 2, 3, 4]
gpuDispatch(reverseGroup, {workgroups: 1, groups: {InPlace: {data: ordinary}}, lanes: 4})
print(ordinary)  // expect: [4, 3, 2, 1]

gpu compute(4) fn invalidList(id: ComputeIn, io: Words) {
  io.a[id.x] = 10 + id.x
  io.b[id.x] = io.b[id.x] + io.a[id.x == 0 ? 8 : id.x]
}
var lists = {a: [1, 2, 3, 4], b: [1, 2, "bad", 4]}
try { gpuDispatch(invalidList, {workgroups: 1, groups: {Words: lists}, lanes: 4}) }
catch e { print(e.has("Words.b[i] is a u32")) }  // expect: true
print(lists.a)  // expect: [10, 11, 12, 13]
print(lists.b[2])  // expect: bad

gpu compute(2, 2) fn gridShift(id: ComputeIn, io: Words) {
  var index = id.x + 4 * id.y + 8 * id.z
  io.b[index] = io.a[index] + 10
  io.a[index] = io.b[index] + id.local
}
words = u32s(17)
for i in 0..17 { words[i] = i + 1 }
gpuDispatch(gridShift, {workgroups: [2, 1, 2], groups: {Words: {a: words.as(u32s, 0, 16), b: words.as(u32s, 4, 16)}}, lanes: 4})
print(words)  // expect: u32s[11, 13, 22, 15, 14, 19, 28, 21, 28, 21, 30, 23, 22, 27, 36, 29, 26]

gpu compute(2) fn slabShift(id: ComputeIn, io: Words) {
  var index = id.x + 2 * id.y + 4 * id.z
  io.b[index] = io.a[index] + 10
  io.a[index] = io.b[index] + id.local
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
gpuDispatch(slabShift, {workgroups: [1, 2, 2], groups: {Words: {a: words.as(u32s, 0, 8), b: words.as(u32s, 4, 8)}}, lanes: 4})
print(words)  // expect: u32s[11, 13, 13, 15, 24, 17, 17, 19, 18]

gpu compute(4) fn gatherFault(id: ComputeIn, io: Words) {
  io.a[id.x] = io.a[id.x] + 10
  io.b[id.x] = io.a[id.x == 2 ? 9 : id.x] + io.b[id.x == 0 ? 8 : id.x]
}
words = u32s([1, 2, 3, 4, 5])
try {
  gpuDispatch(gatherFault, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4})
} catch e { print(e.has("index 9 of a storage list of 4")) }  // expect: true
print(words)  // expect: u32s[11, 12, 13, 14, 5]

gpu fn gatherAt(io: Words, i: u32): u32 { return io.a[i] }
gpu compute(4) fn helperFault(id: ComputeIn, io: Words) {
  io.a[id.x] += 10
  io.b[id.x] = gatherAt(io, id.x == 2 ? 9 : id.x) + io.b[id.x == 0 ? 8 : id.x]
}
words = u32s([1, 2, 3, 4, 5])
try {
  gpuDispatch(helperFault, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4})
} catch e { print(e.has("index 9 of a storage list of 4") && e.has("in gpu fn gatherAt")) }  // expect: true
print(words)  // expect: u32s[11, 12, 13, 14, 5]

gpu compute(4) fn scatterFault(id: ComputeIn, io: Words) {
  io.b[id.x == 2 ? 9 : id.x] = io.a[id.x] + 10
  io.a[id.x] = io.b[id.x] * 2
}
words = u32s([1, 2, 3, 4, 5])
try {
  gpuDispatch(scatterFault, {workgroups: 1, groups: {Words: {a: words.as(u32s, 0, 4), b: words.as(u32s, 4, 4)}}, lanes: 4})
} catch e { print(e.has("index 9 of a storage list of 4")) }  // expect: true
print(words)  // expect: u32s[1, 11, 12, 4, 5]
