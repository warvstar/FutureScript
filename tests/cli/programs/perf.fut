class P { var x = 0  var y = 0 }
class Q { var v = 0 }
fn gone(n) {  // the optimizing tier makes no P
  var s = 0
  for i in 0..n { var p = P()  p.x = i  s += p.x }
  return s
}
fn kept(n) {  // each Q escapes into the list
  var out = []
  for i in 0..n { out.push(Q()) }
  return len(out)
}
fn mixed(xs) {  // strings and numbers through one +
  var s = 0
  for x in xs { s = s + x }
  return s
}
class A { var v = 1 }
fn get(o) { return o.v * 2 }
fn go(o, n) { var s = 0  for i in 0..n { s = get(o) } return s }
fn big(n) {
  var xs = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70]
  var t = 0
  for i in 0..n { t += xs[i % 70] }
  return t
}
var t = 0
for k in 0..3000 { t += gone(100) + kept(100) + big(100) }
var xs = []
for i in 0..1000 { xs.push(i % 2 == 0 ? i : "a") }
var m = ""
for k in 0..3000 { m = str(mixed(xs)) }
var a = A()
for k in 0..2000 { go(a, 10) }
a.v = vec2f(1, 2)
for k in 0..2000 { go(a, 10) }
print(t)
fn wrapped(n) {  // a list literal, made each time
  var out = []
  for i in 0..n { out.push([i]) }
  return len(out)
}
for k in 0..3000 { t += wrapped(100) }
