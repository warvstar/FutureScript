// Run the compiled map outside a test transaction and inspect its packed bytes.
gpu fn negate(x: f32): f32 { return -x }
var bits = u32s(68)
bits[0] = 0x3f800000
bits[64] = 0x7fa12345
bits[65] = 0x80000000
gpuMap(negate, bits.as(f32s), [], {threads: 1})
print([bits[0], bits[63], bits[64], bits[65]])  // expect: [3212836864, 2147483648, 4288750405, 0]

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
