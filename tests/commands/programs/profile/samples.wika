fn spin(n) {
  var s = 0
  for i in 0..n { s += i % 7 }
  return s
}
fn work(k, n) {
  var t = 0
  for i in 0..k { t += spin(n) }
  return t
}
fn main() { print(work(40, 2000000) > 0) }
