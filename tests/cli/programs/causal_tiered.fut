fn work(n) { var s = 0  for i in 0..n { s += (i * 7) % 13 } return s }
fn step(k) { return work(200) + k }
var total = 0
for f in 0..40 {
  for k in 0..300 { total += step(k) }
  frameMark()
}
print(total)
