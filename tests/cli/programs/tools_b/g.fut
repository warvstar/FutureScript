fn leaf(x) { return x % 7 + 1 }
fn mid(n) { var s = 0  for i in 0..n { s += leaf(i) } return s }
fn other(n) { var s = 0  for i in 0..n { s += i } return s }
for k in 0..10 { mid(100) other(500) frameMark() }
