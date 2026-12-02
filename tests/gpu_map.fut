// Run the compiled map outside a test transaction and inspect its packed bytes.
gpu fn negate(x: f32): f32 { return -x }
var bits = u32s(68)
bits[0] = 0x3f800000
bits[64] = 0x7fa12345
bits[65] = 0x80000000
gpuMap(negate, bits.as(f32s), [], {threads: 1})
print([bits[0], bits[63], bits[64], bits[65]])  // expect: [3212836864, 2147483648, 4288750405, 0]

gpu fn mapWords(x: vec2f, mask: u32, rounds: u32): vec2f {
  var shifted = x
  for i in 0..rounds { shifted = vec2f(f32FromBits(f32Bits(shifted.y) ^ mask), shifted.x) }
  return shifted
}
bits = u32s(258)
bits[0] = 0x7fa12345
bits[1] = 0x80000000
bits[256] = 0x3f800000
bits[257] = 0xffc12345
gpuMap(mapWords, bits.as(f32s), [0x80000000, 1], {threads: 2})
print([bits[0], bits[1], bits[2], bits[3], bits[256], bits[257]])  // expect: [0, 2141266757, 2147483648, 0, 2143363909, 1065353216]

gpu fn pick(x: f32): f32 { return vec2f(3, 5)[u32(x)] }
var values = f32s(68)
values[65] = 2
try { gpuMap(pick, values, [], {threads: 1}) }
catch e { print(e.has("index 2 of a vector of 2")) }  // expect: true
print([values[0], values[63], values[64], values[65], values[66]])  // expect: [3, 3, 0, 2, 0]

gpu fn offset(x: vec2f, by: vec2f): vec2f { return x + by }
values = f32s(256)
gpuMap(offset, values, [vec2f(8, 9)], {threads: 2})
print([values[0], values[1], values[254], values[255]])  // expect: [8, 9, 8, 9]

gpu fn converge(x: f32, rounds: u32): f32 {
  var value = x
  for i in 0..rounds { value = value * 2.0 - 1.0 }
  return value
}
values = f32s(129)
values[0] = 1
values[128] = 3
gpuMap(converge, values, [3], {threads: 2})
print([values[0], values[63], values[64], values[127], values[128]])  // expect: [1, -7, -7, -7, 17]

gpu fn loopPick(x: f32): f32 {
  var value = x
  for i in 0..u32(2) { value = vec2f(0, 1)[u32(value)] }
  return value + 3
}
values = f32s(129)
values[65] = 2
try { gpuMap(loopPick, values, [], {threads: 1}) }
catch e { print(e.has("index 2 of a vector of 2")) }  // expect: true
print([values[0], values[63], values[64], values[65], values[128]])  // expect: [3, 3, 0, 2, 0]
