fn small(x) { return x * 2 + 1 }
fn other(x) { return x + 1 }
fn work(n) {
  var s = 0
  for i in 0..n { s = s + small(i) % 7 + other(i) }
  return s
}
var t = 0
for k in 0..300 { t = t + work(1000) }
print(t)
