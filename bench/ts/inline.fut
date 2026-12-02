// Stand-in for compiler intrinsics: the helpers' number fast paths written in place.
import "js.fut" as js
fn kernel() {
  var h = 0
  var acc = 0
  for i in 0..20000000 {
    var r = h * 31 + i
    h = r % 1000003
    if h != 0 && r < 0 { h -= 1000003 }
    var m = h % 7
    if m != 0 && h < 0 { m -= 7 }
    if m != 0 && m == m { acc += 1 }
    var s = h << 3
    if s > 2147483647 || s < -2147483648 { s = js.asInt32(s) }
    acc = acc ^ s
  }
  return acc
}
