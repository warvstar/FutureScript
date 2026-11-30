fn main() {
  var best = 1000000000
  var first = 0
  for r in 0..5 {
    var t = clock()
    var c = kernel()
    var ms = (clock() - t) * 1000
    if r == 0 { first = ms print("check {c}") }
    if ms < best { best = ms }
  }
  print("first {first:.1}  best {best:.1}")
}
