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

words = u32s(65)
for i in 0..65 { words[i] = i + 1 }
gpuDispatch(branch, {workgroups: 16, groups: {Words: {a: words.as(u32s, 0, 64), b: words.as(u32s, 4, 64)}}, threads: 1, lanes: 64})
print([words[0], words[31], words[63], words[64]])  // expect: [24, 156, 252, 93]

gpu compute(4) fn loop(id: ComputeIn, io: Words) {
  for i in 0..(id.x % 3 + 1) {
    if i == 0 && id.x == 2 { continue }
    io.b[id.x] = io.a[id.x] + i + 10
    if id.x == 1 { break }
    if id.x == 3 { return }
    io.a[id.x] = io.b[id.x] * 2
  }
  var once: u32 = 0
  while once < (id.x & 1) {
    once += 1
    io.a[id.x] = io.b[id.x] + 1
  }
}
words = u32s([1, 2, 3, 4, 5, 6, 7, 8, 9])
gpuDispatch(loop, {workgroups: 2, groups: {Words: {a: words.as(u32s, 0, 8), b: words.as(u32s, 4, 8)}}, threads: 1, lanes: 4})
print(words)  // expect: u32s[22, 117, 116, 58, 118, 99, 98, 48, 47]
