import "std/math"

type Words = {a: storage<list<u32>>, b: storage<list<u32>>}
gpu fn readAt(io: Words, i: u32): u32 { return io.a[i] }

gpu compute(4) fn profiledShift(id: ComputeIn, io: Words, seed: immediate<u32>) {
  var old = readAt(io, id.x)
  if (id.x & 1) == 0 {
    io.b[id.x] = old + (seed * 3)
  } else {
    io.b[id.x] = old * 2
  }
  for i in 0..(id.x % 3) {
    if i == 1 && (id.x & 1) == 0 { continue }
    io.b[id.x] += i
  }
  var done: u32 = 0
  while done < (id.x & 1) {
    done += 1
    if id.x == 3 { break }
    io.b[id.x] += 1
  }
  io.a[id.x] = io.b[id.x] + old
}

fn profileOnce() {
  var words = u32s(13)
  for i in 0..13 { words[i] = i + 1 }
  var views = {a: words.as(u32s, 0, 12), b: words.as(u32s, 4, 12)}
  return gpuDispatch(profiledShift, {workgroups: 3, groups: {Words: views}, lanes: 5, immediates: 3, profile: true})
}

var reference
atomic { reference = profileOnce() }
var compiled = profileOnce()
print(json(compiled) == json(reference))  // expect: true

type Floats = {a: storage<list<f32>>, b: storage<list<f32>>}
gpu compute(4) fn profiledBits(id: ComputeIn, io: Floats) {
  var old = io.a[id.x]
  io.b[id.x] = math.mix(math.abs(old), old, 0.25) * 2.0
  if f32Bits(old) != 0 { io.a[id.x] = f32FromBits(f32Bits(io.b[id.x])) }
}
fn profileFloats() {
  var words = u32s([0x7fa12345, 0xffc12345, 0, 0, 0x40000000])
  var views = {a: words.as(f32s, 0, 4), b: words.as(f32s, 4, 4)}
  return gpuDispatch(profiledBits, {workgroups: 1, groups: {Floats: views}, lanes: 4, profile: true})
}

atomic { reference = profileFloats() }
compiled = profileFloats()
print(json(compiled) == json(reference))  // expect: true
