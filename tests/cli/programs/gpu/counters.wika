import "std/gpu"
var g = gpu.open({headless: true, width: 8, height: 8, place: "gpu"})  // (its GPU traffic: no map moved to the CPU)
gpu fn twice(x: num, k: num): num { return x * k }
var xs = f32s(1000)
for f in 0..3 {
  g.map(twice, xs, [2])
  frameMark()
}
