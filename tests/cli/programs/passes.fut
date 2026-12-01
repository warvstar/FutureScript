var scores = []
fn roll() { return floor(random() * 100) }
fn sim(n) {
  var s = 0
  for i in 0..n { s += roll() % 7 }
  return s
}
for f in 0..4 {
  scores.push(sim(100000))
  frameMark()
}
print(len(scores))
