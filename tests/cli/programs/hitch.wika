fn work(n) { var s = 0  for i in 0..n { s += i % 7 } return s }
var keep = []
for f in 0..30 {
  work(20000)
  if f == 20 { for i in 0..300000 { keep.push([i, i + 1]) } keep = [] }
  frameMark()
}
var c = channel(2)
fn feed(c) { for i in 0..5 { c.send([1, 2, 3]) } }
var t = spawn feed(c)
for i in 0..5 { c.recv() }
t.join()
