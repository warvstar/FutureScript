import "std/math"
var scale = 3
gpu fn shade(x: num): num { return math.sin(x) * 0.5 }
gpu fn tint(x: num, k: num): num { return x * k }
fn add(a, b) { return a + b }
fn lerp(a, b, t) { return a + (b - a) * t }
fn wave(x) { return shade(x) + add(x, 1) }
fn greet(name) { print("hi {name}") return 1 }
fn fact(n) { if n <= 1 { return 1 } return n * fact(n - 1) }
fn scaled(x) { return x * scale }
for i in 0..3000 { var y = add(i, 2) }
frameMark()
print(lerp(0, 1, 0.5))
