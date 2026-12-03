class P { var x = 0 }
fn keep(n) {
  var out = []
  for i in 0..n { out.push(P()) }
  return out
}
fn churn(n) {
  var s = 0
  for i in 0..n {
    var t = [i, i + 1]
    s += t[0]
  }
  return s
}
fn both(n) {
  var a = keep(n)
  var f = fn(x) { return x + n }
  return [a, f]
}
var kept = keep(100000)
print(churn(400000))
var b = both(3)
