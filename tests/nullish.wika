// a ?? b: a unless it is nil. Unlike ||, false, 0 and "" are kept. Same precedence as ||; b runs only when needed.
var m = {zero: 0, no: false, empty: "", none: nil}
print(m.zero ?? 5) // expect: 0
print(m.no ?? 5) // expect: false
print("[{m.empty ?? 5}]") // expect: []
print(m.none ?? 5) // expect: 5
print(m.missing ?? "default") // expect: default
print(nil ?? nil ?? 3) // expect: 3
print(nil || false ?? 7) // expect: false
var ran = 0
fn side() { ran += 1 return 9 }
print(1 ?? side(), ran) // expect: 1 0
print(nil ?? side(), ran) // expect: 9 1
var n = nil
if n ?? true { print("cond") } // expect: cond
if !(false ?? true) { print("negated") } // expect: negated
print(nil?.x ?? "chain") // expect: chain
// hot: tier 1, then the optimizing tier, number and non-number results through the same site
fn pick(x) { return (x ?? 0) + 1 }
var s = 0
for i in 0..200000 { s += pick(i % 3 == 0 ? nil : i) }
print(s) // expect: 13333466667
var t = 0
for i in 0..200000 { t += m.none ?? 2 }
print(t) // expect: 400000
