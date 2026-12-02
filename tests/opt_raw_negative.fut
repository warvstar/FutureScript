// Loop counters kept as raw integers (Passes::intIndices) that start below zero: wasm emits a raw constant like -1
// as its bits, not as a boxed object it looks like (its pointer tag bits are set), and never roots it.
fn around(m: list, n: num): num {
  var s = 0
  for r in 0..n { for c in 0..n { for dr in -1..2 { if r + dr < 0 { continue }
    for dc in -1..2 { if c + dc < 0 { continue } s += m[0] + dr * 3 + dc } } } }
  return s
}
var m = [1]
var t = 0
var seen = []
for k in 0..8 { seen.push("k {k}") t += around(m, 33) }  // (strings made between calls)
print("{t} {len(seen)}")  // expect: 79968 8
fn down(n) { var s = 0 for i in -n..n { s += i * i } return s }
var u = 0
for k in 0..200 { u += down(k) }
print(u)  // expect: 264013300
