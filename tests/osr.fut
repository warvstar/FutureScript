// OSR (on-stack replacement): each function is called once and loops long enough for the sampler to move its
// running frame into optimized code (fut -v shows which), which must give the same answers.
fn sums(n) {  // loop-carried numbers in d-registers, a parameter and pre-loop locals used after the loop
  var s = 0.0
  var sign = 1.0
  var label = "leibniz"
  for i in 0..n {
    s += sign / (2 * i + 1)
    sign = -sign
  }
  return label + " " + str(s * 4 > 3.14) + " " + str(n)
}
print(sums(30000000)) // expect: leibniz true 30000000
fn many(n) {  // more locals than homes: some live in frame slots
  var a = 1 var b = 2 var c = 3 var d = 4 var e = 5 var f = 6 var g = 7 var h = 8 var k = 9 var m = 10
  var x0 = 0.5 var x1 = 1.5 var x2 = 2.5 var x3 = 3.5 var x4 = 4.5 var x5 = 5.5 var x6 = 6.5 var x7 = 7.5 var x8 = 8.5 var x9 = 9.5
  var t = 0
  var i = 0
  while i < n {
    t += a + b + c + d + e + f + g + h + k + m + x0 + x1 + x2 + x3 + x4 + x5 + x6 + x7 + x8 + x9
    a = b b = c c = d d = e e = f f = g g = h h = k k = m m = a
    i += 1
  }
  return t
}
print(many(5000000)) // expect: 549999985
fn nested(n) {  // OSR into the inner loop; the outer one goes on in the optimized code
  var total = 0
  for i in 0..n {
    var j = 0
    while j < 100000 { total += j % 7 j += 1 }
  }
  return total
}
print(nested(100)) // expect: 29999500
fn turns(n) {  // a value speculated to be a number stops being one after the frame moved
  var v = 0
  for i in 0..n {
    if i == n - 10 { v = "s" }
    v = v + 1
  }
  return v
}
print(turns(20000000)) // expect: s1111111111
fn walk(xs, reps) {  // for-in: the list, its index and the element in homes
  var t = 0
  for r in 0..reps { for x in xs { t += x } }
  return t
}
var xs = []
for i in 0..1000 { xs.push(i) }
print(walk(xs, 30000)) // expect: 14985000000
class Acc {
  var n = 0
  fn run(k) {
    var i = 0
    while i < k { self.n += i % 3 i += 1 }
    return self.n
  }
}
print(Acc().run(10000000)) // expect: 9999999
fn sums2(n) {
  var s = 0.0
  for i in 0..n { s += i % 3 }
  return s
}
fn caller() {  // the caller's registers come back as they were when the callee returns from optimized code
  var p = 11
  var q = 22.5
  var r = "keep"
  var out = str(sums2(20000000))
  return out + " " + str(p) + " " + str(q) + " " + r
}
print(caller()) // expect: 19999999 11 22.5 keep
fn swaps(n, rounds) {  // two lists that swap each time round the outer loop, after a call: OSR at an inner loop keeps both
  var keys = u32s(n)
  for i in 0..n { keys[i] = i % 251 }
  var a = u32s(n)
  var b = u32s(n)
  for r in 0..rounds {
    var at = u32s(256)
    for i in 0..n { at[keys[i]] += 1 }
    for i in 0..n { b[i] = a[i] + 1 }
    var t = a
    a = b
    b = t
  }
  return a[0] + a[n - 1]
}
print(swaps(20000, 300)) // expect: 600
fn phases(n, d) {  // the inner call's OSR compile has a way into the second loop too, which the outer frame then takes
  var a = 0
  var m = d > 0 ? 1 : n
  for i in 0..m {
    if d > 0 { a += phases(n, d - 1) % 7 }
    a = (a + i * 3) % 1000003
  }
  var b = 0.5
  var j = 0
  while j < n { b = (b * 1.0000001 + j % 5) % 1000003  j += 1 }
  return a + floor(b)
}
print(phases(20000000, 1)) // expect: 991552
