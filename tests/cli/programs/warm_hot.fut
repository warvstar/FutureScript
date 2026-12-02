fn step(a, b) { return a * 0.5 + b }
var s = 0
for i in 0..3000 { s = step(s, i) }
print(s > 0)
