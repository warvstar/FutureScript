fn shape(k) {
  var xs = f32s(64)
  for i in 0..64 { xs[i] = (k * i) % 17 }
  var s = 0
  for i in 0..2000 { s += (k * i) % 7 }
  return {k: k, xs: xs, parts: [s, "p{k}", nil, true, {deep: [1.5, false]}]}
}
var total = 0
for f in 0..10 {
  for k in 0..50 { var r = shape(k)  total += r.xs[3] + r.parts[0] + len(r.parts[1]) + (r.parts[3] ? 1 : 0) + r.parts[4].deep[0] }
  frameMark()
}
print(total)
