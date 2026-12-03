fn heavy(n) { var s = 0  for i in 0..n { s += (i * 7) % 13 } return s }
fn side(n) { var s = 0  for i in 0..n { s += (i * 3) % 11 } return s }
var total = 0
for f in 0..30 {
  var t = spawn heavy(400000)
  total += side(100000)
  total += t.join()
  frameMark()
}
print(total)
