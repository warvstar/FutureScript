var pos = 0.1
var vel = 1.0
fn step(p, v, dt) { return p + v * dt }
fn bounce(p) { return p > 10 ? 20 - p : p }
for f in 0..20 {
  for i in 0..100 { pos = bounce(step(pos, vel + random() * 0.001, 0.0137)) }
  frameMark()
}
print(pos)
