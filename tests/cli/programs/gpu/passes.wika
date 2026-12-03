import "std/gpu"
var g = gpu.open({headless: true, width: 64, height: 64})
gpu fn twice(x: num): num { var s = x  for i in 0..200 { s = s * 1.0001 + 0.5 } return s }
var xs = f32s(1 << 16)
for f in 0..20 { g.map(twice, xs, [])  frameMark() }
print(xs[3])
