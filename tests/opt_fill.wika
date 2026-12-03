// A loop that only pushes one value onto a list pushes them all at once (Passes::fillLoops, H_FILL): bytes or values,
// onto a list holding either, from any start (none when it is past the end), and what it leaves the counter at.
fn nums(xs, a, n, v) { for i in a..n { xs.push(v) } return xs }
fn upto(xs, n) { var i = 0 while i < n { xs.push(false) i += 1 } return i * 1000 + len(xs) }
fn cnt(xs, v) { var c = 0 for x in xs { if x == v { c += 1 } } return c }
var h = 0
for r in 0..300 {
  h += len(nums([], 0, r, true)) + cnt(nums([1, 2], 3, r, false), false) + len(nums(["a"], r % 5, 4, "b"))
  h += cnt(nums([true], -2, r % 9, 2.5), 2.5) + upto([], r % 13) + upto([1], r % 4)
}
print(h)  // expect: 2338041
print(nums([], 0, 5, true))  // expect: [true, true, true, true, true]
print(nums([1], 0, 3, false))  // expect: [1, false, false, false]
print(nums(["a"], 2, 4, "b"))  // expect: ["a", "b", "b"]
print(nums([], 5, 3, 1))  // expect: []
print(nums([], -3, 2, nil))  // expect: [nil, nil, nil, nil, nil]
print(nums([], 0, 2.5, 7))  // expect: [7, 7, 7]
print(upto([true], 6))  // expect: 6007
var big = nums([], 0, 1000000, true)
big[999999] = false
print("{len(big)} {cnt(big, true)} {len(nums(big, 0, 3, 9))} {big[1000001]}")  // expect: 1000000 999999 1000003 9
try { print(nums({}, 0, 3, 1)) } catch e { print(e) }  // expect: map has no key 'push' to call
