// What the translator emits knowing nothing: every differing operator is a std/js call.
import "js.fut" as js
fn kernel() {
  var h = 0
  var acc = 0
  for i in 0..20000000 {
    h = js.rem(h * 31 + i, 1000003)
    var m = js.rem(h, 7)
    if js.truthy(m) { acc += 1 }
    acc = js.xor(acc, js.bor(js.shl(h, 3), 0))
  }
  return acc
}
