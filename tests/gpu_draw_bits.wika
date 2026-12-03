// Inspect float attachment bytes and storage effects outside a test transaction.
import "std/math"

type Clip = {position: vec4f}
type Hits = {values: storage<list<u32>>}

gpu vertex fn cover(v: VertexIn): Clip {
  var corners = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  return {position: vec4f(corners[v.index], 0, 1)}
}
gpu fragment fn paintBits(f: FragmentIn, hits: Hits): vec4f {
  var index = u32(f.coord.x) + 4 * u32(f.coord.y)
  hits.values[index] += 1
  if f.coord.x > 2.0 { discard }
  return vec4f(math.abs(f32FromBits(0xffa12345)), f32FromBits(0x80000000), 0.75, f32(u32(f.coord.x) + 1))
}

var counts = u32s(16)
var pic = gpuDraw({vertex: cover, fragment: paintBits, count: 3, width: 4, height: 4,
                   targets: ["rgba32float"], groups: {Hits: {values: counts}}, lanes: 4})
var bits = pic.colors[0].levels[0].as(u32s)
print([bits[0], bits[1], bits[2], bits[3], bits[7], bits[8], bits[11]])  // expect: [2141266757, 2147483648, 1061158912, 1065353216, 1073741824, 0, 1065353216]
print(counts)  // expect: u32s[1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1]

var first = {coord: vec4f(0.5, 0.5, 0, 1), front: true}
var last = {coord: vec4f(2.5, 0.5, 0, 1), front: true}
var hits = {values: u32s(16)}
var direct = paintBits(first, hits)
var quad = gpuQuad(paintBits, [[first, hits], [last, hits], [first, hits], [last, hits]])
print([f32Bits(direct.y), direct.z, f32Bits(quad[0].y), quad[1] == nil, hits.values[0], hits.values[2]])  // expect: [2147483648, 0.75, 2147483648, true, 3, 2]

gpu fragment fn pureBits(f: FragmentIn): vec4f {
  return vec4f(f32FromBits(0xffa12345), f32FromBits(0x80000000), f32(u32(f.coord.x)) + f32(u32(f.coord.y)), 1)
}
pic = gpuDraw({vertex: cover, fragment: pureBits, count: 3, width: 4, height: 4,
               targets: ["rgba32float"], lanes: 4})
bits = pic.colors[0].levels[0].as(u32s)
print([bits[0], bits[1], bits[2], bits[6], bits[18]])  // expect: [4288750405, 2147483648, 0, 1065353216, 1065353216]

type FlatClip = {position: vec4f, payload: flat<f32>}
gpu vertex fn giveFlat(v: VertexIn): FlatClip {
  var corners = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  return {position: vec4f(corners[v.index], 0, 1), payload: f32FromBits(0x7fa43210)}
}
gpu fragment fn passFlat(f: FragmentIn, v: FlatClip): vec4f {
  var channels = vec4f(v.payload, -0.0, f.coord.xy)
  if f.coord.x > 3.0 { discard }
  if f.coord.x > 1.0 { channels = channels.yxwz }
  return vec4f(channels[u32(f.coord.y) % 2], channels.y, channels.zw)
}
pic = gpuDraw({vertex: giveFlat, fragment: passFlat, count: 3, width: 4, height: 4,
               targets: ["rgba32float"], lanes: 4})
bits = pic.colors[0].levels[0].as(u32s)
print([bits[0], bits[1], bits[4], bits[5], bits[16], bits[17], bits[2], bits[7], bits[12]])  // expect: [2141467152, 2147483648, 2147483648, 2141467152, 2147483648, 2147483648, 1056964608, 1069547520, 0]

var varying = {position: vec4f(0), payload: 0.25}
var color = passFlat(first, varying)
var colors = gpuQuad(passFlat, [[first, varying], [last, varying], [first, varying], [last, varying]])
print([color.x, f32Bits(color.y), f32Bits(colors[1].x), colors[1].y])  // expect: [0.25, 2147483648, 2147483648, 0.25]

gpu fragment fn fraction(f: FragmentIn): vec4f {
  var p = f.coord.xy - vec2f(0.75)
  return vec4f(math.fract(p.x), math.fract(p), math.fract(f.coord.y - 0.5))
}
pic = gpuDraw({vertex: cover, fragment: fraction, count: 3, width: 4, height: 4,
               targets: ["rgba32float"], lanes: 4})
bits = pic.colors[0].levels[0].as(u32s)
print([bits[0], bits[1], bits[2], bits[3], bits[4], bits[5]])  // expect: [1061158912, 1061158912, 1061158912, 0, 1061158912, 1061158912]
