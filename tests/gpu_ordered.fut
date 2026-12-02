// Run outside a test transaction so this exercises the compiled dispatch.
type Words = {a: storage<list<u32>>, b: storage<list<u32>>}
gpu compute(4) fn shift(id: ComputeIn, io: Words) {
  io.b[id.x] = io.a[id.x] + 10
  io.a[id.x] = io.b[id.x] * 2
}

fn dispatch(words, lanes, length) {
  var views = {a: words.as(u32s, 0, 8), b: words.as(u32s, 4, length)}
  gpuDispatch(shift, {workgroups: 2, groups: {Words: views}, threads: 1, lanes: lanes})
}

var words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
dispatch(words, 4, 8)
print(words)  // expect: u32s[22, 24, 26, 28, 48, 32, 34, 36, 18]
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
dispatch(words, 8, 8)
print(words)  // expect: u32s[22, 24, 26, 28, 30, 32, 34, 36, 18]

// The second batch writes two lanes before hitting the short view.
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
try { dispatch(words, 4, 6) }
catch e { print(e.has("index 6 of a storage list of 6")) }  // expect: true
print(words)  // expect: u32s[22, 24, 26, 28, 14, 24, 16, 8, 9]

gpu compute(4) fn branch(id: ComputeIn, io: Words) {
  var seed = io.a[id.x]
  if (id.x & 1) == 0 {
    io.b[id.x] = seed + 10
    seed += 1
  } else if io.a[id.x] > seed {
    io.b[id.x] = io.a[id.x] + 20
    seed += 2
  }
  io.a[id.x] = io.b[id.x] * 2 + seed
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
gpuDispatch(branch, {workgroups: 2, groups: {Words: {a: words.as(u32s, 0, 8), b: words.as(u32s, 4, 8)}}, threads: 1, lanes: 4})
print(words)  // expect: u32s[24, 66, 30, 72, 120, 134, 42, 84, 37]
