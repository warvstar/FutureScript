type Io = {xs: storage<list<num>>, out: storage<list<num>>}
gpu var T: list<num> = [1, 2, 3, 4, 5, 6, 7, 8]
gpu compute(64) fn odd(c: ComputeIn, io: Io) {
  var x = io.xs[c.x]
  if c.x % 4 == 0 { x = x * 3 + T[c.x % 8] }
  io.out[c.x] = x
}
var io = {xs: f32s(4096), out: f32s(4096)}
for f in 0..3 {
  profileCount("hits", f * 10)
  profileCount("hits", 1)
  if f == 1 { gpuDispatch(odd, {workgroups: 64, groups: {Io: io}}) }
  frameMark()
}
print(io.out[4])
