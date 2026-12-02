// std/gpu on a real GPU, headless: compute, a draw read back as pixels, layouts, and errors that name what is wrong.
import "./gpu.fut" as gpu

fn err(f) { try { f() } catch e { return "{e}" } return "" }
var g = gpu.open({headless: true, width: 64, height: 64})

var DOUBLE = "
@group(0) @binding(0) var<storage, read_write> xs: array<f32>;
@compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id: vec3u) \{
  if (id.x < arrayLength(&xs)) \{ xs[id.x] = xs[id.x] * 2.0; }
}"

test "compute: a shader doubles every number" {
  var xs = f32s(1000)
  for i in 0..1000 { xs[i] = i }
  var buf = g.storage(xs)
  var p = g.compute({shader: DOUBLE, bind: [buf]})
  g.run(p, 1000)
  var out = buf.read(nil)
  expect out.len() == 1000
  expect out[0] == 0 && out[1] == 2 && out[999] == 1998
  buf.free()
}

var SOLID = "
struct U \{ color: vec4f }
@group(0) @binding(0) var<uniform> u: U;
@vertex fn vs(@location(0) pos: vec2f) -> @builtin(position) vec4f \{ return vec4f(pos, 0.0, 1.0); }
@fragment fn fs() -> @location(0) vec4f \{ return u.color; }"

test "render: a triangle in a uniform's color, read back as pixels" {
  var V = gpu.layout({pos: "vec2f"})
  var U = gpu.layout({color: "vec4f"})
  var u = g.uniform(U)
  u.set({color: [0, 1, 0, 1]})
  var p = g.render({shader: SOLID, layout: V, bind: [u]})
  var verts = g.vertices(V.pack([{pos: [-1, -1]}, {pos: [1, -1]}, {pos: [-1, 1]}], false))  // the lower-left half
  g.frame(0xff0000).draw(p, verts, 3)
  var px = g.pixels()
  expect px.len() == 64 * 64 * 4
  var at = fn(x, y) { var i = (y * 64 + x) * 4 return [px[i], px[i + 1], px[i + 2], px[i + 3]] }
  expect at(2, 61) == [0, 255, 0, 255]   // inside: the uniform's green
  expect at(61, 2) == [255, 0, 0, 255]   // outside: the frame's red
}

var AT_Z = "
struct U \{ color: vec4f }
@group(0) @binding(0) var<uniform> u: U;
@vertex fn vs(@location(0) pos: vec3f) -> @builtin(position) vec4f \{ return vec4f(pos, 1.0); }
@fragment fn fs() -> @location(0) vec4f \{ return u.color; }"

test "depth: with depth: true, a nearer triangle drawn first stays in front" {
  var V = gpu.layout({pos: "vec3f"})
  var U = gpu.layout({color: "vec4f"})
  var near = g.uniform(U)
  near.set({color: [0, 1, 0, 1]})
  var far = g.uniform(U)
  far.set({color: [0, 0, 1, 1]})
  var tri = fn(z) { return g.vertices(V.pack([{pos: [-1, -1, z]}, {pos: [3, -1, z]}, {pos: [-1, 3, z]}], false)) }
  var a = g.render({shader: AT_Z, layout: V, bind: [near], depth: true})
  var b = g.render({shader: AT_Z, layout: V, bind: [far], depth: true})
  g.frame(0).draw(a, tri(0.2), 3).draw(b, tri(0.8), 3)
  var px = g.pixels()
  expect [px[0], px[1], px[2]] == [0, 255, 0]       // the near one, though drawn first
  var c = g.render({shader: AT_Z, layout: V, bind: [far]})  // without depth: the last draw wins, as before
  g.frame(0).draw(a, tri(0.2), 3).draw(c, tri(0.8), 3)
  px = g.pixels()
  expect [px[0], px[1], px[2]] == [0, 0, 255]
}

test "layouts: vertices packed tight, structs aligned as WGSL lays them out" {
  var L = gpu.layout({pos: "vec2f", color: "vec3f", w: "f32"})
  expect L.stride == 6 && L.size == 8 && L.attrs == "float32x2 float32x3 float32"
  expect L.structAt == [0, 4, 7]  // a vec3f starts on 4 floats, and the f32 after it fills its fourth
  expect L.pack([{pos: [1, 2], color: [3, 4, 5], w: 6}], false) == f32s([1, 2, 3, 4, 5, 6])
  expect L.pack([{pos: [1, 2], color: [3, 4, 5], w: 6}], true) == f32s([1, 2, 0, 0, 3, 4, 5, 6])
  expect gpu.layout({a: "f32", b: "vec4f"}).size == 8
  expect err(fn() { L.pack([{pos: [1], color: [3, 4, 5], w: 6}], false) }).has("[0].pos must be a list of 2 numbers (vec2f)")
  expect err(fn() { gpu.layout({p: "vec9"}) }).has("field 'p' is vec9")
}

test "errors name the problem instead of crashing" {
  expect err(fn() { g.shader("fn oops( \{") }).has("gpu shader:")
  var buf = g.storage(f32s(4))
  expect err(fn() { g.compute({shader: DOUBLE, entry: "nope"}) }).has("gpu compute pipeline")
  expect err(fn() { buf.write(f32s(5)) }).has("writing 20 bytes into a buffer of 16")
}

// gpu fns: the same function on the CPU and, through map and paint, on the GPU
import "std/math" as math
import "std/rays" as rays
import "std/mesh" as mesh
import "std/lists" as lists
gpu fn scale(x: f32, k: f32, add: f32): f32 { return x * k + add }
gpu fn spin(v: vec2f, a: f32): vec2f {
  var c = math.cos(a)
  var s = math.sin(a)
  return vec2f(v.x * c - v.y * s, v.x * s + v.y * c)
}
gpu fn collatz(x: f32): f32 {  // loops, ifs and % on the GPU
  var n = x
  var steps = 0
  while n != 1 {
    if n % 2 == 0 { n = n / 2 } else { n = 3 * n + 1 }
    steps += 1
  }
  return steps
}
gpu fn bands(uv: vec2f, color: vec3f, rows: f32): vec4f {
  var row = floor(uv.y * rows)
  return row % 2 == 0 ? vec4f(color.x, color.y, color.z, 1) : vec4f(0, 0, 0, 1)
}

gpu var STEPS: list<u32> = [0x10, 0x3f, 0xff]
gpu fn ink(i: u32): u32 { return i }
gpu fn byRow(x: f32, row: u32): f32 { return x + f32(row) }
gpu fn bits(x: f32, row: f32): f32 {  // u32s, bitwise operators and a table on the GPU
  var u: u32 = x
  return ((u << 2) ^ STEPS[row]) & 0xff
}

type Spin = {p: vec3f, w: f32}
gpu fn spun(v: vec4f, a: f32): vec4f {  // a matrix, a struct and v.z += on the GPU
  var c = math.cos(a)
  var s = math.sin(a)
  var m = mat3x3f(vec3f(c, s, 0), vec3f(-s, c, 0), vec3f(0, 0, 1))
  var q: Spin = {p: m * v.xyz, w: v.w}
  q = {p: q.p * m * m, w: q.w + 1}
  var r = q.p
  r.z += q.w
  return vec4f(r.x, r.y, r.z, q.w)
}

gpu fn sorted(x: f32): f32 {  // match (a switch), vector shorthands, unpack4x8unorm, mix and smoothstep on the GPU
  var k: u32 = x
  var r = vec2f(0)
  match k {
    0 { r = vec2f(1, 0) }
    1, 2 { r = vec2f(math.mix(2, 4, x / 4), 1) }
    5..9 { r = unpack4x8unorm(k * 0x10203).xy * 8 }
    else { r = vec2f(math.smoothstep(0, 20, x), -1) }
  }
  return vec3f(r, 1).x + r.y
}

gpu var OFFS: list<i32> = [-3, 4]
gpu fn ints(x: f32): f32 {  // i32s: floored %, >> keeping the sign, i32 abs/min/clamp/sign, & |, match and a table
  var k: i32 = x - 8
  var a = k % 3
  var b = (k * -7) >> 1
  var c = math.abs(k) + math.min(k, -2) + math.clamp(k, -3, 3) + math.sign(k)
  var d = (k & 5) | 2
  var e = 0
  match k {
    -8, -7 { e = 1 }
    0 { e = 2 }
    else { e = 3 }
  }
  return f32(a + b * 10 + c * 100 + d * 1000 + OFFS[1] * k) + e * 10000
}

gpu fn sieve(x: f32): f32 {  // local lists: of zeros, of numbers and of structs, read and set by index
  var hits = i32s(8)
  var steps: list<Spin> = [{p: vec3f(1, 0, 0), w: 2}, {p: vec3f(0, 1, 0), w: -1}]
  var k: u32 = x
  for i in 0..hits.len() {
    var j: u32 = i
    hits[(j * k) % 8] += 1
  }
  var s = 0
  for i in 0..8 { s += f32(hits[i]) * (i + 1) }
  steps[1] = {p: steps[0].p * 3, w: steps[1].w + s}
  return steps[1].p.x + steps[1].w
}

test "map: a gpu fn over each element, on the GPU, as on the CPU" {
  var xs = f32s([1, 2, 3, 4])
  g.map(scale, xs, [3, 0.5])
  expect xs == f32s([scale(1, 3, 0.5), scale(2, 3, 0.5), scale(3, 3, 0.5), scale(4, 3, 0.5)])
  var ns = f32s(30)
  for i in 0..30 { ns[i] = i + 1 }
  g.map(collatz, ns, [])
  expect ns[0] == collatz(1) && ns[26] == collatz(27) && ns[26] == 111
  var vs = f32s([1, 0, 0, 1])                 // two vec2fs
  var buf = g.storage(vs)                     // a Buffer stays on the GPU between maps
  g.map(spin, buf, [math.pi / 4])
  g.map(spin, buf, [math.pi / 4])
  var out = buf.read(nil)
  var cpu = spin(spin(vec2f(1, 0), math.pi / 4), math.pi / 4)
  expect math.abs(out[0] - cpu.x) < 1e-6 && math.abs(out[1] - cpu.y) < 1e-6 && math.abs(out[1] - 1) < 1e-6
  buf.free()
  var bs = f32s([0, 1, 7, 200])
  g.map(bits, bs, [1])
  expect bs == f32s([bits(0, 1), bits(1, 1), bits(7, 1), bits(200, 1)])
  expect bs[2] == 35
  var sp = f32s([1, 2, 3, 4, -1, 0.5, 2, 0])
  g.map(spun, sp, [0.7])
  var c0 = spun(vec4f(1, 2, 3, 4), 0.7)
  var c1 = spun(vec4f(-1, 0.5, 2, 0), 0.7)
  for i in 0..4 { expect math.abs(sp[i] - c0[i]) < 1e-5 && math.abs(sp[4 + i] - c1[i]) < 1e-5 }
  var ks = f32s(12)
  for i in 0..12 { ks[i] = i }
  g.map(sorted, ks, [])
  for i in 0..12 { expect math.abs(ks[i] - sorted(i)) < 1e-5 }
  expect sorted(0) == 1 && sorted(2) == 4
  expect math.abs(sorted(9) - (math.smoothstep(0, 20, 9) - 1)) < 1e-6  // r holds f32s
  var is = f32s(16)
  for i in 0..16 { is[i] = i }
  g.map(ints, is, [])
  for i in 0..16 { expect is[i] == ints(i) }
  var sv = f32s(8)
  for i in 0..8 { sv[i] = i }
  g.map(sieve, sv, [])
  for i in 0..8 { expect sv[i] == sieve(i) }
  expect sieve(0) == 3 - 1 + 8 && sieve(1) == 3 - 1 + 36  // all 8 in hits[0]; then one in each
  expect ints(0) == 1 + 28 * 10 + (8 - 8 - 3 - 1) * 100 + 2 * 1000 - 32 + 10000  // k = -8
}

test "paint: a gpu fn colors each pixel" {
  g.frame(0).paint(bands, [vec3f(1, 0.5, 0), 4])
  var px = g.pixels()
  var at = fn(x, y) { var i = (y * 64 + x) * 4 return [px[i], px[i + 1], px[i + 2], px[i + 3]] }
  expect at(10, 2) == [255, 128, 0, 255]  // row band 0
  expect at(10, 20) == [0, 0, 0, 255]     // band 1
  expect at(50, 40) == [255, 128, 0, 255] // band 2
  var c = bands(vec2f(10.5 / 64, 2.5 / 64), vec3f(1, 0.5, 0), 4) * 255
  expect c == vec4f(255, 127.5, 0, 255)   // the CPU agrees (the GPU rounds 127.5 to 128)
}

// Entry points: a gpu vertex fn and a gpu fragment fn are a render pipeline, a gpu compute fn a compute one
type Tri = {position: vec4f, shade: f32, corner: u32}
gpu vertex fn triVs(v: VertexIn): Tri {
  var pts = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  var p = pts[v.index]
  return {position: vec4f(p, 0, 1), shade: p.x * 0.25 + 0.25, corner: v.index}
}
gpu fragment fn triFs(o: Tri, f: FragmentIn): vec4f {
  if f.coord.x < 8 { discard }  // the left strip keeps the clear color
  return vec4f(o.shade, f.coord.y / 64, f32(o.corner) * 0.25 + 0.25, 1)
}
gpu compute(64) fn idle(c: ComputeIn) { var k = c.x * 2 }

test "entry points: a gpu vertex fn and fragment fn draw, as they compute on the CPU" {
  expect triVs({index: 1, instance: 0}) == {position: vec4f(3, -1, 0, 1), shade: 1, corner: 1}
  var p = g.render({vertex: triVs, fragment: triFs})
  g.frame(0x102030).draw(p, nil, 3)
  var px = g.pixels()
  var at = fn(x, y) { var i = (y * 64 + x) * 4 return [px[i], px[i + 1], px[i + 2], px[i + 3]] }
  expect at(2, 10) == [16, 32, 48, 255]  // discarded
  expect triFs({position: vec4f(0), shade: 0.5, corner: 0}, {coord: vec4f(2.5, 10.5, 0, 1), front: true}) == nil
  // pixel (40, 20): its center is x = 40.5 / 32 - 1 in clip space; corner is the first vertex's (flat)
  var c = triFs({position: vec4f(0), shade: (40.5 / 32 - 1) * 0.25 + 0.25, corner: 0}, {coord: vec4f(40.5, 20.5, 0, 1), front: true}) * 255
  var got = at(40, 20)
  for i in 0..3 { expect math.abs(got[i] - math.round(c[i])) <= 1 }  // (the GPU interpolates in its own way)
  expect got[3] == 255
  var k = g.compute({entry: idle})
  g.run(k, 64)
  expect err(fn() { g.render({vertex: triFs, fragment: triFs}) }).has("triFs is a gpu fragment fn, not a gpu vertex fn")
  expect err(fn() { g.compute({entry: scale}) }).has("scale is a plain gpu fn, not a gpu compute fn")
}

// A vertex's values from the buffer draw() is given: a vertex fn's struct of numbers and vectors, packed tight
type Pt = {at: vec2f, shade: f32}
type Blend = {position: vec4f, shade: linear<f32>, first: flat<f32>}
gpu vertex fn ptVs(p: Pt): Blend { return {position: vec4f(p.at, 0, 1), shade: p.shade, first: p.shade} }
gpu fragment fn ptFs(b: Blend): vec4f { return vec4f(b.shade, b.first, 0, 1) }

test "vertex buffers: a vertex fn's struct of values, from draw()'s buffer, and how they pass between stages" {
  var PtL = gpu.layout({at: "vec2f", shade: "f32"})
  var pts = [{at: vec2f(-1, -1), shade: 0}, {at: vec2f(1, -1), shade: 1}, {at: vec2f(-1, 1), shade: 0},
             {at: vec2f(1, -1), shade: 1}, {at: vec2f(1, 1), shade: 1}, {at: vec2f(-1, 1), shade: 0}]
  var p = g.render({vertex: ptVs, fragment: ptFs})
  g.frame(0).draw(p, g.vertices(PtL.pack(pts, false)), 6)
  var px = g.pixels()
  var at = fn(x, y) { var i = (y * 64 + x) * 4 return [px[i], px[i + 1], px[i + 2], px[i + 3]] }
  for x in [8, 40] {
    var c = ptFs({position: vec4f(0), shade: (x + 0.5) / 64, first: 0}) * 255  // the bottom left triangle's first is 0
    var got = at(x, 60)
    for k in 0..4 { expect math.abs(got[k] - c[k]) <= 1 }
  }
  expect at(60, 2)[1] == 255  // the other's first vertex has shade 1
  expect err(fn() { g.render({vertex: triVs, fragment: triFs, layout: PtL}) }).has("triVs takes no vertex buffer")
  expect err(fn() { g.render({vertex: ptVs, fragment: ptFs, layout: gpu.layout({at: "vec2f"})}) }).has("ptVs's vertex is float32x2 float32, and layout's is float32x2")
}

// Groups: what entry points read and set, a parameter's type: on the GPU a g.group of buffers, on the CPU a map of values
type Tint = {color: vec4f, gain: f32}
type Spot = {at: vec2f, size: f32, shade: f32}
type Spots = {spots: storage<list<Spot>>}
type Paint = {tint: uniform<Tint>}
type Lit = {position: vec4f, shade: f32}
gpu vertex fn spotVs(v: VertexIn, s: Spots): Lit {
  var sp = s.spots[v.index / 6]
  var corners = [vec2f(0, 0), vec2f(1, 0), vec2f(0, 1), vec2f(1, 0), vec2f(1, 1), vec2f(0, 1)]
  return {position: vec4f(sp.at + corners[v.index % 6] * sp.size, 0, 1), shade: sp.shade}
}
gpu fragment fn spotFs(o: Lit, p: Paint): vec4f { return p.tint.color * (o.shade * p.tint.gain) }
type Grow = {spots: storage<list<Spot>>, seen: storage<list<u32>>}
gpu compute(8) fn grow(c: ComputeIn, k: Grow) {
  if c.x >= k.spots.len() { return }
  k.spots[c.x].size *= 2
  k.seen[c.x] += c.x + 1
}

type XY = {x: uniform<vec4f>, y: uniform<vec4f>, out: storage<list<f32>>}
type YX = {y: uniform<vec4f>, x: uniform<vec4f>, out: storage<list<f32>>}
gpu compute(1) fn readX(c: ComputeIn, g: XY) { g.out[0] = g.x.x }
gpu compute(1) fn readX2(c: ComputeIn, g: YX) { g.out[0] = g.x.x }

test "groups: one group serves pipelines whose groups list its resources in other orders" {
  var ux = g.storage(f32s(1))
  var x = g.uniform(gpu.layout({v: "vec4f"}))
  x.set({v: [1, 0, 0, 0]})
  var y = g.uniform(gpu.layout({v: "vec4f"}))
  y.set({v: [2, 0, 0, 0]})
  var both = g.group({x: x, y: y, out: ux})
  g.run(g.compute({entry: readX, groups: [both]}), 1)
  expect ux.read(nil)[0] == 1
  g.run(g.compute({entry: readX2, groups: [both]}), 1)
  expect ux.read(nil)[0] == 1
}

test "groups: entry points read and set a pipeline's groups, as on the CPU" {
  var SpotL = gpu.layout({at: "vec2f", size: "f32", shade: "f32"})
  var spots = [{at: vec2f(-1, -1), size: 1, shade: 0.25}, {at: vec2f(0, 0), size: 1, shade: 0.5}]
  var tint = {color: vec4f(1, 0.5, 0.25, 1), gain: 2}
  var sbuf = g.storage(SpotL.pack(spots, true))
  var u = g.uniform(gpu.layout({color: "vec4f", gain: "f32"}))
  u.set(tint)
  var p = g.render({vertex: spotVs, fragment: spotFs, groups: [g.group({spots: sbuf}), g.group({tint: u})]})
  g.frame(0x102030).draw(p, nil, 12)
  var px = g.pixels()
  var at = fn(x, y) { var i = (y * 64 + x) * 4 return [px[i], px[i + 1], px[i + 2], px[i + 3]] }
  var cpu = {spots: spots}
  for t in [[16, 48, 0], [48, 16, 1]] {
    var c = spotFs(spotVs({index: t[2] * 6, instance: 0}, cpu), {tint: tint}) * 255
    var got = at(t[0], t[1])
    for k in 0..4 { expect math.abs(got[k] - c[k]) <= 1 }
  }
  expect at(48, 48) == [16, 32, 48, 255]  // neither
  var seen = g.storage(u32s(2))
  var k = g.compute({entry: grow, groups: [g.group({spots: sbuf, seen: seen})]})
  g.run(k, 2)
  g.run(k, 2)
  var back = sbuf.read(nil)
  var cpuK = {spots: spots, seen: [0, 0]}
  for i in 0..2 { grow({x: i, y: 0, z: 0, local: i}, cpuK); grow({x: i, y: 0, z: 0, local: i}, cpuK) }
  expect back[2] == cpuK.spots[0].size && back[6] == cpuK.spots[1].size && back[2] == 4
  var s = u32s(2)
  seen.read(s)
  expect s[0] == cpuK.seen[0] && s[1] == cpuK.seen[1] && s[1] == 4
  expect err(fn() { g.frame(0).draw(g.render({vertex: spotVs, fragment: spotFs}), nil, 3) }).has("this pipeline takes 2 groups (Spots, Paint), and has 0")
  expect err(fn() { k.groups = [g.group({spots: sbuf})] g.run(k, 2) }).has("a group for Grow needs spots, seen, and this has no seen")
  expect err(fn() { k.groups = [g.group({spots: sbuf, seen: seen, more: seen})] g.run(k, 2) }).has("a group for Grow has spots, seen, not more")
}

// The bytes the GPU reads: gpuPack lays values out as WGSL does, and a gpu fn on the CPU reads and sets them in place
type Cell = {n: u32, a: vec3f, m: mat3x3f}
type Cells = {cells: storage<list<Cell>>, scale: uniform<vec4f>}
gpu compute(4) fn stir(c: ComputeIn, s: Cells) {
  if c.x >= s.cells.len() { return }
  s.cells[c.x].a.y += s.scale.x
  s.cells[c.x].n = s.cells[c.x].n * 3 + c.x
  s.cells[c.x].m[1] = s.cells[c.x].a * s.cells[c.x].m[2].z
}

test "packed resources: gpuPack's bytes, set on the GPU as on the CPU" {
  var cells = []
  for i in 0..5 { cells.push({n: 0xfffffff0 + i, a: vec3f(i, 0.5, -i), m: mat3x3f(vec3f(1), vec3f(2), vec3f(i / 3))}) }
  var bytes = gpuPack(stir, "Cells.cells", cells)
  var scale = gpuPack(stir, "Cells.scale", vec4f(0.1, 0, 0, 0))
  var sbuf = g.storage(bytes)
  var u = g.uniformOf(scale)
  var k = g.compute({entry: stir, groups: [g.group({cells: sbuf, scale: u})]})
  g.run(k, 5)
  var cpu = {cells: gpuPack(stir, "Cells.cells", cells), scale: scale}
  for i in 0..8 { stir({x: i, y: 0, z: 0, local: i % 4}, cpu) }
  var back = sbuf.read(u8s(bytes.len()))
  var same = true
  for i in 0..back.len() { if back[i] != cpu.cells[i] { same = false } }
  expect same && back.len() == 5 * 80  // n at 0, a at 16, m at 32: 80 each
  expect gpuUnpack(stir, "Cells.cells", back)[4].n == (0xfffffff4 * 3 + 4) % 0x100000000
}

// Atomics: invocations add, take the least and claim a slot at once, on the GPU as one after another on the CPU
type Stats = {count: atomic<u32>, low: atomic<i32>, first: atomic<u32>, claims: atomic<u32>}
type Hist = {stats: storage<Stats>, bins: storage<list<atomic<u32>>>, vals: storage<list<f32>>}
gpu compute(64) fn tally(c: ComputeIn, h: Hist) {
  if c.x >= h.vals.len() { return }
  var b: u32 = h.vals[c.x] * f32(h.bins.len())
  h.bins[b].add(1)
  h.stats.count.add(1)
  var k: i32 = h.vals[c.x] * 1000
  h.stats.low.min(k - 500)
  var r = h.stats.first.compareExchange(0, c.x + 1)
  if r.exchanged { h.stats.claims.add(1) }
}

test "atomics: what many invocations add up to, on the GPU as on the CPU" {
  var vals = f32s(1000)
  for i in 0..1000 { vals[i] = ((i * 7919) % 1000) / 1000 }
  var stats = {count: 0, low: 0, first: 0, claims: 0}
  var sbuf = g.storage(gpuPack(tally, "Hist.stats", stats))
  var bins = g.storage(u32s(16))
  var k = g.compute({entry: tally, groups: [g.group({stats: sbuf, bins: bins, vals: g.storage(vals)})]})
  g.run(k, 1000)
  var cpu = {stats: stats, bins: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], vals: vals}
  for i in 0..1024 { tally({x: i, y: 0, z: 0, local: i % 64}, cpu) }
  var back = gpuUnpack(tally, "Hist.stats", sbuf.read(u8s(16)))
  var hist = bins.read(u32s(16))
  var same = true
  for i in 0..16 { if hist[i] != cpu.bins[i] { same = false } }
  expect same && hist[0] == 63 && cpu.stats.count == 1000 && back.count == 1000 && back.low == -500 && cpu.stats.low == -500
  expect back.claims == 1 && cpu.stats.claims == 1 && back.first >= 1 && back.first <= 1000 && cpu.stats.first == 1
}

// Workgroup memory and barriers: each workgroup sums its 64 numbers in shared memory, halving at each barrier, and counts
// its invocations with a shared atomic; gpuDispatch runs the workgroups on the CPU as the GPU does.
type Tile = {sums: workgroup<list<f32>, 64>, seen: workgroup<atomic<u32>>}
type Sums = {vals: storage<list<f32>>, sums: storage<list<f32>>, seen: storage<list<u32>>}
gpu compute(64) fn tileSum(c: ComputeIn, t: Tile, s: Sums) {
  t.sums[c.local] = s.vals[c.x]
  t.seen.add(1)
  workgroupBarrier()
  var step: u32 = 32
  while step > 0 {
    if c.local < step { t.sums[c.local] = t.sums[c.local] + t.sums[c.local + step] }
    workgroupBarrier()
    step = step / 2
  }
  if c.local == 0 { s.sums[c.x / 64] = t.sums[0] }
  if c.local == 63 { s.seen[c.x / 64] = t.seen.load() }
}

test "workgroup memory: barriers between a workgroup's invocations, on the GPU as gpuDispatch runs them" {
  var vals = f32s(256)
  for i in 0..256 { vals[i] = (i * 37) % 101 }
  var sums = g.storage(f32s(4))
  var seen = g.storage(u32s(4))
  var k = g.compute({entry: tileSum, groups: [g.group({vals: g.storage(vals), sums: sums, seen: seen})]})
  g.run(k, 256)
  var cpu = {vals: vals, sums: f32s(4), seen: u32s(4)}
  gpuDispatch(tileSum, {workgroups: 4, groups: [cpu]})
  var gs = sums.read(f32s(4))
  var gn = seen.read(u32s(4))
  var want = 0
  for i in 0..64 { want += vals[i] }
  var same = true
  for i in 0..4 { if gs[i] != cpu.sums[i] || gn[i] != cpu.seen[i] || gn[i] != 64 { same = false } }
  expect same && gs[0] == want
  expect wgsl(tileSum).wgsl.has("var<workgroup> Tile_sums: array<f32, 64>;")
}

// Subgroups: a compute fn's operations across its subgroup's invocations: the device's, or where it hasn't them (or
// gpu.open({subgroups: false})), made of workgroup memory in subgroups of 32. The CPU's subgroups are as big as the
// GPU says its are.
type Lanes = {size: storage<list<u32>>, ops: storage<list<u32>>, sums: storage<list<f32>>}
gpu compute(64) fn laneOps(c: ComputeIn, s: SubgroupIn, o: Lanes) {
  var n: u32 = subgroupAdd(1)
  var before: u32 = subgroupExclusiveAdd(1)
  var flags: u32 = 0
  if before == s.id { flags = flags | 1 }
  if subgroupShuffleXor(s.id, 1) == (s.id ^ 1) || s.size == 1 { flags = flags | 2 }
  if subgroupBroadcastFirst(s.id) == 0 { flags = flags | 4 }
  if subgroupElect() == (s.id == 0) { flags = flags | 8 }
  var all = subgroupAll(s.id < s.size)
  var any = subgroupAny(s.id >= s.size)
  if all && !any { flags = flags | 16 }
  o.size[c.x] = s.size
  o.ops[c.x] = n * 256 + flags
  o.sums[c.x] = subgroupInclusiveAdd(c.local) + subgroupMax(c.local) * 1000
}
var plain = gpu.open({headless: true, width: 64, height: 64, subgroups: false})

test "subgroups: their sums, scans, shuffles and votes, on the GPU as gpuDispatch runs them" {
  expect wgsl(laneOps).enables == "enable subgroups;\n" && plain.subgroups == nil
  for dev in [g, plain] {
    var size = dev.storage(u32s(128))
    var ops = dev.storage(u32s(128))
    var sums = dev.storage(f32s(128))
    var k = dev.compute({entry: laneOps, groups: [dev.group({size: size, ops: ops, sums: sums})]})
    dev.run(k, 128)
    var gsize = size.read(u32s(128))
    var cpu = {size: u32s(128), ops: u32s(128), sums: f32s(128)}
    gpuDispatch(laneOps, {workgroups: 2, groups: [cpu], subgroupSize: gsize[0]})
    var gops = ops.read(u32s(128))
    var gsums = sums.read(f32s(128))
    var same = true
    for i in 0..128 { if gsize[i] != cpu.size[i] || gops[i] != cpu.ops[i] || gsums[i] != cpu.sums[i] { same = false } }
    expect same && gops[0] == gsize[0] * 256 + 31
    expect dev.subgroups != nil || gsize[0] == 32
  }
}

// Made of workgroup memory, a subgroup's sums add in its order from 0, as the CPU's do: the same bits, floats too,
// vectors and i32s, and a workgroup of 48 (a subgroup of 32 and one of 16)
type Spread = {xs: storage<list<f32>>, vs: storage<list<vec3f>>, is: storage<list<i32>>, out: storage<list<f32>>, vout: storage<list<vec3f>>, iout: storage<list<i32>>}
gpu compute(48) fn spread(c: ComputeIn, s: SubgroupIn, p: Spread) {
  var x = p.xs[c.x]
  var at = c.x * 8
  p.out[at] = subgroupAdd(x)
  p.out[at + 1] = subgroupExclusiveAdd(x)
  p.out[at + 2] = subgroupInclusiveMul(1 + p.vs[c.x].y)  // (no multiply before it: a GPU may fuse one with the add)
  p.out[at + 3] = subgroupMin(x) + subgroupMax(x)
  p.out[at + 4] = subgroupShuffleUp(x, 3)
  p.out[at + 5] = subgroupShuffleDown(x, 5)
  p.out[at + 6] = subgroupBroadcast(x, 7) + subgroupShuffle(x, (s.id * 5) % 40)
  p.out[at + 7] = f32(s.size) + f32(s.id) * 0.5
  p.vout[c.x] = subgroupAdd(p.vs[c.x]) + subgroupShuffleXor(p.vs[c.x], 2)
  p.iout[c.x] = subgroupMax(p.is[c.x]) * 1000 + subgroupXor(p.is[c.x]) + subgroupExclusiveAdd(p.is[c.x])
}

test "subgroups made of workgroup memory: the CPU's bits, floats and all" {
  var n = 144
  var xs = f32s(n)
  var vs = f32s(4 * n)  // vec3fs, as WGSL lays them out (16 bytes each)
  var is = i32s(n)
  for i in 0..n {
    xs[i] = math.sin(i * 1.7) * 1000 + 0.123
    vs[4 * i] = xs[i]
    vs[4 * i + 1] = 1 / (i + 1)
    vs[4 * i + 2] = -i
    is[i] = (i * 7919) % 2001 - 1000
  }
  var gxs = plain.storage(xs)
  var gvs = plain.storage(vs)
  var gis = plain.storage(is)
  var out = plain.storage(f32s(8 * n))
  var vout = plain.storage(f32s(4 * n))
  var iout = plain.storage(i32s(n))
  var k = plain.compute({entry: spread, groups: [plain.group({xs: gxs, vs: gvs, is: gis, out: out, vout: vout, iout: iout})]})
  plain.run(k, n)
  var cpu = {xs: xs, vs: vs, is: is, out: f32s(8 * n), vout: f32s(4 * n), iout: i32s(n)}
  gpuDispatch(spread, {workgroups: 3, groups: [cpu]})
  var go = out.read(f32s(8 * n))
  var gv = vout.read(f32s(4 * n))
  var gi = iout.read(i32s(n))
  var differ = 0
  for i in 0..8 * n { if f32Bits(go[i]) != f32Bits(cpu.out[i]) { differ += 1 } }
  for i in 0..4 * n { if f32Bits(gv[i]) != f32Bits(cpu.vout[i]) { differ += 1 } }
  for i in 0..n { if gi[i] != cpu.iout[i] { differ += 1 } }
  expect differ == 0
  expect go[8 * 40 + 7] == 32 + 8 * 0.5 && go[8 * 3 + 4] == xs[0] && go[8 * 2 + 4] == 0  // (its size 32 though only 16 are); a shuffle up from the first, and from before it
}

// 64-bit whole numbers: on the GPU a vec2u, done in u32s, the same words as the CPU's; a 64-bit atomic's adds and
// subs carrying into its high half, exact once all are done
type Big = {xs: storage<list<u64>>, ys: storage<list<i64>>, fs: storage<list<f32>>, out: storage<list<u64>>, iout: storage<list<i64>>, back: storage<list<f32>>, total: storage<atomic<u64>>, bits: storage<atomic<u64>>}
gpu compute(64) fn bigOps(c: ComputeIn, w: Big) {
  var i = c.x
  var a = w.xs[i]
  var b = w.xs[(i * 7 + 3) % 64]
  var s = w.ys[i]
  var t = w.ys[(i * 5 + 1) % 64]
  var k: u32 = (i * 13) % 64
  var o = 8 * i
  w.out[o] = a + b
  w.out[o + 1] = a - b * 3
  w.out[o + 2] = a * b
  w.out[o + 3] = a / (b >> (k % 40))
  w.out[o + 4] = a % (b | 1)
  w.out[o + 5] = (a << k) ^ (b >> k)
  var cmp: u32 = 0
  if a < b { cmp = cmp | 1 }
  if a >= b { cmp = cmp | 2 }
  if a == b { cmp = cmp | 4 }
  if s < t { cmp = cmp | 8 }
  if s >= t { cmp = cmp | 16 }
  w.out[o + 6] = cmp
  var f = w.fs[i]
  var fu: u64 = f
  w.out[o + 7] = fu
  var j = 5 * i
  w.iout[j] = s / t
  w.iout[j + 1] = s % t
  w.iout[j + 2] = s * t - (s >> k)
  var fi: i64 = f * -0.75
  w.iout[j + 3] = fi
  w.iout[j + 4] = -s
  var back: f32 = a
  var sback: f32 = s
  w.back[2 * i] = back
  w.back[2 * i + 1] = sback
  w.total.add(a)
  w.total.sub(b >> 3)
  w.bits.xor(a)
}

test "u64 and i64: the GPU's words are the CPU's, and a 64-bit atomic's sums" {
  var xs = u32s(128)
  var ys = u32s(128)
  var fs = f32s(64)
  var x = 12345
  for i in 0..128 {
    x = (x * 1664525 + 1013904223) % 4294967296
    xs[i] = x
    x = (x * 1664525 + 1013904223) % 4294967296
    ys[i] = i % 9 == 0 ? (i % 2 == 0 ? 0 : 4294967295) : x
  }
  for i in 0..64 { fs[i] = i % 8 == 0 ? (i - 32) * 1e30 : (i - 31.5) * 3.7e15 * (i % 5) + i * 0.4 }
  var cpu = {xs: xs, ys: ys, fs: fs, out: u32s(1024), iout: u32s(640), back: f32s(128), total: u32s(2), bits: u32s(2)}
  gpuDispatch(bigOps, {workgroups: 1, groups: [cpu]})
  var out = g.storage(u32s(1024))
  var iout = g.storage(u32s(640))
  var back = g.storage(f32s(128))
  var total = g.storage(u32s(2))
  var bits = g.storage(u32s(2))
  var k = g.compute({entry: bigOps, groups: [g.group({xs: g.storage(xs), ys: g.storage(ys), fs: g.storage(fs), out: out, iout: iout, back: back, total: total, bits: bits})]})
  g.run(k, 64)
  var go = out.read(u32s(1024))
  var gi = iout.read(u32s(640))
  var gb = back.read(f32s(128))
  var gt = total.read(u32s(2))
  var gx = bits.read(u32s(2))
  var differ = 0
  for i in 0..1024 { if go[i] != cpu.out[i] { differ += 1 } }
  for i in 0..640 { if gi[i] != cpu.iout[i] { differ += 1 } }
  for i in 0..128 { if f32Bits(gb[i]) != f32Bits(cpu.back[i]) { differ += 1 } }
  for i in 0..2 { if gt[i] != cpu.total[i] || gx[i] != cpu.bits[i] { differ += 1 } }
  expect differ == 0
  expect cpu.total[1] != 0 && cpu.out[7 * 8 * 2 + 1] != 0
}

// f16: halves and vectors of them, each operation rounded to an f16 on the CPU, where the device has shader-f16. A GPU
// may fuse a multiply and an add (rounding once), so the two agree within an f16's step or two. Their buffers hold 2
// bytes a number (gpuPack and gpuUnpack lay them out), the same on both.
type Halves = {ins: storage<list<f16>>, outs: storage<list<f16>>, vs: storage<list<vec4h>>, wide: storage<list<f32>>}
gpu fn halfStep(x: f16, k: f16): f16 { return x * k + 0.1 }
gpu compute(64) fn halfOps(c: ComputeIn, h: Halves) {
  if c.x >= h.ins.len() { return }
  var x = h.ins[c.x]
  var y: f16 = halfStep(x, 3)
  var v = vec4h(x, y, 1.5, 0.333) * 2 - vec4h(0.25)
  v.w = v.w * x
  h.outs[c.x] = y - x * 0.5 + math.abs(x)
  h.vs[c.x] = v
  var m: f32 = y
  h.wide[c.x] = m * 0.1 + x
}

fn halfNear(a: num, b: num, big: num): bool { return math.abs(a - b) <= (big + 1) / 256 }  // big: the largest step's
test "f16: halves rounded at each operation, and 2 bytes each in a buffer, on the GPU as on the CPU" {
  var ins = []
  var zeros = []
  var vzeros = []
  for i in 0..200 { ins.push(((i * 7919) % 2000) / 7 - 100) zeros.push(0) vzeros.push(vec4h(0)) }
  expect wgsl(halfOps).enables == "enable f16;\n" && wgsl(halfOps).wgsl.has("var<storage, read_write> Halves_outs: array<f16>;")
  var cpu = {ins: ins, outs: zeros, vs: vzeros, wide: f32s(200)}
  gpuDispatch(halfOps, {workgroups: 4, groups: [cpu]})
  if !g.f16 {
    expect err(fn() { g.compute({entry: halfOps, groups: [g.group({ins: g.storage(u8s(400)), outs: g.storage(u8s(400)), vs: g.storage(u8s(1600)), wide: g.storage(f32s(200))})]}) }).has("hasn't shader-f16")
    return
  }
  var outs = g.storage(u8s(400))
  var vs = g.storage(u8s(1600))
  var wide = g.storage(f32s(200))
  var k = g.compute({entry: halfOps, groups: [g.group({ins: g.storage(gpuPack(halfOps, "Halves.ins", ins)), outs: outs, vs: vs, wide: wide})]})
  g.run(k, 200)
  var gouts = gpuUnpack(halfOps, "Halves.outs", outs.read(u8s(400)))
  var gvs = gpuUnpack(halfOps, "Halves.vs", vs.read(u8s(1600)))
  var gwide = wide.read(f32s(200))
  var near = true
  for i in 0..200 {
    var big = 6 * math.abs(ins[i])
    if !halfNear(gouts[i], cpu.outs[i], big) || !halfNear(gwide[i], cpu.wide[i], big) { near = false }
    for c in 0..4 { if !halfNear(gvs[i][c], cpu.vs[i][c], big) { near = false } }
  }
  expect near && gouts.len() == 200 && cpu.outs[1] == 609.5 && gpuUnpack(halfOps, "Halves.ins", gpuPack(halfOps, "Halves.ins", ins))[1] == 174.125
}

// Ray scenes: a compute fn traces a ray each through a scene (std/rays' gpu fns, walking its words), on the GPU as on
// the CPU
type Shots = {rays: storage<list<rays.Ray>>, ts: storage<list<f32>>, ids: storage<list<u32>>, seen: storage<list<u32>>, ns: storage<list<vec4f>>}
gpu compute(64) fn shoot(c: ComputeIn, w: rays.RayScene, s: Shots) {
  if c.x >= s.ts.len() { return }
  var r = s.rays[c.x]
  var h = rays.trace(w, r, 0xff)
  s.ts[c.x] = h.hit ? h.t : -1
  s.ids[c.x] = h.id * 4096 + h.tri * 2 + (h.front ? 1 : 0)
  s.seen[c.x] = (rays.occluded(w, r, 1) ? 1 : 0) + (rays.occluded(w, r, 2) ? 2 : 0)
  s.ns[c.x] = vec4f(h.normal, 0)
}
// and walking only triangles: a smaller walk, passing voxels by
gpu compute(64) fn shootTriangles(c: ComputeIn, w: rays.RayScene, s: Shots) {
  if c.x >= s.ts.len() { return }
  var h = rays.traceOnly(w, s.rays[c.x], 0xff, rays.TRIANGLES)
  s.ts[c.x] = h.hit ? h.t : -1
  s.ids[c.x] = h.id * 4096 + h.tri * 2 + (h.front ? 1 : 0)
}
var rs = 12345
fn rnd(): num { rs = (rs * 16807) % 2147483647 return rs / 2147483647 }

test "ray scenes: the nearest triangle each ray hits, and what blocks it, on the GPU as on the CPU" {
  var tris = []
  for i in 0..400 {
    var p = vec3f(rnd() * 20 - 10, rnd() * 20 - 10, rnd() * 20 - 10)
    tris.push([p, p + vec3f(rnd() * 4 - 2, rnd() * 4 - 2, rnd() * 4 - 2), p + vec3f(rnd() * 4 - 2, rnd() * 4 - 2, rnd() * 4 - 2)])
  }
  // the triangles twice: a geometry as it is (mask 1), and one of clusters, turned a quarter about y and moved along z
  // (mask 2, id 9)
  var cs = []
  for i in 0..4 { cs.push(rays.cluster(tris.slice(i * 100, i * 100 + 100))) }
  var plain = rays.geometry(tris)
  var clustered = rays.geometry({clusters: cs})
  var at = fn(z) { return mat4x4f(vec4f(0, 0, -1, 0), vec4f(0, 1, 0, 0), vec4f(1, 0, 0, 0), vec4f(0, 0, z, 1)) }
  var place = fn(z) { return rays.scene({instances: [{geometry: plain, mask: 1, id: 3}, {geometry: clustered, transform: at(z), mask: 2, id: 9}]}) }
  var rays = []
  for i in 0..256 { rays.push({origin: vec3f(rnd(), rnd(), -15), dir: vec3f(rnd() * 0.8 - 0.4, rnd() * 0.8 - 0.4, 1), tmin: 0, tmax: 1000}) }
  var ts = g.storage(f32s(256))
  var ids = g.storage(u32s(256))
  var seen = g.storage(u32s(256))
  var sc = g.scene(place(30))
  var ns = g.storage(f32s(1024))
  var k = g.compute({entry: shoot, groups: [sc, g.group({rays: g.storage(gpuPack(shoot, "Shots.rays", rays)), ts: ts, ids: ids, seen: seen, ns: ns})]})
  // as placed, then the second moved nearer (only the instances and the top go up: the same geometries)
  for z in [30, 18] {
    var scene = place(z)
    sc.set(scene)
    var cpu = {rays: rays, ts: f32s(256), ids: u32s(256), seen: u32s(256), ns: f32s(1024)}
    gpuDispatch(shoot, {workgroups: 4, groups: {RayScene: {words: scene.words}, Shots: cpu}})
    var hits = 0
    var far = 0
    for i in 0..256 { if cpu.ts[i] >= 0 { hits += 1 } if cpu.ids[i] >= 9 * 4096 { far += 1 } }
    expect hits > 100 && far > 10
    g.run(k, 256)
    var gt = ts.read(f32s(256))
    var gi = ids.read(u32s(256))
    var gs = seen.read(u32s(256))
    var agree = 0
    var near = true
    for i in 0..256 {
      if (gt[i] < 0) == (cpu.ts[i] < 0) && gi[i] == cpu.ids[i] && gs[i] == cpu.seen[i] {
        agree += 1
        if math.abs(gt[i] - cpu.ts[i]) > 0.0001 * math.abs(cpu.ts[i]) { near = false }
      }
    }
    expect agree >= 254 && near  // a ray grazing an edge may go either way
  }
  expect err(fn() { g.run(g.compute({entry: shoot, groups: [g.group({scene: ts}), g.group({rays: ts, ts: ts, ids: ids, seen: seen, ns: ns})]}), 1) }).has("a group for RayScene needs words, and this has no words")
}

test "ray scenes: voxels in a sparse octree beside triangles, on the GPU as on the CPU" {
  var pts = []
  for i in 0..2000 { pts.push(floor(rnd() * 32)) pts.push(floor(rnd() * 32)) pts.push(floor(rnd() * 32)) pts.push(1 + floor(rnd() * 200)) }
  var vox = rays.geometry({voxels: {size: 32, points: u32s(pts)}})
  var tri = rays.geometry([[vec3f(-40, -40, 50), vec3f(80, -40, 50), vec3f(-40, 80, 50)]])
  var m = mat4x4f(vec4f(0.5, 0, 0, 0), vec4f(0, 0.5, 0, 0), vec4f(0, 0, 0.5, 0), vec4f(0, 0, 0, 1))
  var scene = rays.scene({instances: [{geometry: vox, transform: m, mask: 1, id: 2}, {geometry: tri, mask: 2, id: 5}]})
  var rays = []
  for i in 0..256 { rays.push({origin: vec3f(rnd() * 16, rnd() * 16, -10), dir: vec3f(rnd() * 0.4 - 0.2, rnd() * 0.4 - 0.2, 1), tmin: 0, tmax: 1000}) }
  var cpu = {rays: rays, ts: f32s(256), ids: u32s(256), seen: u32s(256), ns: f32s(1024)}
  gpuDispatch(shoot, {workgroups: 4, groups: {RayScene: {words: scene.words}, Shots: cpu}})
  var vh = 0
  var th = 0
  for i in 0..256 { if cpu.ids[i] >= 5 * 4096 { th += 1 } else if cpu.ts[i] >= 0 { vh += 1 } }
  expect vh > 100 && th > 10
  var ts = g.storage(f32s(256))
  var ids = g.storage(u32s(256))
  var seen = g.storage(u32s(256))
  var ns = g.storage(f32s(1024))
  var io = g.group({rays: g.storage(gpuPack(shoot, "Shots.rays", rays)), ts: ts, ids: ids, seen: seen, ns: ns})
  var k = g.compute({entry: shoot, groups: [g.scene(scene), io]})
  g.run(k, 256)
  var gt = ts.read(f32s(256))
  var gi = ids.read(u32s(256))
  var gs = seen.read(u32s(256))
  var gn = ns.read(f32s(1024))
  var agree = 0
  var near = true
  for i in 0..256 {
    if (gt[i] < 0) == (cpu.ts[i] < 0) && gi[i] == cpu.ids[i] && gs[i] == cpu.seen[i] {
      agree += 1
      if math.abs(gt[i] - cpu.ts[i]) > 0.0001 * math.abs(cpu.ts[i]) { near = false }
      for c in 0..3 { if math.abs(gn[i * 4 + c] - cpu.ns[i * 4 + c]) > 0.0001 { near = false } }
    }
  }
  expect agree >= 254 && near
  // a walk of triangles alone: its WGSL has no voxels' walk, and it finds the triangle (where it isn't behind a voxel)
  var tk = g.compute({entry: shootTriangles, groups: [g.scene(scene), io]})
  g.run(tk, 256)
  var tt = ts.read(f32s(256))
  var ti = ids.read(u32s(256))
  var only = {rays: rays, ts: f32s(256), ids: u32s(256), seen: u32s(256), ns: f32s(1024)}
  gpuDispatch(shootTriangles, {workgroups: 4, groups: {RayScene: {words: scene.words}, Shots: only}})
  var tris = 0
  for i in 0..256 {
    if ti[i] == only.ids[i] && (tt[i] < 0) == (only.ts[i] < 0) && ti[i] >= 5 * 4096 { tris += 1 }
    expect only.ts[i] < 0 || only.ids[i] >= 5 * 4096
  }
  expect tris > 200 && !wgsl(shootTriangles).wgsl.has("voxels") && wgsl(shoot).wgsl.has("voxels")
}

// Geometries built on the GPU (rays.build(g.runner(), d): std/rays' gpu compute fns): the words the CPU builds them as,
// staying there, and a scene of them, which g.scene copies them into on the GPU
fn sameWords(a: u32s, b: u32s): bool {
  if a.len() != b.len() { return false }
  for i in 0..a.len() { if a[i] != b[i] { return false } }
  return true
}
test "ray scenes: geometries built on the GPU, the CPU's words, traced there" {
  var r = g.runner()
  var cells = u8s(16 * 16 * 16)
  for i in 0..cells.len() { var x = rnd() cells[i] = x < 0.5 ? 0 : x < 0.95 ? 7 : 9 }
  for i in 0..8 { cells[(i & 1) + 16 * ((i >> 1) & 1) + 256 * (i >> 2)] = 4 }  // (8 the same: one node)
  var vox = rays.build(r, {voxels: {size: 16, cells: cells}})
  var want = rays.geometry({voxels: {size: 16, cells: cells}})
  expect vox.words == nil && vox.kind == "voxels" && vox.voxels == want.voxels && vox.nodes == want.nodes
  expect sameWords(vox.buffer.read(u32s(vox.size)), want.words) && sameWords(vox.header, want.words.slice(0, 12))
  var pts = []
  for i in 0..500 { pts.push(floor(rnd() * 32)) pts.push(floor(rnd() * 32)) pts.push(floor(rnd() * 32)) pts.push(rnd() < 0.1 ? 0 : 1 + floor(rnd() * 3)) }
  for i in 0..8 { pts.push(pts[i]) }  // (a place twice: the last wins)
  var byPoints = rays.build(r, {voxels: {size: 32, points: u32s(pts)}})
  expect sameWords(byPoints.buffer.read(u32s(byPoints.size)), rays.geometry({voxels: {size: 32, points: u32s(pts)}}).words)
  var tris = []
  for i in 0..300 {
    var p = vec3f(rnd() * 20 - 10, rnd() * 20 - 10, rnd() * 20 - 10)
    tris.push([p, p + vec3f(rnd() * 4 - 2, rnd() * 4 - 2, rnd() * 4 - 2), p + vec3f(rnd() * 4 - 2, rnd() * 4 - 2, rnd() * 4 - 2)])
  }
  var bvh = rays.build(r, tris)
  var onCpu = rays.build(rays.cpu(), tris)
  expect bvh.triangles == 300 && bvh.nodes == 599 && sameWords(bvh.buffer.read(u32s(bvh.size)), onCpu.words)
  // a scene of them: g.scene copies their words in on the GPU; the CPU traces the same scene of the CPU's
  var m = mat4x4f(vec4f(0.5, 0, 0, 0), vec4f(0, 0.5, 0, 0), vec4f(0, 0, 0.5, 0), vec4f(-4, -4, 12, 1))
  var scene = rays.scene({instances: [{geometry: bvh, mask: 1, id: 3}, {geometry: vox, transform: m, mask: 2, id: 5}]})
  var cpuScene = rays.scene({instances: [{geometry: onCpu, mask: 1, id: 3}, {geometry: want, transform: m, mask: 2, id: 5}]})
  expect scene.fills.len() == 2 && cpuScene.fills.len() == 0 && scene.words.len() == cpuScene.words.len()
  var shots = []
  for i in 0..256 { shots.push({origin: vec3f(rnd() * 8 - 4, rnd() * 8 - 4, -15), dir: vec3f(rnd() * 0.4 - 0.2, rnd() * 0.4 - 0.2, 1), tmin: 0, tmax: 1000}) }
  var cpu = {rays: shots, ts: f32s(256), ids: u32s(256), seen: u32s(256), ns: f32s(1024)}
  gpuDispatch(shoot, {workgroups: 4, groups: {RayScene: {words: cpuScene.words}, Shots: cpu}})
  var ts = g.storage(f32s(256))
  var ids = g.storage(u32s(256))
  var io = g.group({rays: g.storage(gpuPack(shoot, "Shots.rays", shots)), ts: ts, ids: ids, seen: g.storage(u32s(256)), ns: g.storage(f32s(1024))})
  var sc = g.scene(scene)
  expect sameWords(sc.res.words.read(u32s(cpuScene.words.len())), cpuScene.words)
  g.run(g.compute({entry: shoot, groups: [sc, io]}), 256)
  var gt = ts.read(f32s(256))
  var gi = ids.read(u32s(256))
  var agree = 0
  var kinds = 0
  for i in 0..256 {
    if (gt[i] < 0) == (cpu.ts[i] < 0) && gi[i] == cpu.ids[i] && math.abs(gt[i] - cpu.ts[i]) <= 0.0001 * math.abs(cpu.ts[i]) { agree += 1 }
    if cpu.ts[i] >= 0 { kinds = kinds | (cpu.ids[i] >= 5 * 4096 ? 2 : 1) }
  }
  expect agree >= 254 && kinds == 3
  expect err(fn() { rays.build(r, {clusters: []}) }).has("clusters and meshlets are gathered by rays.geometry")
  expect err(fn() { gpu.open({headless: true}).scene(scene) }).has("built by this gpu's runner")
}

// Meshlets: a compute fn reads a mesh's (std/mesh's) corners and culls them by their cones, and traces them as clusters,
// each hit naming its meshlet and its triangle there
type MeshOut = {corners: storage<list<u32>>, away: storage<list<u32>>}
gpu compute(64) fn readMeshlets(c: ComputeIn, m: mesh.Meshlets, o: MeshOut) {
  if c.x >= o.away.len() { return }
  var ml = mesh.meshlet(m, c.x)
  o.away[c.x] = mesh.backfacing(m, c.x, vec3f(3, 20, -4)) ? 1 : 0
  for t in 0..ml.triangleCount {
    for k in 0..3 { o.corners[3 * (ml.triangleOffset + t) + u32(k)] = mesh.corner(m, c.x, t, k) }
  }
}
type Named = {rays: storage<list<rays.Ray>>, names: storage<list<u32>>}
gpu compute(64) fn shootNamed(c: ComputeIn, w: rays.RayScene, s: Named) {
  if c.x >= s.rays.len() { return }
  var h = rays.trace(w, s.rays[c.x], 0xff)
  s.names[3 * c.x] = h.hit ? h.tri : 0xffffffff
  s.names[3 * c.x + 1] = h.cluster
  s.names[3 * c.x + 2] = h.local
}

test "meshlets: read and culled on the GPU as on the CPU, and traced as clusters there" {
  var pos = []
  for r in 0..17 {
    var th = math.pi * r / 16
    for k in 0..24 {
      var ph = 2 * math.pi * k / 24
      for x in [4 * math.sin(th) * math.cos(ph), 4 * math.sin(th) * math.sin(ph), 4 * math.cos(th)] { pos.push(x) }
    }
  }
  var idx = []
  for r in 0..16 {
    for k in 0..24 {
      var a = r * 24 + k
      var b = r * 24 + (k + 1) % 24
      if r > 0 { for i in [a, a + 24, b] { idx.push(i) } }
      if r < 15 { for i in [b, a + 24, b + 24] { idx.push(i) } }
    }
  }
  var m = mesh.meshlets({positions: f32s(pos), indices: u32s(idx), maxTriangles: 32})
  var n = m.triangleCount
  var cpu = {corners: u32s(3 * n), away: u32s(m.count)}
  gpuDispatch(readMeshlets, {workgroups: 1, groups: {Meshlets: m, MeshOut: cpu}})
  var corners = g.storage(u32s(3 * n))
  var away = g.storage(u32s(m.count))
  var mg = g.group({meshlets: g.storage(m.meshlets), vertices: g.storage(m.vertices), triangles: g.storage(m.triangles), bounds: g.storage(m.bounds)})
  g.run(g.compute({entry: readMeshlets, groups: [mg, g.group({corners: corners, away: away})]}), m.count)
  var whole = true
  for j in 0..n { for k in 0..3 { if cpu.corners[3 * j + k] != idx[3 * m.source[j] + k] { whole = false } } }
  var culled = 0
  for i in 0..m.count { culled += cpu.away[i] }
  expect whole && sameWords(corners.read(u32s(3 * n)), cpu.corners) && sameWords(away.read(u32s(m.count)), cpu.away)
  expect culled > 0 && culled < m.count
  var scene = rays.scene({instances: [{geometry: rays.geometry({meshlets: m})}]})
  var shots = []
  for i in 0..128 { shots.push({origin: vec3f(rnd() * 6 - 3, rnd() * 6 - 3, -12), dir: vec3f(rnd() * 0.2 - 0.1, rnd() * 0.2 - 0.1, 1), tmin: 0, tmax: 100}) }
  var cn = {rays: shots, names: u32s(384)}
  gpuDispatch(shootNamed, {workgroups: 2, groups: {RayScene: {words: scene.words}, Named: cn}})
  var names = g.storage(u32s(384))
  g.run(g.compute({entry: shootNamed, groups: [g.scene(scene), g.group({rays: g.storage(gpuPack(shootNamed, "Named.rays", shots)), names: names})]}), 128)
  var gn = names.read(u32s(384))
  var agree = 0
  var hits = 0
  var named = true
  for i in 0..128 {
    if gn[3 * i] == cn.names[3 * i] && gn[3 * i + 1] == cn.names[3 * i + 1] && gn[3 * i + 2] == cn.names[3 * i + 2] { agree += 1 }
    if cn.names[3 * i] != 0xffffffff {
      hits += 1
      if m.source[m.meshlets[4 * cn.names[3 * i + 1] + 1] + cn.names[3 * i + 2]] != cn.names[3 * i] { named = false }
    }
  }
  expect agree >= 126 && hits > 60 && named
}

// Meshlets culled by a compute fn (std/mesh's cull) and drawn by drawIndirect: the frame the whole mesh draws
type Shape = {positions: storage<list<f32>>}
type Tris = {indices: storage<list<u32>>}
type Tinted = {position: vec4f, c: vec3f}
gpu fn litAt(s: Shape, i: u32, clip: mat4x4f): Tinted {
  var p = vec3f(s.positions[3 * i], s.positions[3 * i + 1], s.positions[3 * i + 2])
  return {position: clip * vec4f(p, 1), c: p * 0.1 + vec3f(0.5)}
}
gpu vertex fn wholeVs(v: VertexIn, s: Shape, t: Tris, k: immediate<mesh.View>): Tinted { return litAt(s, t.indices[v.index], k.clip) }
gpu vertex fn culledVs(v: VertexIn, m: mesh.Meshlets, d: mesh.Drawn, s: Shape, k: immediate<mesh.View>): Tinted {
  return litAt(s, mesh.drawn(m, d, v.index).vertex, k.clip)
}
gpu fragment fn litFs(o: Tinted): vec4f { return vec4f(o.c, 1) }

test "meshlets: culled on the GPU as on the CPU, drawn by drawIndirect as the whole mesh draws" {
  // a sphere of radius 4 about (3, 0, 0), seen from (0, 0, 9): some of it out of view, half facing away
  var pos = []
  for r in 0..17 {
    var th = math.pi * r / 16
    for k in 0..24 {
      var ph = 2 * math.pi * k / 24
      for x in [3 + 4 * math.sin(th) * math.cos(ph), 4 * math.sin(th) * math.sin(ph), 4 * math.cos(th)] { pos.push(x) }
    }
  }
  var idx = []
  for r in 0..16 {
    for k in 0..24 {
      var a = r * 24 + k
      var b = r * 24 + (k + 1) % 24
      if r > 0 { for i in [a, a + 24, b] { idx.push(i) } }
      if r < 15 { for i in [b, a + 24, b + 24] { idx.push(i) } }
    }
  }
  var positions = f32s(pos)
  var indices = u32s(idx)
  var m = mesh.meshlets({positions: positions, indices: indices, maxTriangles: 32})
  var n = m.triangleCount
  var f = 1 / math.tan(math.pi / 6)
  var a = 50 / (1 - 50)
  var clip = mat4x4f(vec4f(f, 0, 0, 0), vec4f(0, f, 0, 0), vec4f(0, 0, a, -1), vec4f(0, 0, -9 * a + a, 9))
  var view = {clip: clip, eye: vec3f(0, 0, 9), cones: 1}
  var cpu = {draw: u32s([0, 1, 0, 0]), drawn: u32s(n)}
  gpuDispatch(mesh.cull, {workgroups: int((m.count + 63) / 64), groups: {Meshlets: m, Culled: cpu}, immediates: view})
  var kept = cpu.draw[0] / 3
  expect kept > n / 3 && kept < n * 0.8 && cpu.draw[1] == 1
  // the same meshlets on the GPU (in another order: each meshlet's place as its invocation gets there)
  var mg = g.group({meshlets: g.storage(m.meshlets), vertices: g.storage(m.vertices), triangles: g.storage(m.triangles), bounds: g.storage(m.bounds)})
  var draw = g.storage(u32s([0, 1, 0, 0]))
  var drawn = g.zeros(4 * n)
  var culling = g.compute({entry: mesh.cull, groups: [mg, g.group({draw: draw, drawn: drawn})]})
  culling.immediates = view
  g.run(culling, m.count)
  var gd = draw.read(u32s(4))
  var gl = drawn.read(u32s(n))
  var mine = []
  var theirs = []
  for i in 0..kept { mine.push(cpu.drawn[i]) theirs.push(gl[i]) }
  expect gd[0] == cpu.draw[0] && gd[1] == 1 && lists.sort(mine) == lists.sort(theirs)
  // and on a device without subgroups (its subgroups workgroup memory's): the same triangles kept
  var pmg = plain.group({meshlets: plain.storage(m.meshlets), vertices: plain.storage(m.vertices), triangles: plain.storage(m.triangles), bounds: plain.storage(m.bounds)})
  var pdraw = plain.storage(u32s([0, 1, 0, 0]))
  var pdrawn = plain.zeros(4 * n)
  var pculling = plain.compute({entry: mesh.cull, groups: [pmg, plain.group({draw: pdraw, drawn: pdrawn})]})
  pculling.immediates = view
  plain.run(pculling, m.count)
  var pl = pdrawn.read(u32s(n))
  var plains = []
  for i in 0..kept { plains.push(pl[i]) }
  expect pdraw.read(u32s(4))[0] == cpu.draw[0] && lists.sort(plains) == lists.sort(mine)
  // the whole mesh, and what the cull left: the same frame
  var shape = g.group({positions: g.storage(positions)})
  var whole = g.render({vertex: wholeVs, fragment: litFs, groups: [shape, g.group({indices: g.storage(indices)})], depth: true})
  whole.immediates = view
  g.frame(0).draw(whole, nil, 3 * n)
  var px = g.pixels()
  var culled = g.render({vertex: culledVs, fragment: litFs, groups: [mg, g.group({drawn: drawn}), shape], depth: true})
  culled.immediates = view
  g.frame(0).drawIndirect(culled, nil, draw, 0)
  var cx = g.pixels()
  var lit = 0
  var same = true
  for i in 0..64 * 64 {
    if px[4 * i] > 0 { lit += 1 }
    for c in 0..4 { if px[4 * i + c] != cx[4 * i + c] { same = false } }
  }
  expect same && lit > 1000
  // and as the CPU draws what its cull left
  var drawnCpu = gpuDraw({vertex: culledVs, fragment: litFs, count: cpu.draw[0], width: 64, height: 64, depth: true, immediates: view,
                          groups: {Meshlets: m, Drawn: {drawn: cpu.drawn}, Shape: {positions: positions}}}).colors[0].levels[0]
  var differ = 0
  for i in 0..64 * 64 * 4 { if math.abs(cx[i] - drawnCpu[i]) > 1 { differ += 1 } }
  expect differ <= 8
  expect err(fn() { g.frame(0).drawIndirect(culled, nil, draw, 4) }).has("a draw's 4 words at 4 of 16 bytes")
}

// and a fragment fn's: a ray down from each pixel, shaded by what it hits
type Sky = {position: vec4f}
gpu vertex fn skyVs(v: VertexIn): Sky {
  var c = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  return {position: vec4f(c[v.index], 0, 1)}
}
gpu fragment fn shadowFs(f: FragmentIn, w: rays.RayScene): vec4f {
  var r: rays.Ray = {origin: vec3f(f.coord.x / 16 - 2, f.coord.y / 16 - 2, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100}
  var h = rays.trace(w, r, 0xff)
  if !h.hit { return vec4f(0, 0, 0, 1) }
  return vec4f(h.u, h.v, rays.occluded(w, r, 1) ? 1 : 0.5, 1)
}

test "ray scenes: a fragment fn traces a ray each pixel, on the GPU as gpuDraw does on the CPU" {
  var scene = rays.scene({instances: [{geometry: rays.geometry([[vec3f(-1.5, -1.5, 0), vec3f(1.5, -1.5, 0), vec3f(0, 1.5, 0)]]), mask: 2}]})
  var p = g.render({vertex: skyVs, fragment: shadowFs, groups: [g.scene(scene)]})
  g.frame(0).draw(p, nil, 3)
  var px = g.pixels()
  var cpu = gpuDraw({vertex: skyVs, fragment: shadowFs, count: 3, width: 64, height: 64, groups: {RayScene: {words: scene.words}}}).colors[0].levels[0]
  var differ = 0
  var lit = 0
  for i in 0..64 * 64 {
    if px[i * 4 + 2] > 0 { lit += 1 }
    for c in 0..4 { if math.abs(px[i * 4 + c] - cpu[i * 4 + c]) > 1 { differ += 1 } }
  }
  expect lit > 900 && lit < 2000 && differ <= 4 && px[(32 * 64 + 32) * 4 + 2] == 128  // (masked out: half blue)
}

// Const parameters: each set of values its own pipeline, without the resources the values rule out
type Out = {vals: storage<list<f32>>}
type Extra = {bias: storage<list<f32>>}
gpu compute(4) fn fill(c: ComputeIn, o: Out, e: Extra, add: const<bool>, k: const<u32>) {
  if c.x >= o.vals.len() { return }
  var v: f32 = c.x * (k + 1)
  if add { o.vals[c.x] = v + e.bias[c.x] } else { o.vals[c.x] = v * 0.5 }
}

test "const parameters: a pipeline for each set of values, as the CPU runs them" {
  var bias = f32s(6)
  for i in 0..6 { bias[i] = i * i }
  for add in [false, true] {
    var out = g.storage(f32s(6))
    var groups = [g.group({vals: out})]
    if add { groups.push(g.group({bias: g.storage(bias)})) }
    var k = g.compute({entry: fill, consts: {add: add, k: 2}, groups: groups})
    g.run(k, 6)
    var cpu = {vals: f32s(6)}
    for i in 0..8 { fill({x: i, y: 0, z: 0, local: i % 4}, cpu, {bias: bias}, add, 2) }
    var back = out.read(nil)
    for i in 0..6 { expect back[i] == cpu.vals[i] }
    expect back[5] == (add ? 15 + 25 : 7.5)
  }
  expect wgslFor(fill, {add: false, k: 2}).groups.len() == 1 && wgslFor(fill, {add: true, k: 2}).groups.len() == 2
  expect err(fn() { g.compute({entry: fill}) }).has("fill takes const add, k")
  // a compile error says where in the gpu fns its line came from
  var e = err(fn() { g.compute({shader: "// mine\nfn gpu_test_idle() \{}\n", entry: idle}) })
  expect e.has("gpu shader: ") && e.has(":1: ") && e.has("gpu_test.fut:241, in gpu fn idle)")
  var w = wgsl(idle)
  expect w.lines.len() == w.wgsl.split("\n").len() - 1 && w.lines[w.lines.len() - 2] == nil  // (its wrapper's)
}

// Derivatives: the GPU's quads of 4 pixels, and gpuQuad's on the CPU, compute the same. Fine ones are exact; a coarse
// one is the quad's first row's or column's, or (WebGPU lets it be) the fine one.
type Full = {position: vec4f, k: f32}
gpu vertex fn fullVs(v: VertexIn): Full {
  var pts = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  return {position: vec4f(pts[v.index], 0, 1), k: 0.5}
}
gpu fragment fn slopeFs(o: Full, f: FragmentIn): vec4f {
  var v = f.coord.x * f.coord.y / 256
  if f.coord.x > 61 { discard }  // the quad at 60 still has its derivatives, from its helpers
  return vec4f(math.dpdxFine(v), math.dpdyFine(v), math.fwidthFine(v) * o.k, math.dpdxCoarse(v))
}

test "derivatives: a fragment's from its quad of pixels, on the GPU as on the CPU" {
  g.frame(0).draw(g.render({vertex: fullVs, fragment: slopeFs}), nil, 3)
  var px = g.pixels()
  var bad = []
  for q in [[10, 20], [32, 40], [0, 62], [60, 6]] {
    var lanes = []
    for i in 0..4 { lanes.push([{position: vec4f(0), k: 0.5}, {coord: vec4f(q[0] + i % 2 + 0.5, q[1] + floor(i / 2) + 0.5, 0, 1), front: true}]) }
    var cpu = gpuQuad(slopeFs, lanes)
    for i in 0..4 {
      var at = ((q[1] + floor(i / 2)) * 64 + q[0] + i % 2) * 4
      var c = cpu[i] == nil ? vec4f(0, 0, 0, 1) : cpu[i]
      for j in 0..3 { if px[at + j] != math.round(c[j] * 255) { bad.push("{q} {i} {j}: {px[at + j]}, {c[j] * 255}") } }
      if cpu[i] != nil && px[at + 3] != math.round(c[3] * 255) && px[at + 3] != math.round(c[0] * 255) { bad.push("{q} {i} coarse: {px[at + 3]}") }
    }
    expect (q[0] == 60) == (cpu[1] == nil && cpu[3] == nil)
  }
  expect bad == []
}

// Textures and samplers: an image (gpu.image) is a texture on the CPU, and g.texture(image) the same on the GPU. load
// is exact, nearest sampling exact away from texels' edges, linear within 2/255; the level sample() picks comes from
// the quad's derivatives, as gpuQuad's on the CPU.
type Raw = {color: texture2d<unfilterable>, depth: texture2d<unfilterable>}
gpu fragment fn rawFs(o: Full, r: Raw, f: FragmentIn): vec4f {
  var x: u32 = f.coord.x / 8
  var y: u32 = f.coord.y / 8
  return vec4f(r.color.load(x, y, 0).xyz, r.depth.load(x % 4, y % 4, 0).x)
}
type Mat = {albedo: texture2d, smooth: sampler}
gpu fragment fn sampledFs(o: Full, m: Mat, f: FragmentIn): vec4f { return m.albedo.sampleLevel(m.smooth, f.coord.xy / 48, 0) }
gpu fragment fn mipFs(o: Full, m: Mat, f: FragmentIn): vec4f {
  var scale = 4.0
  if f.coord.y >= 32 { scale = 3 }  // level 2, and 0.585 of the way from level 1 to 2
  return m.albedo.sample(m.smooth, f.coord.xy * scale / 64)
}
fn checker(w: num, h: num): u8s {
  var px = u8s(w * h * 4)
  for i in 0..w * h { px[i * 4] = (i * 53) % 256 px[i * 4 + 1] = (i * 101 + 7) % 256 px[i * 4 + 2] = (i * 29) % 256 px[i * 4 + 3] = 255 }
  return px
}
fn texelGap(px: u8s, lanes: list, cpu: list): num {  // the largest difference, in 255ths, between drawn and computed pixels
  var worst = 0
  for i in 0..lanes.len() {
    var c = lanes[i][lanes[i].len() - 1].coord
    var at = (floor(c.y) * 64 + floor(c.x)) * 4
    for j in 0..4 { worst = math.max(worst, math.abs(px[at + j] - cpu[i][j] * 255)) }
  }
  return worst
}
fn pixel(x, y): list { return [{position: vec4f(0), k: 0.5}, {coord: vec4f(x + 0.5, y + 0.5, 0, 1), front: true}] }

test "textures: an image goes up, comes back, and loads as on the CPU" {
  var color = gpu.image({width: 8, height: 8, format: "rgba8unorm-srgb", data: checker(8, 8)})
  var depths = f32s(16)
  for i in 0..16 { depths[i] = i / 15 }
  var depth = gpu.image({width: 4, height: 4, format: "r32float", data: depths})
  var tc = g.texture(color)
  var td = g.texture(depth)
  expect tc.read(0, nil) == color.levels[0] && td.read(0, f32s(16)) == depths && td.image().levels[0].len() == 64
  var r = g.group({color: tc, depth: td})
  g.frame(0).draw(g.render({vertex: fullVs, fragment: rawFs, groups: [r]}), nil, 3)
  var px = g.pixels()
  var lanes = []
  for y in 0..64 { for x in 0..64 { lanes.push(pixel(x, y)) } }
  var cpu = []
  for l in lanes { cpu.push(rawFs(l[0], {color: color, depth: depth}, l[1])) }
  expect texelGap(px, lanes, cpu) <= 0.6  // the same, in the frame's bytes (whose rounding may be 0.6 of a byte off)
  expect math.abs(cpu[8 * 64 + 8][0] - math.pow((221 / 255 + 0.055) / 1.055, 2.4)) < 1e-6  // texel (1, 1), from sRGB
  tc.write(u8s(256), 0)
  expect tc.read(0, nil) == u8s(256)
  expect err(fn() { g.texture({width: 4, height: 4, format: "rgb8unorm"}) }).has("format is rgba8unorm, rgba8unorm-srgb")
  expect err(fn() { gpu.image({width: 4, height: 4, data: u8s(60)}) }).has("level 0 of a 4x4 rgba8unorm image is 64 bytes, got 60")
  expect err(fn() { tc.write(u8s(16), 0) }).has("level 0 is 256 bytes, got 16")
  expect err(fn() { g.group({albedo: td, smooth: g.sampler({})}).bindFor({name: "Mat", names: ["albedo", "smooth"], types: ["texture-float", "sampler-filtering"]}) }).has("a r32float texture can't: texture2d<unfilterable>")
  expect err(fn() { g.sampler({filter: "cubic"}) }).has("filter is \"nearest\" or \"linear\", not \"cubic\"")
  tc.free()
  td.free()
}

test "textures: nearest and linear sampling, and each address mode, as on the CPU" {
  var img = gpu.image({width: 4, height: 4, data: checker(4, 4)})
  var tex = g.texture(img)
  var lanes = []
  for y in 0..64 { for x in 0..64 { lanes.push(pixel(x, y)) } }
  for s in [{filter: "nearest", address: "repeat"}, {filter: "linear", address: "repeat"}, {filter: "linear", address: "clamp"}, {filter: "linear", addressU: "mirror", addressV: "repeat"}] {
    g.frame(0).draw(g.render({vertex: fullVs, fragment: sampledFs, groups: [g.group({albedo: tex, smooth: g.sampler(s)})]}), nil, 3)
    var cpu = []
    for l in lanes { cpu.push(sampledFs(l[0], {albedo: img, smooth: s}, l[1])) }
    var gap = texelGap(g.pixels(), lanes, cpu)
    if s.filter == "nearest" { expect gap <= 0.6 } else { expect gap <= 2 }
  }
}

test "textures: sample() picks mip levels from the quad's derivatives, as gpuQuad does on the CPU" {
  var levels = []
  for l in 0..7 {
    var n = math.pow(2, 6 - l)
    var px = u8s(n * n * 4)
    for i in 0..n * n { px[i * 4] = l * 36 px[i * 4 + 1] = 255 - l * 36 px[i * 4 + 2] = (l % 2) * 200 px[i * 4 + 3] = 255 }
    levels.push(px)
  }
  var img = gpu.image({width: 64, height: 64, levels: levels})
  var s = {filter: "nearest", mipmap: "linear", address: "repeat"}
  g.frame(0).draw(g.render({vertex: fullVs, fragment: mipFs, groups: [g.group({albedo: g.texture(img), smooth: g.sampler(s)})]}), nil, 3)
  var px = g.pixels()
  var worst = 0
  for qy in 0..32 { for qx in 0..32 {
    var lanes = []
    for i in 0..4 { lanes.push([{position: vec4f(0), k: 0.5}, {albedo: img, smooth: s}, pixel(qx * 2 + i % 2, qy * 2 + floor(i / 2))[1]]) }
    worst = math.max(worst, texelGap(px, lanes, gpuQuad(mipFs, lanes)))
  } }
  expect worst <= 3  // (the GPU's level within 1/16 of the CPU's)
  expect math.abs(px[0] - 72) <= 1 && math.abs(px[40 * 64 * 4] - (36 + 0.585 * 36)) <= 3
}

// Passes: draws into textures (g.pass), which a later draw samples. A fragment fn's struct of colors goes to the
// targets in order, and its depth to a depth32float texture.
type Layers = {base: vec4f, glow: vec4f, depth: f32}
gpu fragment fn layersFs(o: Full, f: FragmentIn): Layers {
  var d = f.coord.x / 64
  return {base: vec4f(f.coord.x / 16, f.coord.y / 16, 0.25, 1), glow: vec4f(-f.coord.x / 4, f.coord.y * 3.5, d, 1), depth: d}
}
type Far = {color: vec4f, depth: f32}
gpu fragment fn farFs(o: Full, f: FragmentIn): Far { return {color: vec4f(1, 0, 0, 1), depth: 0.99} }
gpu fragment fn baseFs(o: Full, f: FragmentIn): vec4f { return vec4f(f.coord.x / 16, f.coord.y / 16, 0.25, 1) }
type Seen = {base: texture2d<unfilterable>}
gpu fragment fn seenFs(o: Full, s: Seen, f: FragmentIn): vec4f {
  var x: u32 = f.coord.x / 4
  var y: u32 = f.coord.y / 4
  return s.base.load(x, y, 0).zyxw
}
type Readback = {t: texture2d<unfilterable>}
gpu fn readback(r: Readback, x: u32, y: u32): vec4f { return r.t.load(x, y, 0) }

test "passes: a draw into a texture, sampled by the next" {
  var base = g.texture({width: 16, height: 16, format: "rgba8unorm"})
  g.pass({target: base, clear: 0xff0000}).draw(g.render({vertex: fullVs, fragment: baseFs}), nil, 3)
  var drawn = gpu.image({width: 16, height: 16, data: base.read(0, nil)})
  var gap = 0
  for y in 0..16 { for x in 0..16 {
    var cpu = baseFs({position: vec4f(0), k: 0.5}, {coord: vec4f(x + 0.5, y + 0.5, 0, 1), front: true})
    var gpuPx = readback({t: drawn}, x, y)
    for c in 0..4 { gap = math.max(gap, math.abs(gpuPx[c] - cpu[c]) * 255) }
  } }
  expect gap <= 0.6
  g.frame(0).draw(g.render({vertex: fullVs, fragment: seenFs, groups: [g.group({base: base})]}), nil, 3)
  var px = g.pixels()
  var at = (37 * 64 + 21) * 4  // pixel (21, 37): texel (5, 9)
  var want = seenFs({position: vec4f(0), k: 0.5}, {base: drawn}, {coord: vec4f(21.5, 37.5, 0, 1), front: true})
  for c in 0..4 { expect math.abs(px[at + c] - want[c] * 255) <= 0.6 }
}

test "passes: a struct of colors to its targets in order, and depth to a depth32float texture" {
  var a = g.texture({width: 16, height: 16, format: "rgba8unorm"})
  var b = g.texture({width: 16, height: 16, format: "rgba16float"})
  var d = g.texture({width: 16, height: 16, format: "depth32float"})
  var p = g.render({vertex: fullVs, fragment: layersFs, depth: true})
  g.pass({targets: [a, b], depth: d}).draw(p, nil, 3)
  var ia = gpu.image({width: 16, height: 16, data: a.read(0, nil)})
  var ib = gpu.image({width: 16, height: 16, format: "rgba16float", data: b.read(0, nil)})
  var depths = d.read(0, f32s(256))
  var bad = []
  for y in 0..16 { for x in 0..16 {
    var cpu = layersFs({position: vec4f(0), k: 0.5}, {coord: vec4f(x + 0.5, y + 0.5, 0, 1), front: true})
    var ga = readback({t: ia}, x, y)
    var gb = readback({t: ib}, x, y)
    for c in 0..4 { if math.abs(ga[c] - cpu.base[c]) * 255 > 0.6 { bad.push("base {x} {y} {c}") } }
    for c in 0..4 { if math.abs(gb[c] - cpu.glow[c]) > math.abs(cpu.glow[c]) / 1024 { bad.push("glow {x} {y} {c}: {gb[c]} {cpu.glow[c]}") } }
    if depths[y * 16 + x] != cpu.depth { bad.push("depth {x} {y}: {depths[y * 16 + x]} {cpu.depth}") }
  } }
  expect bad == []
  // keep: true draws over what they hold, its depth too: farFs's 0.99 loses to every pixel's, and a new pass's 1
  var far = g.render({vertex: fullVs, fragment: farFs, depth: true})
  g.pass({target: a, depth: d, keep: true}).draw(far, nil, 3)
  expect a.read(0, nil) == ia.levels[0]
  g.pass({target: a, depth: d}).draw(far, nil, 3)
  expect readback({t: gpu.image({width: 16, height: 16, data: a.read(0, nil)})}, 3, 3) == vec4f(1, 0, 0, 1)
  var near = g.render({vertex: fullVs, fragment: baseFs, depth: true})
  g.pass({target: b, clear: 0x000000}).draw(g.render({vertex: fullVs, fragment: baseFs}), nil, 3)  // other formats: their own pipelines
  expect readback({t: gpu.image({width: 16, height: 16, format: "rgba16float", data: b.read(0, nil)})}, 8, 4) == vec4f(8.5 / 16, 4.5 / 16, 0.25, 1)
  // what it says is wrong
  var f = g.pass({target: a})
  expect err(fn() { f.draw(p, nil, 3) }).has("this pipeline's fragment fn returns 2 colors (base, glow), and the pass has 1 target")
  g.frame(0)
  expect err(fn() { f.draw(near, nil, 3) }).has("this frame is over: g.frame() and g.pass() begin another")
  expect err(fn() { g.pass({target: d}) }).has("target 0 is a depth texture: it goes in depth")
  expect err(fn() { g.pass({target: a, depth: b}) }).has("depth is a depth32float texture")
  expect err(fn() { g.pass({targets: [a, g.texture({width: 8, height: 8, format: "rgba8unorm"})]}) }).has("target 1 is 8x8, and target 0 16x16")
  expect err(fn() { g.pass({}) }).has("give it target: a texture, or targets: [textures]")
  expect err(fn() { d.write(f32s(256), 0) }).has("a depth32float texture is drawn into (as a frame's depth), not written")
}

// gpuDraw: a draw rasterized on the CPU as the GPU rasterizes it: which pixels a triangle covers, its varyings
// there, depth and blending. Its picture, set beside the GPU's, differs only where WebGPU lets GPUs differ.
fn differ(a: u8s, b: u8s): map {  // how many pixels differ, and by how much at most
  var px = 0
  var most = 0
  for i in 0..a.len() / 4 {
    var d = 0
    for c in 0..4 { d = math.max(d, math.abs(a[i * 4 + c] - b[i * 4 + c])) }
    if d > 0 { px += 1 }
    most = math.max(most, d)
  }
  return {pixels: px, most: most}
}
type Persp = {position: vec4f, shade: f32, uv: vec2f, corner: u32, flatShade: flat<f32>, straight: linear<f32>}
gpu vertex fn perspVs(v: VertexIn): Persp {
  var pts = [vec2f(-0.8, -0.7), vec2f(0.9, -0.3), vec2f(-0.2, 0.85), vec2f(-1.2, 0.9), vec2f(1.1, 1.2), vec2f(0.3, -1.4)]
  var p = pts[v.index]
  var w = 1 + f32(v.index) * 0.5
  var z = 0.2 + 0.1 * f32(v.index) + 0.3 * f32(v.instance)
  return {position: vec4f(p * w, z * w, w), shade: p.x * 0.25 + 0.25, uv: p * 2, corner: v.index, flatShade: p.y, straight: p.x}
}
gpu fragment fn perspFs(o: Persp, f: FragmentIn): vec4f {
  if f.coord.x < 8 { discard }
  return vec4f(o.shade, f.coord.y / 64 + f32(o.straight) * 0.25, f32(o.corner) * 0.125 + 0.25, f.front ? 0.75 : 0.5)
}
type Ground = {position: vec4f, uv: vec2f}
gpu vertex fn groundVs(v: VertexIn): Ground {
  var xs = [vec2f(-4, 1.2), vec2f(4, 1.2), vec2f(-4, 14), vec2f(4, 14)]
  var p = xs[v.index]  // the ground, 1.5 below the eye, from 1.2 to 14 ahead: its texels shrink up the picture
  return {position: vec4f(p.x * 1.5, -1.5 + p.y * 0.6, 0.5 * p.y, p.y), uv: p * 0.5}
}
gpu fragment fn groundFs(o: Ground, m: Mat, f: FragmentIn): vec4f { return m.albedo.sample(m.smooth, o.uv) }
gpu fragment fn twoFs(o: Persp, f: FragmentIn): Layers { return {base: vec4f(o.shade, 0, 0, 1), glow: vec4f(o.uv, f.coord.z, 1), depth: f.coord.z * 0.5} }

test "gpuDraw: triangles in perspective, discards, flat and linear varyings and facing, as the GPU draws them" {
  var p = g.render({vertex: perspVs, fragment: perspFs})
  g.frame(0x102030).draw(p, nil, 6)
  var cpu = gpuDraw({vertex: perspVs, fragment: perspFs, count: 6, width: 64, height: 64, clear: 0x102030})
  var d = differ(g.pixels(), cpu.colors[0].levels[0])
  expect d.most <= 1 && d.pixels <= 8  // (the GPU's interpolation may round a byte the other way)
  // depth and blending, over two instances
  var both = g.render({vertex: perspVs, fragment: perspFs, depth: true, blend: true})
  g.frame(0).draw(both, nil, 6)
  var depthDrawn = gpuDraw({vertex: perspVs, fragment: perspFs, count: 6, instances: 2, width: 64, height: 64, depth: true, blend: true})
  var one = gpuDraw({vertex: perspVs, fragment: perspFs, count: 6, width: 64, height: 64, depth: true, blend: true})
  expect differ(g.pixels(), one.colors[0].levels[0]).most <= 1
  expect depthDrawn.depth.len() == 4096 && depthDrawn.colors[0].levels[0] == one.colors[0].levels[0]  // the second instance is behind
  var again = gpuDraw({vertex: perspVs, fragment: perspFs, count: 6, into: one, depth: true, blend: true})
  expect again.colors[0].levels[0] == one.colors[0].levels[0]  // into: the same depth, so nothing passes
}

test "gpuDraw: a textured plane going away, its mip levels from each quad's derivatives, as the GPU picks them" {
  var levels = []
  for l in 0..5 {
    var n = math.pow(2, 4 - l)
    var px = u8s(n * n * 4)
    for i in 0..n * n { px[i * 4] = l * 50 px[i * 4 + 1] = 255 - l * 50 px[i * 4 + 2] = ((i + floor(i / n)) % 2) * 80 + 80 px[i * 4 + 3] = 255 }
    levels.push(px)
  }
  var img = gpu.image({width: 16, height: 16, levels: levels})
  var s = {filter: "linear", mipmap: "linear", address: "repeat"}
  var p = g.render({vertex: groundVs, fragment: groundFs, groups: [g.group({albedo: g.texture(img), smooth: g.sampler(s)})], draw: "strip"})
  g.frame(0).draw(p, nil, 4)
  var cpu = gpuDraw({vertex: groundVs, fragment: groundFs, count: 4, draw: "strip", width: 64, height: 64, groups: [{albedo: img, smooth: s}]})
  var d = differ(g.pixels(), cpu.colors[0].levels[0])
  expect d.most <= 4  // (its level within 1/16, and linear filtering within 2/255)
  expect gpuDraw({vertex: groundVs, fragment: groundFs, count: 4, draw: "strip", width: 64, height: 64, groups: {Mat: {albedo: img, smooth: s}}}).colors[0].levels[0] == cpu.colors[0].levels[0]
}

test "gpuDraw: a struct of colors to its targets, and depth, as a pass draws them" {
  var a = g.texture({width: 16, height: 16, format: "rgba8unorm"})
  var b = g.texture({width: 16, height: 16, format: "rgba16float"})
  var d = g.texture({width: 16, height: 16, format: "depth32float"})
  g.pass({targets: [a, b], depth: d}).draw(g.render({vertex: perspVs, fragment: twoFs, depth: true}), nil, 6)
  var cpu = gpuDraw({vertex: perspVs, fragment: twoFs, count: 6, width: 16, height: 16, targets: ["rgba8unorm", "rgba16float"], depth: true})
  expect differ(a.read(0, nil), cpu.colors[0].levels[0]).most <= 1
  var gb = gpu.image({width: 16, height: 16, format: "rgba16float", data: b.read(0, nil)})
  var worst = 0
  for y in 0..16 { for x in 0..16 { var u = readback({t: gb}, x, y) var v = readback({t: cpu.colors[1]}, x, y) for c in 0..4 { worst = math.max(worst, math.abs(u[c] - v[c])) } } }
  expect worst < 0.002
  var gd = d.read(0, f32s(256))
  var most = 0
  for i in 0..256 { most = math.max(most, math.abs(gd[i] - cpu.depth[i])) }
  expect most < 1e-6
  expect err(fn() { gpuDraw({vertex: perspVs, fragment: twoFs, count: 3, width: 4, height: 4}) }).has("twoFs returns 2 colors, and it draws into 1 target")
  expect err(fn() { gpuDraw({vertex: perspVs, fragment: perspFs, count: 3, width: 4, height: 4, draw: "points"}) }).has("draw is \"triangles\" or \"strip\"")
  expect err(fn() { gpuDraw({vertex: perspFs, fragment: perspFs, count: 3, width: 4, height: 4}) }).has("vertex is a gpu vertex fn, got perspFs")
  expect err(fn() { gpuDraw({vertex: groundVs, fragment: groundFs, count: 4, width: 4, height: 4, groups: {}}) }).has("groups has no Mat")
}

// r32uint targets: a fragment fn's u32 colors, whole numbers kept exactly (an id each: a visibility buffer), read
// back by a texture2d<u32>'s load()
type Ids = {id: u32, color: vec4f}
gpu fragment fn idFs(o: Persp, f: FragmentIn): Ids {
  var x: u32 = f.coord.x
  var y: u32 = f.coord.y
  return {id: (o.corner + 1) << 16 | x << 8 | y, color: vec4f(o.shade, 0, 0, 1)}
}
gpu fragment fn idOnlyFs(o: Persp, f: FragmentIn): u32 { return 0xfffffff0 + o.corner }
type IdsSeen = {ids: texture2d<u32>}
gpu fragment fn resolveFs(o: Full, s: IdsSeen, f: FragmentIn): vec4f {
  var x: u32 = f.coord.x / 4
  var y: u32 = f.coord.y / 4
  var id = s.ids.load(x, y, 0)
  var tri: f32 = id >> 16
  var at: f32 = id & 0xffff
  return vec4f(tri * 0.25, at / 65536, s.ids.width(0) / 32, 1)
}

test "r32uint targets: u32 colors kept exactly, read by a texture2d<u32>, as on the CPU" {
  var ids = g.texture({width: 16, height: 16, format: "r32uint"})
  var a = g.texture({width: 16, height: 16, format: "rgba8unorm"})
  var d = g.texture({width: 16, height: 16, format: "depth32float"})
  expect wgsl(idFs).colorTypes == ["u32", "vec4f"] && wgsl(idOnlyFs).colorTypes == ["u32"] && wgsl(perspFs).colorTypes == ["vec4f"]
  var p = g.render({vertex: perspVs, fragment: idFs, depth: true})
  g.pass({targets: [ids, a], depth: d, clear: 0x102030}).draw(p, nil, 6)
  var cpu = gpuDraw({vertex: perspVs, fragment: idFs, count: 6, width: 16, height: 16, targets: ["r32uint", "rgba8unorm"], depth: true, clear: 0x102030})
  var got = ids.read(0, nil)
  expect got == cpu.colors[0].levels[0] && cpu.colors[0].format == "r32uint"
  var words = u32s(got.len() / 4)
  for i in 0..words.len() { words[i] = got[4 * i] | got[4 * i + 1] << 8 | got[4 * i + 2] << 16 | got[4 * i + 3] << 24 }
  var drawn = 0
  var wrong = []
  for i in 0..256 {
    if words[i] == 0 { continue }  // (cleared to 0, not to clear's color)
    drawn += 1
    var tri = words[i] >> 16
    if (words[i] >> 8 & 255) != i % 16 || (words[i] & 255) != floor(i / 16) || (tri != 1 && tri != 4) { wrong.push(i) }
  }
  expect drawn > 32 && drawn < 256 && wrong == []
  expect differ(a.read(0, nil), cpu.colors[1].levels[0]).most <= 1
  var only = g.render({vertex: perspVs, fragment: idOnlyFs})
  g.pass({target: ids}).draw(only, nil, 6)
  var big = gpuDraw({vertex: perspVs, fragment: idOnlyFs, count: 6, width: 16, height: 16, targets: ["r32uint"]})
  var top = ids.read(0, nil)
  var high = 0
  for i in 0..256 { if top[4 * i + 3] == 0xff && top[4 * i] >= 0xf0 { high += 1 } }  // (0xfffffff0 and up: past f32's whole numbers)
  expect top == big.colors[0].levels[0] && high == drawn
  // read back on the GPU, a texel each 4 x 4 pixels
  g.pass({targets: [ids, a], depth: d}).draw(p, nil, 6)
  g.frame(0).draw(g.render({vertex: fullVs, fragment: resolveFs, groups: [g.group({ids: ids})]}), nil, 3)
  var px = g.pixels()
  var img = gpu.image({width: 16, height: 16, format: "r32uint", data: got})
  var bad = []
  for y in 0..64 { for x in 0..64 {
    var want = resolveFs({position: vec4f(0), k: 0.5}, {ids: img}, {coord: vec4f(x + 0.5, y + 0.5, 0, 1), front: true})
    for c in 0..4 { if math.abs(px[(y * 64 + x) * 4 + c] - want[c] * 255) > 0.6 { bad.push("{x} {y} {c}") } }
  } }
  expect bad == []
  // what it says is wrong
  expect err(fn() { g.frame(0).draw(p, nil, 6) }).has("returns a u32, which goes to an r32uint texture (g.pass), not the frame")
  expect err(fn() { g.pass({targets: [a, ids]}).draw(p, nil, 6) }).has("returns its color id as a u32, and its target is rgba8unorm")
  expect err(fn() { g.pass({target: a}).draw(only, nil, 6) }).has("returns its color as a u32, and its target is rgba8unorm")
  expect err(fn() { g.render({vertex: perspVs, fragment: idFs, blend: true}) }).has("idFs returns a u32, which doesn't blend")
  expect err(fn() { g.frame(0).draw(g.render({vertex: fullVs, fragment: resolveFs, groups: [g.group({ids: a})]}), nil, 3) }).has("ids is a texture2d<u32>, an r32uint texture, got rgba8unorm")
  expect err(fn() { g.frame(0).draw(g.render({vertex: fullVs, fragment: seenFs, groups: [g.group({base: ids})]}), nil, 3) }).has("base is a texture2d, and an r32uint texture is a texture2d<u32>")
  expect err(fn() { gpuDraw({vertex: perspVs, fragment: idFs, count: 6, width: 4, height: 4, targets: ["rgba8unorm", "rgba8unorm"]}) }).has("idFs's color 0 is a u32, and its target is rgba8unorm")
  expect err(fn() { gpuDraw({vertex: perspVs, fragment: idOnlyFs, count: 6, width: 4, height: 4, targets: ["r32uint"], blend: true}) }).has("an r32uint target holds whole numbers, which don't blend")
  expect err(fn() { resolveFs({position: vec4f(0), k: 0.5}, {ids: gpu.image({width: 1, height: 1, data: u8s(4)})}, {coord: vec4f(0.5, 0.5, 0, 1), front: true}) }).has("a texture2d<u32> reads an r32uint image")
}

test "record and replay: a frame's draws, drawn again on the CPU" {
  var h = gpu.open({headless: true, width: 32, height: 32}).record(true)
  var levels = []
  for l in 0..5 { var n = math.pow(2, 4 - l) var px = u8s(n * n * 4) for i in 0..n * n { px[i * 4] = l * 50 px[i * 4 + 1] = 255 - l * 50 px[i * 4 + 3] = 255 } levels.push(px) }
  var mat = h.group({albedo: h.texture(gpu.image({width: 16, height: 16, levels: levels})), smooth: h.sampler({filter: "linear", mipmap: "linear", address: "repeat"})})
  var f = h.frame(0x203040)
  f.draw(h.render({vertex: groundVs, fragment: groundFs, groups: [mat], draw: "strip"}), nil, 4)
  f.draw(h.render({vertex: perspVs, fragment: perspFs, depth: true, blend: true}), nil, 6)
  var d = differ(h.pixels(), h.replay().colors[0].levels[0])
  expect d.most <= 4
  h.frame(0).draw(h.render({shader: "@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f \{ return vec4f(0.0); }
@fragment fn fs() -> @location(0) vec4f \{ return vec4f(1.0); }"}), nil, 3)
  expect err(fn() { h.replay() }).has("a WGSL pipeline isn't replayed")
  h.record(false)
}

type DrawArgs = {draw: storage<list<u32>>}
gpu compute(1) fn sixVertices(c: ComputeIn, a: DrawArgs) {
  a.draw[0] = 6
  a.draw[1] = 1
  a.draw[2] = 0
  a.draw[3] = 0
}
gpu fn stripes(uv: vec2f, k: num): vec4f {
  var s = 0.0
  var i = 0.0
  while i < uv.x * 8 { s += k i += 1 }
  return vec4f(uv.x, s, uv.y, 1)
}
test "record and replay: dispatches, passes into textures, paint and drawIndirect, and what each line cost" {
  var h = gpu.open({headless: true, width: 32, height: 32}).record(true)
  var tex = h.texture({width: 32, height: 32})
  var args = h.zeros(16)
  h.dispatch(h.compute({entry: sixVertices, groups: [h.group({draw: args})]}), [1])  // the GPU's draw count
  h.pass({target: tex}).paint(stripes, [0.0625])
  var f = h.frame(0x203040)
  f.draw(h.render({vertex: groundVs, fragment: groundFs, groups: [h.group({albedo: tex, smooth: h.sampler({filter: "linear"})})], draw: "strip"}), nil, 4)
  f.drawIndirect(h.render({vertex: perspVs, fragment: perspFs, depth: true, blend: true}), nil, args, 0)
  var r = h.replay({profile: true})
  expect differ(tex.read(0, nil), r.passes[0].colors[0].levels[0]).most <= 1
  expect differ(h.pixels(), r.colors[0].levels[0]).most <= 4
  var kinds = []
  for x in r.profile { kinds.push(x.kind) }
  expect kinds == ["dispatch", "draw", "draw"]
  var c = r.profile[0].compute
  expect c.name == "sixVertices" && c.invocations == 1 && c.lines.len() == 4
  var d = r.profile[2]
  expect d.vertex.invocations == 6 && d.fragment.invocations == d.fragments && d.fragments > 0 && d.helpers >= 0
  expect d.fragment.lines[0].file.has("gpu_test.fut") && d.fragment.laneFill > 0 && d.fragment.laneFill <= 1
  var shaded = 0
  for n in r.shaded { shaded += n }
  expect shaded == r.profile[1].fragments + d.fragments && r.cost.len() == 32 * 32
  // a frame later: its log starts again, with what the GPU holds read back where it is used
  var f2 = h.frame(0)
  f2.drawIndirect(h.render({vertex: perspVs, fragment: perspFs}), nil, args, 0)
  expect differ(h.pixels(), h.replay().colors[0].levels[0]).most <= 4
  expect h.draws[0].op == "frame"
  // a WGSL dispatch can't run on the CPU: what it set is read back from the GPU, and the replay goes on from there
  var wargs = h.zeros(16)
  h.run(h.compute({shader: "@group(0) @binding(0) var<storage, read_write> d: array<u32>;
@compute @workgroup_size(1) fn main() \{ d[0] = 3u; d[1] = 1u; d[2] = 3u; d[3] = 0u; }", bind: [wargs]}), 1)
  h.frame(0).drawIndirect(h.render({vertex: perspVs, fragment: perspFs}), nil, wargs, 0)
  var r3 = h.replay({profile: true})
  expect differ(h.pixels(), r3.colors[0].levels[0]).most <= 4 && r3.profile[0].vertex.invocations == 3
  h.record(false)
}
test "gpuDispatch and gpuDraw profile: true: each line's work, lane fill, loops and atomics" {
  var xs = f32s(256)
  for i in 0..256 { xs[i] = i }
  var hits = u32s(4)
  var r = gpuDispatch(hotLoop, {workgroups: 4, groups: [{xs: xs, hits: hits}], profile: true})
  expect r.invocations == 256 && r.atomics == 256 && r.conflicts == 240  // 64 lanes a gang, on 4 places
  expect r.loops.len() == 1 && r.loops[0].runs == 256 && r.loops[0].trips["0"] == 32 && r.loops[0].trips["4"] == 128
  expect r.lines[0].laneFill < 1  // the loop's lanes, idle as the others go on
  expect gpuDispatch(hotLoop, {workgroups: 1, groups: [{xs: xs, hits: hits}]}) == nil
}
type HotData = {xs: storage<list<num>>, hits: storage<list<atomic<u32>>>}
gpu compute(64) fn hotLoop(c: ComputeIn, d: HotData) {
  var s = 0.0
  for i in 0..c.x % 8 { s += d.xs[c.x] * 2 }
  d.xs[c.x] = s
  d.hits[c.x % 4].add(1)
}

// Immediates: a few values each draw or run sets, read by every stage of its pipeline. The device's own where it has
// them, else a uniform the draw binds after its groups; on the CPU a plain value.
type Badge = {color: vec4f, at: vec2f, size: f32, id: u32}
type Lamp = {position: vec4f, tint: vec4f}
type Gain = {gain: uniform<vec4f>}
gpu vertex fn badgeVs(v: VertexIn, s: immediate<Badge>): Lamp {
  var corners = [vec2f(-1, -1), vec2f(1, -1), vec2f(-1, 1), vec2f(1, 1)]
  return {position: vec4f(s.at + corners[v.index] * s.size, 0.5, 1), tint: s.color}
}
gpu fragment fn badgeFs(o: Lamp, k: Gain, s: immediate<Badge>): vec4f { return o.tint * k.gain + vec4f(0, 0, f32(s.id) * 0.125, 0) }
gpu vertex fn quadVs(v: VertexIn): Lamp {
  var corners = [vec2f(-1, -1), vec2f(1, -1), vec2f(-1, 1), vec2f(1, 1)]
  return {position: vec4f(corners[v.index], 0.5, 1), tint: vec4f(1)}
}
gpu fragment fn plainFs(o: Lamp, k: immediate<vec4f>): vec4f { return k }
gpu compute(4) fn scaleBy(c: ComputeIn, o: Out, k: immediate<vec2f>) {
  if c.x >= o.vals.len() { return }
  o.vals[c.x] = o.vals[c.x] * k.x + k.y
}

test "immediates: each draw's own values, the device's or a uniform in their place, as on the CPU" {
  var badges = [{color: vec4f(1, 0, 0, 1), at: vec2f(-0.5, -0.5), size: 0.4, id: 1},
               {color: vec4f(0, 1, 0, 1), at: vec2f(0.5, 0.25), size: 0.3, id: 3},
               {color: vec4f(0.5, 0.5, 1, 1), at: vec2f(0, 0), size: 0.2, id: 7}]
  var pics = []
  for own in [true, false] {
    var h = gpu.open({headless: true, width: 32, height: 32, immediates: own}).record(true)
    expect own || h.immMax == 0
    var gain = h.uniformOf(f32s([0.5, 1, 1, 1]))
    var p = h.render({vertex: badgeVs, fragment: badgeFs, groups: [h.group({gain: gain})], draw: "strip"})
    expect p.immediate == "Badge" && p.immSize == 32
    var f = h.frame(0x101010)
    for s in badges { p.immediates = s  f.draw(p, nil, 4) }
    var px = h.pixels()
    expect differ(px, h.replay().colors[0].levels[0]).most <= 1
    pics.push(px)
    h.record(false)
    // a compute pipeline's, between its runs
    var out = h.storage(f32s([1, 2, 3, 4, 5]))
    var k = h.compute({entry: scaleBy, groups: [h.group({vals: out})]})
    k.immediates = vec2f(2, 1)
    h.run(k, 5)
    k.immediates = vec2f(10, 0)
    h.run(k, 5)
    var cpu = {vals: f32s([1, 2, 3, 4, 5])}
    for i in 0..8 { scaleBy({x: i, y: 0, z: 0, local: i % 4}, cpu, vec2f(2, 1)) }
    for i in 0..8 { scaleBy({x: i, y: 0, z: 0, local: i % 4}, cpu, vec2f(10, 0)) }
    var back = out.read(nil)
    for i in 0..5 { expect back[i] == cpu.vals[i] }
    expect back[4] == 110
    // a fragment fn's alone, with no groups
    var solid = h.render({vertex: quadVs, fragment: plainFs, draw: "strip"})
    expect err(fn() { h.frame(0).draw(solid, nil, 4) }).has("this pipeline's fns take an immediate<vec4f>: set p.immediates")
    solid.immediates = vec4f(0.25, 0.5, 0.75, 1)
    h.frame(0).draw(solid, nil, 4)
    var one = h.pixels()
    expect one[0] == 64 && one[1] == 128 && one[2] == 191
    solid.immediates = "blue"
    expect err(fn() { h.frame(0).draw(solid, nil, 4) }).has("gpu draw: immediates: ")
  }
  expect pics[0] == pics[1]
  expect gpuPack(badgeVs, "immediate", badges[1]).bytes() == 32 && gpuUnpack(badgeFs, "immediate", gpuPack(badgeVs, "immediate", badges[1])).id == 3
  expect err(fn() { g.render({vertex: badgeVs, fragment: plainFs}) }).has("badgeVs takes immediate<Badge>, and plainFs immediate<vec4f>")
  expect err(fn() { gpuPack(perspVs, "immediate", 1) }).has("perspVs takes no immediate<T>")
  expect err(fn() { gpuDraw({vertex: badgeVs, fragment: badgeFs, count: 4, width: 4, height: 4, groups: [{gain: vec4f(1)}]}) }).has("badgeVs's s is an immediate<Badge>: give its value in immediates")
}

// Tables of textures: a group's table<texture2d, n>, read by index (bindless). The device's resource table where it has
// them (gpu.open's bindless), else a group of the n textures after the pipeline's groups. Past its textures, a table
// reads as an opaque black 1 x 1 texture, on the CPU too.
type Album = {pics: table<texture2d, 4>, smooth: sampler}
type Leaf = {position: vec4f, uv: vec2f}
gpu vertex fn leafVs(v: VertexIn): Leaf {
  var corners = [vec2f(-1, -1), vec2f(1, -1), vec2f(-1, 1), vec2f(1, 1)]
  var c = corners[v.index]
  return {position: vec4f(c, 0.5, 1), uv: vec2f(c.x * 0.5 + 0.5, 0.5 - c.y * 0.5)}
}
gpu fragment fn leafFs(o: Leaf, a: Album, f: FragmentIn): vec4f {
  var k: u32 = f.coord.x / 7  // 0 to 4: three textures, an empty slot, and one past the table
  var c = a.pics[k].sample(a.smooth, o.uv)
  return vec4f(c.x, c.y, a.pics[k].load(0, 0, 0).z, f32(a.pics[k].width(0)) / 8)
}
gpu fragment fn pickFs(o: Leaf, a: Album, k: immediate<u32>): vec4f { return a.pics[k].sampleLevel(a.smooth, o.uv, 0) }
type Album2 = {pics: table<texture2d, 4>}
gpu fragment fn twoTablesFs(o: Leaf, a: Album, b: Album2): vec4f { return a.pics[0].load(0, 0, 0) + b.pics[0].load(0, 0, 0) }
type Rows = {pics: table<texture2d<unfilterable>, 3>}
type Shelf = {pics: table<texture2d, 1024>, smooth: sampler}
gpu fragment fn shelfFs(o: Leaf, a: Shelf): vec4f { return a.pics[7].sampleLevel(a.smooth, o.uv, 0) }
gpu compute(1) fn peek(c: ComputeIn, r: Rows, o: Out) { o.vals[c.x] = r.pics[c.x].load(0, 0, 0).x + f32(r.pics[c.x].levels()) }

test "tables: a texture by its index, the device's resource table or a group in its place, as on the CPU" {
  var imgs = []
  for i in 0..3 {
    var n = 4 + i * 2
    var px = checker(n, n)
    for t in 0..n * n { px[t * 4] = (px[t * 4] + i * 70) % 256 px[t * 4 + 2] = 40 + i * 90 }
    imgs.push(gpu.image({width: n, height: n, data: px}))
  }
  var nearest = {filter: "nearest", address: "clamp"}
  var pics = []
  for bindless in [false, true] {
    var h = gpu.open({headless: true, width: 35, height: 8, bindless: bindless}).record(true)
    var album = h.group({pics: [h.texture(imgs[0]), h.texture(imgs[1]), h.texture(imgs[2])], smooth: h.sampler(nearest)})
    var p = h.render({vertex: leafVs, fragment: leafFs, groups: [album], draw: "strip"})
    expect p.table.native == h.tables && (bindless || !h.tables)  // (natively Dawn's, behind allow_unsafe_apis; none in browsers yet)
    h.frame(0).draw(p, nil, 4)
    var px = h.pixels()
    expect differ(px, h.replay().colors[0].levels[0]).most == 0
    expect px[(4 * 35 + 30) * 4] == 0 && px[(4 * 35 + 30) * 4 + 3] == 32 && px[(4 * 35 + 23) * 4 + 3] == 32  // (blank: black, 1 wide)
    pics.push(px)
    // and immediates beside it: its table's group, then theirs
    for own in [true, false] {
      var hi = gpu.open({headless: true, width: 8, height: 8, bindless: bindless, immediates: own}).record(true)
      var q = hi.render({vertex: leafVs, fragment: pickFs, groups: [hi.group({pics: [hi.texture(imgs[0]), hi.texture(imgs[2])], smooth: hi.sampler(nearest)})], draw: "strip"})
      var f = hi.frame(0)
      q.immediates = 1
      f.draw(q, nil, 4)
      expect differ(hi.pixels(), hi.replay().colors[0].levels[0]).most == 0 && hi.pixels()[2] == 220
      hi.record(false)
    }
    h.record(false)
    // a compute pipeline's (a group, even where render pipelines have the device's table)
    var rows = h.group({pics: [h.texture(gpu.image({width: 1, height: 1, format: "r32float", data: f32s([5])})), h.texture({width: 2, height: 2, format: "r32float", mips: 2})]})
    var out = h.storage(f32s(3))
    h.run(h.compute({entry: peek, groups: [rows, h.group({vals: out})]}), 3)
    expect out.read(nil) == f32s([6, 2, 1])
    expect err(fn() { h.render({vertex: leafVs, fragment: leafFs, groups: [h.group({pics: [h.texture(imgs[0]), 5], smooth: h.sampler(nearest)})], draw: "strip"}).binds() }).has("a group's pics[1] is a texture (g.texture), got number")
    var five = []
    for i in 0..5 { five.push(h.texture(imgs[0])) }
    expect err(fn() { h.render({vertex: leafVs, fragment: leafFs, groups: [h.group({pics: five, smooth: h.sampler(nearest)})], draw: "strip"}).binds() }).has("a group's pics holds at most 4 textures, got 5")
    expect err(fn() { h.render({vertex: leafVs, fragment: leafFs, groups: [h.group({pics: [h.texture({width: 1, height: 1, format: "r32float"})], smooth: h.sampler(nearest)})], draw: "strip"}).binds() }).has("which filter, and pics[0] is r32float")
  }
  expect pics[0] == pics[1]
  // a table bigger than a stage may bind, where it's a group: said so (the device's table takes it)
  var plain = gpu.open({headless: true, width: 8, height: 8})
  expect plain.sampledMax >= 16
  expect err(fn() { plain.render({vertex: leafVs, fragment: shelfFs, groups: [plain.group({pics: [], smooth: plain.sampler(nearest)})], draw: "strip"}) })
    .has("Shelf.pics, a table of 1024 textures, binds 1025 where the device has no resource tables (one a slot, and a blank one): past the {plain.sampledMax} textures this device lets a stage bind. Make it table<..., {plain.sampledMax - 1}> or smaller")
  var big = gpu.open({headless: true, width: 8, height: 8, bindless: true})
  if big.tables { expect big.render({vertex: leafVs, fragment: shelfFs, groups: [big.group({pics: [], smooth: big.sampler(nearest)})], draw: "strip"}).table.native }
  expect err(fn() { wgsl([leafVs, twoTablesFs]) }).has("a pipeline's fns read one table of textures (the device's one resource table), and these read Album.pics and Album2.pics")
}

gpu fn hashed(x: num): num {  // u32s only: the same bits on every GPU
  var u: u32 = x
  return (u * 2654435761) >> 16
}
test "place: \"auto\" runs map() over a small f32s on the CPU where its fn is exact, the same bits" {
  expect wgsl(bits).exact == "exact" && wgsl(hashed).exact == "exact"
  expect wgsl(collatz).exact == "tolerance" && wgsl(collatz).exactWhy.has("fuse")
  var a = gpu.open({headless: true, width: 64, height: 64, place: "auto", placeBelow: 64})
  var gpuSide = f32s(48)
  for i in 0..48 { gpuSide[i] = i * 977 }
  var cpuSide = gpuSide.slice(0, 48)
  g.map(hashed, gpuSide, [])
  a.map(hashed, cpuSide, [])
  expect a.cpuMaps == 1 && cpuSide == gpuSide
  var bs = f32s([0, 1, 7, 200])
  a.map(bits, bs, [1])
  expect a.cpuMaps == 2 && bs == f32s([bits(0, 1), bits(1, 1), bits(7, 1), bits(200, 1)])
  var ns = f32s(30)
  for i in 0..30 { ns[i] = i + 1 }
  a.map(collatz, ns, [])                          // within tolerance: the GPU's
  var big = f32s(100)
  a.map(hashed, big, [])                          // 100 numbers, not below 64: the GPU's
  var buf = a.storage(f32s([1, 2, 3, 4]))
  a.map(bits, buf, [0])                           // a Buffer stays on the GPU
  buf.free()
  expect a.cpuMaps == 2 && ns[26] == 111
  var vs = f32s([1, 0, 0, 1])
  gpuMap(spin, vs, [math.pi / 4], {threads: 2})   // gpuMap itself: vec2fs, on two threads
  var c = spin(vec2f(0, 1), math.pi / 4)
  expect vs[2] == c.x && vs[3] == c.y
  expect err(fn() { gpuMap(hashed, vs, [1], nil) }).has("takes 0 arguments after x, got 1")
  expect err(fn() { gpuMap(bands, vs, [vec3f(1, 1, 1), 2], nil) }).has("T a num, vec2f or vec4f")
  expect err(fn() { gpu.open({headless: true, place: "tpu"}) }).has("place is")
}

test "map and paint say what is wrong with a gpu fn's shape or args" {
  expect err(fn() { g.map(bands, f32s(4), []) }).has("bands takes and returns num, vec2f or vec4f")
  expect err(fn() { g.map(scale, f32s(4), [1]) }).has("scale takes 2 args after its first parameter, got 1")
  expect err(fn() { g.frame(0).paint(scale, [1, 2]) }).has("takes uv: vec2f")
  expect err(fn() { g.map(err, f32s(4), []) }).has("err is not a gpu fn")
  expect err(fn() { g.map(ink, f32s(4), [1]) }).has("ink takes and returns num, vec2f or vec4f")
  expect err(fn() { g.map(byRow, f32s(4), [1]) }).has("byRow's parameter row is a u32: the GPU takes f32 and vector args")
}
