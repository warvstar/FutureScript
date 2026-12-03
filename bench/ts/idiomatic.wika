// What the translator emits when it proves h >= 0, m numeric, and values stay in int32.
fn kernel() {
  var h = 0
  var acc = 0
  for i in 0..20000000 {
    h = (h * 31 + i) % 1000003
    var m = h % 7
    if m != 0 { acc += 1 }
    acc = acc ^ (h << 3)
  }
  return acc
}
