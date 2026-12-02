import "std/gpu"
var g = gpu.open({headless: true, width: 8, height: 8, parity: 2})
gpu fn twice(x: num, k: num): num { return x * k + 1 }
var xs = f32s(256)
for i in 0..256 { xs[i] = i * 0.731 }
for f in 0..4 { g.map(twice, xs, [2]) }
print(json(g.parityLog))
