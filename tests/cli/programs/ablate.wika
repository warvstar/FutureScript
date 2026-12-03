var count = 0
fn heavy(x) { var s = 0  for i in 0..3000 { s += (x * i) % 13 } return s }
fn bump(x) { count += 1  return x + 1 }
var total = 0
for f in 0..20 {
  for k in 0..200 { total += heavy(k) + bump(k) }
  frameMark()
}
print(total + count)
