// An error inside code the optimizing tier inlined reports each inlined call as its own frame, as if it had been called.
fn inner(x) { if x > 1500 { throw "deep {x}" } return x }
fn middle(x) { return inner(x) + 1 }
fn outer(x) { return middle(x) * 2 }
var s = 0
for i in 0..2000 { s += outer(i) }
