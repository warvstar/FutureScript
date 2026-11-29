// name: for / name: while labels a loop; break name and continue name leave or continue it from a loop inside.
var found = nil
outer: for i in 0..5 {
  for j in 0..5 {
    if i * j == 6 { found = [i, j] break outer }
  }
}
print(found) // expect: [2, 3]
var pairs = []
rows: for i in 0..4 {
  var j = 0
  while j < 4 {
    j += 1
    if j > i { continue rows }
    if (i + j) % 2 == 1 { continue }
    pairs.push("{i}{j}")
  }
}
print(pairs.join(" ")) // expect: 11 22 31 33
var n = 0
loop: while true {
  for x in [1, 2, 3] {
    n += x
    if n > 20 { break loop }
  }
}
print(n) // expect: 21
// an unlabeled break still leaves the innermost loop; a label is just a name elsewhere
var hits = 0
for i in 0..3 { for j in 0..3 { if j == 1 { break } hits += 1 } }
print(hits) // expect: 3
// leaving a try and an atomic block on the way out
var tries = 0
again: for i in 0..3 {
  try {
    for k in 0..3 { if k == 1 { continue again } tries += 1 }
  } catch e { print("no") }
}
print(tries) // expect: 3
var box = {v: 0}
out: for i in 0..3 {
  atomic { box.v += 1 if i == 1 { break out } }
}
print(box.v) // expect: 2
// hot: the optimizing tier and OSR take the same exits
fn search(n) {
  var c = 0
  outer: for i in 0..n {
    for j in 0..n {
      if j > i { continue outer }
      if i + j > n { break outer }
      c += 1
    }
  }
  return c
}
var t = 0
for r in 0..300 { t += search(60) }
print(t) // expect: 157800
