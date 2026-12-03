// A list that has only ever held true and false, pushed onto it from empty, keeps a byte each (List::bits): it reads,
// writes, grows and shrinks as any list, in every tier, and becomes a list of values when anything else goes in.
fn bools(n) { var xs = [] for i in 0..n { xs.push(i % 3 == 0) } return xs }
fn count(xs) { var c = 0 for i in 0..len(xs) { if xs[i] { c += 1 } } return c }
fn strike(xs, step) { var j = 0 while j < len(xs) { xs[j] = false j += step } return xs }
fn flip(xs) { for i in 0..len(xs) { xs[i] = !xs[i] } return xs }
fn total(xs) { var s = 0 for x in xs { if x { s += 1 } } return s }

var a = bools(10)
print(a)  // expect: [true, false, false, true, false, false, true, false, false, true]
print("{len(a)} {a[0]} {a[1]} {a.pop()} {len(a)}")  // expect: 10 true false true 9
a[1] = true
print("{count(a)} {total(a)} {str(a[1])}")  // expect: 4 4 true
try { print(a[9]) } catch e { print("range") }  // expect: range
a[2] = 5  // a value that isn't true or false: values from now on
a.push(false)
print("{a} {len(a)}")  // expect: [true, true, 5, true, false, false, true, false, false, false] 10

// hot: the optimizing tier's ways in, bytes and values at the same sites
var hot = 0
for r in 0..300 {
  var b = bools(500)
  var n = [] for i in 0..500 { n.push(i) }
  hot += count(b) + count(n) + total(strike(b, 7)) + total(flip(b))
}
print(hot)  // expect: 350100
var big = bools(200000)
print("{count(big)} {count(strike(big, 2))} {count(flip(big))}")  // expect: 66667 33333 166667
var mixed = bools(6)
mixed.push(nil)
print("{mixed} {count(mixed)}")  // expect: [true, false, false, true, false, false, nil] 2

// a store that isn't a constant: checked to be true or false
fn copyInto(dst, src) { for i in 0..len(src) { dst[i] = src[i] } return dst }
for r in 0..300 { copyInto(bools(50), bools(50)) }
print(copyInto(bools(4), [1, 2, true, nil]))  // expect: [1, 2, true, nil]

// an atomic block's changes roll back; freezing and other isolates see values
var t = bools(4)
try {
  atomic {
    t[1] = true
    t.push(true)
    throw "no"
  }
} catch e { print("{e} {t}") }  // expect: no [true, false, false, true]
t.push(true)
var f = freeze(t)
print("{f} {len(f)}")  // expect: [true, false, false, true, true] 5
fn spawned() { return bools(5) }
var th = spawn spawned()
print(th.join())  // expect: [true, false, false, true, false]
var typed: list<bool> = []
typed.push(true)
typed.push(false)
print(typed)  // expect: [true, false]
