// Field reads checked as numbers with only arithmetic between them are checked at once (Passes::batchChecks): a
// NaN anywhere sends them one by one, so a real NaN goes on, and a field that isn't a number (or isn't set) fails
// where its own check was, with nothing after it done.
class V { fn init(x, y, z, m) { self.x = x self.y = y self.z = z self.m = m self.acc = 0 } }
fn step(a, b) {
  var dx = a.x - b.x
  var dy = a.y - b.y
  var dz = a.z - b.z
  var d = dx * dx + dy * dy + dz * dz
  a.acc = a.acc + d * b.m
  return d
}
var a = V(1, 2, 3, 1)
var b = V(0, 0, 0, 2)
var t = 0
for r in 0..300 { t += step(a, b) }
print("{t} {a.acc}")  // expect: 4200 8400
b.y = 0 / 0
var n = step(a, b)
print("{n != n} {a.acc != a.acc}")  // expect: true true
a.acc = 0
b.y = 0
b.z = "z"
try { step(a, b) } catch e { print(e) }  // expect: bad operands for '-': number and string
print(a.acc)  // expect: 0
b.z = 0
b.m = nil
try { step(a, b) } catch e { print(e) }  // expect: bad operands for '*': number and nil
print(a.acc)  // expect: 0
b.m = 2
a.x = [1]
try { step(a, b) } catch e { print(e) }  // expect: bad operands for '-': list and number
a.x = 1
class W { fn init() {} }
var w = W()
w.x = 1 w.y = 1 w.m = 1
try { step(a, w) } catch e { print("no z") }  // expect: no z
print("{step(a, b)} {a.acc}")  // expect: 14 28
