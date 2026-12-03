class P {
  var x = 0
  fn bump() { self.x += 1; return [self.x] }
}
fn sq(x) { return x * x }
fn sum(n) {
  var s = 0
  for i in 0..n { s += sq(i) }
  return s
}
fn deep(n) {
  if n == 0 { throw "x" }
  return deep(n - 1)
}
fn catcher() {
  var got = []
  for i in 0..4 {
    try { deep(3) } catch e { got.push([i]) }
  }
  return got
}
fn apply(xs, f) {
  var out = 0
  for x in xs { out += f(x) }
  return out
}
fn score(j) {
  var s = 0
  for i in 0..100 { s += i % (j + 1) }
  return [s]
}
fn crunch(jobs, results) ! chan {
  for job in jobs { results.send(score(job)[0]) }
}
fn main() {
  var jobs = channel(8)
  var results = channel(8)
  var ws = []
  for i in 0..3 { ws.push(spawn crunch(jobs, results)) }
  for j in 0..12 { jobs.send(j) }
  jobs.close()
  var total = 0
  for i in 0..12 { total += results.recv() }
  for w in ws { w.join() }
  print(total)
}
var p = P()
for i in 0..5 { p.bump() }
print(sum(10), len(catcher()), apply([1, 2, 3], fn(x) { return x + 1 }))
