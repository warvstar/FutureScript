import "std/gpu"
gpu fn spin(x: num, k: num): num { return x * k }
var g = gpu.open({headless: true, width: 8, height: 8})
var kept = g.storage(f32s([1, 2, 3, 4]))
var shown = g.vertices(f32s(64))
for i in 0..3 {
  g.map(spin, kept, [2])
  shown.write(f32s(64))
}
print(kept.read(nil)[0])
