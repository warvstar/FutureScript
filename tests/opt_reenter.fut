// wasm: a long loop goes on in the code compiled to be entered at its top (OSR), from tier 1 and then, every 64K
// times round, from that code or the optimized code itself (REENTER, so V8's optimized code of it is entered):
// numbers, strings, objects and a reassigned parameter carry over, and the collector runs meanwhile.
class P { fn init(x) { self.x = x } }
fn work(n, tag, k) {
  var xs = []
  var s = 0
  var name = "a"
  var p = P(1)
  for i in 0..n {
    s = s + i % 7
    if i % 1000 == 0 { xs.push("{tag}{i}") }
    if i % 50000 == 0 { name = name + "b"  p = P(i) }
    k = k + 1
  }
  var w = 0
  while w < 300000 { w = w + 1  if w % 100000 == 0 { xs.push(w) } }
  return "{s} {len(xs)} {xs[3]} {xs[len(xs) - 1]} {len(name)} {p.x} {k} {tag}"
}
print(work(400000, "t", 5)) // expect: 1199997 403 t3000 300000 9 350000 400005 t
print(work(400000, "u", 6)) // expect: 1199997 403 u3000 300000 9 350000 400006 u
print(work(400000, "v", 7)) // expect: 1199997 403 v3000 300000 9 350000 400007 v
