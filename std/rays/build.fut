// Geometries built by gpu compute fns, so on the GPU (std/gpu's g.runner()) or the CPU (cpu(), gpuDispatch running
// them) the same way, word for word. A runner holds buffers of words and runs a kernel over n invocations:
//
//   r.zeros(words) r.upload(u32s | f32s | u8s): a buffer   r.read(b, at, words): u32s   r.write(b, at, u32s)
//   r.run(name, f, n, groups, args)   r.free(b)   r.local(b): its words on the CPU, or nil
//
// Each kernel's invocation i is c.x + c.y * stride (a big n is a 2D grid of workgroups), and its Args say n, the stride
// and what else it takes. The voxels' octree comes out as rays.geometry builds it; the triangles' BVH is a linear one
// (Karras's: their Morton codes sorted, each inner node's split where they first differ), each leaf one triangle.

pub type Args = {n: u32, stride: u32, a: u32, b: u32, c: u32, d: u32, e: u32, f: u32}

import "std/math" as math

var HEAD = 3  // a geometry's header: 3 vec4s
gpu var HEADER: u32 = 3

// a - b, wrapping (a u32's - gives an f32)
gpu fn minus(a: u32, b: u32): u32 {
  var x: i32 = a
  var y: i32 = b
  var d: i32 = x - y
  var r: u32 = d
  return r
}
// x's low 10 bits, 3 apart (a Morton code's x), and back
gpu fn spread(x: u32): u32 {
  var m: u32 = 0
  var b: u32 = 0
  while b < 10 {
    m = m | (((x >> b) & 1) << (3 * b))
    b = b + 1
  }
  return m
}
gpu fn unspread(m: u32): u32 {
  var x: u32 = 0
  var b: u32 = 0
  while b < 10 {
    x = x | (((m >> (3 * b)) & 1) << b)
    b = b + 1
  }
  return x
}

// ---- prefix sums ----

type ScanTile = {v: workgroup<list<u32>, 256>}
type ScanIn = {data: storage<list<u32>>, sums: storage<list<u32>>}
// each block of 256's exclusive prefix sums, in place, and its total in sums
gpu compute(256) fn scanBlocks(c: ComputeIn, t: ScanTile, s: ScanIn, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  var v: u32 = 0
  if i < im.n { v = s.data[i] }
  t.v[c.local] = v
  workgroupBarrier()
  var off: u32 = 1
  while off < 256 {
    var add: u32 = 0
    if c.local >= off { add = t.v[minus(c.local, off)] }
    workgroupBarrier()
    t.v[c.local] = t.v[c.local] + add
    workgroupBarrier()
    off = off * 2
  }
  if i < im.n {
    var before: u32 = 0
    if c.local > 0 { before = t.v[minus(c.local, 1)] }
    s.data[i] = before
  }
  if c.local == 255 && ((i >> 8) << 8) < im.n { s.sums[i >> 8] = t.v[255] }
}
// each block's sums of the blocks before it added
gpu compute(256) fn scanAdd(c: ComputeIn, s: ScanIn, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i < im.n { s.data[i] = s.data[i] + s.sums[i >> 8] }
}
// b's first n words' exclusive prefix sums, in place (each the sum of those before it)
fn scan(r, b, n: num) {
  if n <= 1 {
    if n == 1 { r.write(b, 0, u32s([0])) }
    return
  }
  var blocks = int((n + 255) / 256)
  var sums = r.zeros(blocks)
  r.run("scanBlocks", scanBlocks, n, [{data: b, sums: sums}], {})
  if blocks > 1 {
    scan(r, sums, blocks)
    r.run("scanAdd", scanAdd, n, [{data: b, sums: sums}], {})
  }
  r.free(sums)
}
fn wordAt(r, b, at: num): num { return r.read(b, at, 1)[0] }

// ---- sorting: keys (and vals beside them) from least, those the same in the order they were, a bit at a time ----

type SplitFlags = {keys: storage<list<u32>>, flags: storage<list<u32>>}
gpu compute(256) fn splitFlags(c: ComputeIn, s: SplitFlags, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  if i == 0 { s.flags[im.n] = 0 }
  s.flags[i] = ((s.keys[i] >> im.a) & 1) == 0 ? 1 : 0
}
type Split = {keys: storage<list<u32>>, vals: storage<list<u32>>, flags: storage<list<u32>>, keys2: storage<list<u32>>, vals2: storage<list<u32>>}
gpu compute(256) fn splitScatter(c: ComputeIn, s: Split, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var k = s.keys[i]
  var at = s.flags[i]  // the zeros before it
  if ((k >> im.a) & 1) != 0 { at = s.flags[im.n] + minus(i, at) }
  s.keys2[at] = k
  s.vals2[at] = s.vals[i]
}
// [keys, vals] sorted by their low bits (the buffers given are freed)
fn sorted(r, keys, vals, n: num, bits: num): list {
  if n <= 1 { return [keys, vals] }
  var flags = r.zeros(n + 1)
  var k2 = r.zeros(n)
  var v2 = r.zeros(n)
  for b in 0..bits {
    r.run("splitFlags", splitFlags, n, [{keys: keys, flags: flags}], {a: b})
    scan(r, flags, n + 1)
    r.run("splitScatter", splitScatter, n, [{keys: keys, vals: vals, flags: flags, keys2: k2, vals2: v2}], {a: b})
    var t = keys
    keys = k2
    k2 = t
    t = vals
    vals = v2
    v2 = t
  }
  r.free(flags)
  r.free(k2)
  r.free(v2)
  return [keys, vals]
}

// ---- voxels: a sparse octree, from the leaves (in Morton order) up, a level at a time ----
// A level's nodes are 4 words each, {key (its Morton code at its level), children (0: one cube of one value), value,
// its children's first (in the level below, once that drops what it gathers)}.

type CellFlags = {cells: storage<list<u32>>, flags: storage<list<u32>>}
gpu fn cellAt(word: u32, k: u32, bytes: u32): u32 { return bytes != 0 ? (word >> ((k & 3) * 8)) & 255 : word }
// for each place (its Morton code i, size im.a, bytes im.b: cells are u8s), whether its cell holds anything
gpu compute(256) fn cellFlags(c: ComputeIn, v: CellFlags, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var k = unspread(i) + im.a * (unspread(i >> 1) + im.a * unspread(i >> 2))
  var w = v.cells[im.b != 0 ? k >> 2 : k]
  v.flags[i] = cellAt(w, k, im.b) != 0 ? 1 : 0
}
type CellLeaves = {cells: storage<list<u32>>, at: storage<list<u32>>, nodes: storage<list<u32>>, box: storage<list<atomic<u32>>>}
gpu compute(256) fn cellLeaves(c: ComputeIn, v: CellLeaves, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var x = unspread(i)
  var y = unspread(i >> 1)
  var z = unspread(i >> 2)
  var k = x + im.a * (y + im.a * z)
  var val = cellAt(v.cells[im.b != 0 ? k >> 2 : k], k, im.b)
  if val == 0 { return }
  var p = 4 * v.at[i]
  v.nodes[p] = i
  v.nodes[p + 2] = val
  v.box[0].min(x)
  v.box[1].min(y)
  v.box[2].min(z)
  v.box[3].max(x + 1)
  v.box[4].max(y + 1)
  v.box[5].max(z + 1)
}
type PointKeys = {points: storage<list<u32>>, keys: storage<list<u32>>, order: storage<list<u32>>}
gpu compute(256) fn pointKeys(c: ComputeIn, v: PointKeys, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  v.keys[i] = spread(v.points[4 * i]) | (spread(v.points[4 * i + 1]) << 1) | (spread(v.points[4 * i + 2]) << 2)
  v.order[i] = i
}
type PointFlags = {points: storage<list<u32>>, keys: storage<list<u32>>, order: storage<list<u32>>, flags: storage<list<u32>>}
// the last of a place's points (the one that wins), if it holds anything
gpu compute(256) fn pointFlags(c: ComputeIn, v: PointFlags, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var last = i + 1 == im.n
  if !last { last = v.keys[i + 1] != v.keys[i] }
  v.flags[i] = last && v.points[4 * v.order[i] + 3] != 0 ? 1 : 0
}
type PointLeaves = {points: storage<list<u32>>, keys: storage<list<u32>>, order: storage<list<u32>>, at: storage<list<u32>>, nodes: storage<list<u32>>, box: storage<list<atomic<u32>>>}
gpu compute(256) fn pointLeaves(c: ComputeIn, v: PointLeaves, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  if v.at[i + 1] == v.at[i] { return }
  var k = v.keys[i]
  var p = 4 * v.at[i]
  v.nodes[p] = k
  v.nodes[p + 2] = v.points[4 * v.order[i] + 3]
  var x = unspread(k)
  var y = unspread(k >> 1)
  var z = unspread(k >> 2)
  v.box[0].min(x)
  v.box[1].min(y)
  v.box[2].min(z)
  v.box[3].max(x + 1)
  v.box[4].max(y + 1)
  v.box[5].max(z + 1)
}
type Heads = {nodes: storage<list<u32>>, flags: storage<list<u32>>}
// whether a node is its parent's first child
gpu compute(256) fn heads(c: ComputeIn, v: Heads, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var head = i == 0
  if !head { head = (v.nodes[4 * minus(i, 1)] >> 3) != (v.nodes[4 * i] >> 3) }
  v.flags[i] = head ? 1 : 0
}
type Parents = {nodes: storage<list<u32>>, heads: storage<list<u32>>, keep: storage<list<u32>>, par: storage<list<u32>>}
// each parent, by its first child: one cube of one value if its 8 children are, else their bits (and its children
// kept), its children's first for now where they start in this level
gpu compute(256) fn parents(c: ComputeIn, v: Parents, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var key = v.nodes[4 * i] >> 3
  if i > 0 {
    if (v.nodes[4 * minus(i, 1)] >> 3) == key { return }
  }
  var first = v.nodes[4 * i + 2]
  var bits: u32 = 0
  var solid = true
  var e = i
  while e < im.n {
    var k = v.nodes[4 * e]
    if (k >> 3) != key { break }
    bits = bits | (1 << (k & 7))
    if v.nodes[4 * e + 1] != 0 || v.nodes[4 * e + 2] != first { solid = false }
    e = e + 1
  }
  if minus(e, i) != 8 { solid = false }
  var p = 4 * v.heads[i]
  v.par[p] = key
  v.par[p + 1] = solid ? 0 : bits
  v.par[p + 2] = solid ? first : 0
  v.par[p + 3] = i
  var q = i
  while q < e {
    v.keep[q] = solid ? 0 : 1
    q = q + 1
  }
}
type Firsts = {par: storage<list<u32>>, at: storage<list<u32>>}
// a parent's children's first, where it lands once its level drops what parents gathered
gpu compute(256) fn firsts(c: ComputeIn, v: Firsts, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var f: u32 = 0
  if v.par[4 * i + 1] != 0 { f = v.at[v.par[4 * i + 3]] }
  v.par[4 * i + 3] = f
}
type Place = {nodes: storage<list<u32>>, at: storage<list<u32>>, words: storage<list<u32>>}
// a level's kept nodes, from im.a (in vec4s), their children's from im.b
gpu compute(256) fn place(c: ComputeIn, v: Place, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var at = v.at[i]
  if v.at[i + 1] == at { return }
  var p = 4 * (im.a + at)
  var ch = v.nodes[4 * i + 1]
  v.words[p] = ch
  v.words[p + 1] = ch == 0 ? 0 : im.b + v.nodes[4 * i + 3]
  v.words[p + 2] = v.nodes[4 * i + 2]
}

// a geometry's header: {kind, structure, root, count}, {lo.xyz, nodes}, {hi.xyz, levels} (lo and hi: their f32s' bits)
fn header(kind: num, structure: num, root: num, count: num, nodes: num, lo, hi, levels: num): u32s {
  var w = u32s(12)
  w[0] = kind
  w[1] = structure
  w[2] = root
  w[3] = count
  for k in 0..3 {
    w[4 + k] = lo == nil ? 0 : lo[k]
    w[8 + k] = hi == nil ? 0 : hi[k]
  }
  w[7] = nodes
  w[11] = levels
  return w
}
fn finished(r, words, size: num, head: u32s, count: num, nodes: num): map {
  r.write(words, 0, head)
  return {buffer: words, size: size, header: head, count: count, nodes: nodes}
}

// voxels {size: 2^levels, cells: u8s | u32s} or {size, points: u32s}, checked: {buffer, size, header, count, nodes}
pub fn voxels(r, size: num, levels: num, cells, points): map {
  var count = 0
  var leaves
  var box = r.upload(u32s([0xffffffff, 0xffffffff, 0xffffffff, 0, 0, 0]))
  if cells != nil {
    var bytes = typeOf(cells) == "u8s" ? 1 : 0
    var total = size * size * size
    var ch = r.upload(cells)
    var flags = r.zeros(total + 1)
    r.run("cellFlags", cellFlags, total, [{cells: ch, flags: flags}], {a: size, b: bytes})
    scan(r, flags, total + 1)
    count = wordAt(r, flags, total)
    leaves = r.zeros(4 * count)
    if count > 0 { r.run("cellLeaves", cellLeaves, total, [{cells: ch, at: flags, nodes: leaves, box: box}], {a: size, b: bytes}) }
    r.free(ch)
    r.free(flags)
  } else {
    var n = points.len() / 4
    var pts = r.upload(points)
    var keys = r.zeros(n)
    var order = r.zeros(n)
    r.run("pointKeys", pointKeys, n, [{points: pts, keys: keys, order: order}], {})
    var s = sorted(r, keys, order, n, 3 * levels)
    keys = s[0]
    order = s[1]
    var flags = r.zeros(n + 1)
    r.run("pointFlags", pointFlags, n, [{points: pts, keys: keys, order: order, flags: flags}], {})
    scan(r, flags, n + 1)
    count = n == 0 ? 0 : wordAt(r, flags, n)
    leaves = r.zeros(4 * count)
    if count > 0 { r.run("pointLeaves", pointLeaves, n, [{points: pts, keys: keys, order: order, at: flags, nodes: leaves, box: box}], {}) }
    for b in [pts, keys, order, flags] { r.free(b) }
  }
  if count == 0 {
    r.free(box)
    r.free(leaves)
    var w = r.zeros(4 * HEAD)
    return finished(r, w, 4 * HEAD, header(3, 2, 0, 0, 0, nil, nil, levels), 0, 0)
  }
  // each level up: its nodes (lv), how many (ms), and where those it keeps land (ats: each one's index once those not
  // kept are gone; the top's one node kept)
  var lv = [leaves]
  var ms = [count]
  var ats = []
  for l in 0..levels {
    var m = ms[l]
    var hs = r.zeros(m + 1)
    r.run("heads", heads, m, [{nodes: lv[l], flags: hs}], {})
    scan(r, hs, m + 1)
    var np = wordAt(r, hs, m)
    var keep = r.zeros(m + 1)
    var par = r.zeros(4 * np)
    r.run("parents", parents, m, [{nodes: lv[l], heads: hs, keep: keep, par: par}], {})
    scan(r, keep, m + 1)
    r.run("firsts", firsts, np, [{par: par, at: keep}], {})
    r.free(hs)
    ats.push(keep)
    lv.push(par)
    ms.push(np)
  }
  ats.push(r.upload(u32s([0, 1])))
  // laid out from the top: the root's level first, then each below
  var start = []
  for l in 0..levels + 1 { start.push(0) }
  var nodes = 0
  var l = levels
  while l >= 0 {
    start[l] = HEAD + nodes
    nodes += l == levels ? 1 : wordAt(r, ats[l], ms[l])
    l -= 1
  }
  var size4 = 4 * (HEAD + nodes)
  var words = r.zeros(size4)
  for k in 0..levels + 1 {
    r.run("place", place, ms[k], [{nodes: lv[k], at: ats[k], words: words}], {a: start[k], b: k > 0 ? start[k - 1] : 0})
  }
  var bx = r.read(box, 0, 6)
  var lo = []
  var hi = []
  for k in 0..3 {
    lo.push(f32Bits(bx[k]))
    hi.push(f32Bits(bx[3 + k]))
  }
  for b in lv { r.free(b) }
  for b in ats { r.free(b) }
  r.free(box)
  return finished(r, words, size4, header(3, 2, HEAD, count, nodes, lo, hi, levels), count, nodes)
}

// ---- triangles: a linear BVH ----

type Box = {lo: vec3f, hi: vec3f}
gpu fn orderly(x: num): u32 {  // an f32's bits, in its order as a u32
  var b = f32Bits(x)
  return (b & 0x80000000) != 0 ? b ^ 0xffffffff : b | 0x80000000
}
type TriBoxes = {pos: storage<list<num>>, idx: storage<list<u32>>, boxes: storage<list<num>>, bounds: storage<list<atomic<u32>>>}
gpu fn corner(t: TriBoxes, i: u32): vec3f { return vec3f(t.pos[3 * i], t.pos[3 * i + 1], t.pos[3 * i + 2]) }
// each triangle's box, and the bounds of their centres (twice: lo + hi)
gpu compute(256) fn triBoxes(c: ComputeIn, t: TriBoxes, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var a = corner(t, t.idx[3 * i])
  var b = corner(t, t.idx[3 * i + 1])
  var d = corner(t, t.idx[3 * i + 2])
  var lo = vec3f(math.min(a.x, math.min(b.x, d.x)), math.min(a.y, math.min(b.y, d.y)), math.min(a.z, math.min(b.z, d.z)))
  var hi = vec3f(math.max(a.x, math.max(b.x, d.x)), math.max(a.y, math.max(b.y, d.y)), math.max(a.z, math.max(b.z, d.z)))
  var p = 6 * i
  t.boxes[p] = lo.x
  t.boxes[p + 1] = lo.y
  t.boxes[p + 2] = lo.z
  t.boxes[p + 3] = hi.x
  t.boxes[p + 4] = hi.y
  t.boxes[p + 5] = hi.z
  var q = lo + hi
  t.bounds[0].min(orderly(q.x))
  t.bounds[1].min(orderly(q.y))
  t.bounds[2].min(orderly(q.z))
  t.bounds[3].max(orderly(q.x))
  t.bounds[4].max(orderly(q.y))
  t.bounds[5].max(orderly(q.z))
}
type TriCodes = {boxes: storage<list<num>>, keys: storage<list<u32>>, order: storage<list<u32>>}
gpu fn cell10(q: num, lo: u32, scale: u32): u32 {
  var v: u32 = math.min(math.max((q - f32FromBits(lo)) * f32FromBits(scale), 0), 1023)
  return v
}
// each triangle's centre's Morton code, 10 bits a side across the bounds (from im.a, b, c; times im.d, e, f)
gpu compute(256) fn triCodes(c: ComputeIn, t: TriCodes, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var p = 6 * i
  var x = cell10(t.boxes[p] + t.boxes[p + 3], im.a, im.d)
  var y = cell10(t.boxes[p + 1] + t.boxes[p + 4], im.b, im.e)
  var z = cell10(t.boxes[p + 2] + t.boxes[p + 5], im.c, im.f)
  t.keys[i] = spread(x) | (spread(y) << 1) | (spread(z) << 2)
  t.order[i] = i
}
type Karras = {keys: storage<list<u32>>, kids: storage<list<u32>>, inner: storage<list<u32>>, leaf: storage<list<u32>>}
// how alike leaves i and j are: their codes' bits alike from the top, then their indices' (-1: no j)
gpu fn alike(k: Karras, n: i32, i: i32, j: i32): i32 {
  if j < 0 || j >= n { return -1 }
  var a = k.keys[i]
  var b = k.keys[j]
  if a == b {
    var iu: u32 = i
    var ju: u32 = j
    var z: i32 = countLeadingZeros(iu ^ ju)
    return 32 + z
  }
  var z2: i32 = countLeadingZeros(a ^ b)
  return z2
}
// inner node i: the leaves it spans (i one end), where they split, its children (a leaf's index | 2^31), and their
// records (each node's place: the root 0, inner node i's children 2i + 1 and 2i + 2)
gpu compute(256) fn karras(c: ComputeIn, k: Karras, im: immediate<Args>) {
  var iu = c.x + c.y * im.stride
  if iu >= im.n { return }
  var i: i32 = iu
  var n: i32 = im.a
  var d: i32 = alike(k, n, i, i + 1) > alike(k, n, i, i - 1) ? 1 : -1
  var least = alike(k, n, i, i - d)
  var most: i32 = 2
  while alike(k, n, i, i + most * d) > least { most = most * 2 }
  var l: i32 = 0
  var t: i32 = most >> 1
  while t >= 1 {
    if alike(k, n, i, i + (l + t) * d) > least { l = l + t }
    t = t >> 1
  }
  var j = i + l * d
  var own = alike(k, n, i, j)
  var s: i32 = 0
  var sh: u32 = 1
  var one: i32 = 1
  while true {
    var step: i32 = (l + (one << sh) - 1) >> sh
    if alike(k, n, i, i + (s + step) * d) > own { s = s + step }
    if step <= 1 { break }
    sh = sh + 1
  }
  var g = i + s * d + math.min(d, 0)
  var gu: u32 = g
  var g1: u32 = g + 1
  if math.min(i, j) == g {
    k.kids[2 * iu] = gu | 0x80000000
    k.leaf[gu] = 2 * iu + 1
  } else {
    k.kids[2 * iu] = gu
    k.inner[gu] = 2 * iu + 1
  }
  if math.max(i, j) == g + 1 {
    k.kids[2 * iu + 1] = g1 | 0x80000000
    k.leaf[g1] = 2 * iu + 2
  } else {
    k.kids[2 * iu + 1] = g1
    k.inner[g1] = 2 * iu + 2
  }
}
type Refit = {kids: storage<list<u32>>, boxes: storage<list<num>>, order: storage<list<u32>>, ibox: storage<list<num>>, done: storage<list<u32>>}
gpu fn boxAt(r: Refit, leaf: bool, k: u32): Box {
  var p = 6 * k
  if leaf {
    p = 6 * r.order[k]
    return {lo: vec3f(r.boxes[p], r.boxes[p + 1], r.boxes[p + 2]), hi: vec3f(r.boxes[p + 3], r.boxes[p + 4], r.boxes[p + 5])}
  }
  return {lo: vec3f(r.ibox[p], r.ibox[p + 1], r.ibox[p + 2]), hi: vec3f(r.ibox[p + 3], r.ibox[p + 4], r.ibox[p + 5])}
}
// pass im.a: each inner node whose children's boxes are known by now (in a pass before), its box around them
gpu fn ready(r: Refit, kid: u32, pass: u32): bool {
  if (kid & 0x80000000) != 0 { return true }
  var d = r.done[kid]
  return d != 0 && d < pass
}
gpu compute(256) fn refit(c: ComputeIn, r: Refit, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  if r.done[i] != 0 { return }
  var ka = r.kids[2 * i]
  var kb = r.kids[2 * i + 1]
  if !ready(r, ka, im.a) || !ready(r, kb, im.a) { return }
  var a = boxAt(r, (ka & 0x80000000) != 0, ka & 0x7fffffff)
  var b = boxAt(r, (kb & 0x80000000) != 0, kb & 0x7fffffff)
  var p = 6 * i
  r.ibox[p] = math.min(a.lo.x, b.lo.x)
  r.ibox[p + 1] = math.min(a.lo.y, b.lo.y)
  r.ibox[p + 2] = math.min(a.lo.z, b.lo.z)
  r.ibox[p + 3] = math.max(a.hi.x, b.hi.x)
  r.ibox[p + 4] = math.max(a.hi.y, b.hi.y)
  r.ibox[p + 5] = math.max(a.hi.z, b.hi.z)
  r.done[i] = im.a
}
type Inner = {inner: storage<list<u32>>, ibox: storage<list<num>>, words: storage<list<u32>>}
// inner node i at its record: {lo, its children's address}, {hi, 0}
gpu compute(256) fn putInner(c: ComputeIn, v: Inner, im: immediate<Args>) {
  var i = c.x + c.y * im.stride
  if i >= im.n { return }
  var p = 4 * (HEADER + 2 * v.inner[i])
  var b = 6 * i
  v.words[p] = f32Bits(v.ibox[b])
  v.words[p + 1] = f32Bits(v.ibox[b + 1])
  v.words[p + 2] = f32Bits(v.ibox[b + 2])
  v.words[p + 3] = HEADER + 2 * (2 * i + 1)
  v.words[p + 4] = f32Bits(v.ibox[b + 3])
  v.words[p + 5] = f32Bits(v.ibox[b + 4])
  v.words[p + 6] = f32Bits(v.ibox[b + 5])
}
type Leaves = {leaf: storage<list<u32>>, order: storage<list<u32>>, boxes: storage<list<num>>, pos: storage<list<num>>, idx: storage<list<u32>>, words: storage<list<u32>>}
gpu fn vertex(v: Leaves, i: u32): vec3f { return vec3f(v.pos[3 * i], v.pos[3 * i + 1], v.pos[3 * i + 2]) }
// leaf k (the k-th triangle in code order) at its record, {lo, its triangle's address}, {hi, 1}, and its triangle at
// im.a + 3k: {a, its index}, {b - a}, {c - a}
gpu compute(256) fn putLeaf(c: ComputeIn, v: Leaves, im: immediate<Args>) {
  var k = c.x + c.y * im.stride
  if k >= im.n { return }
  var t = v.order[k]
  var p = 4 * (HEADER + 2 * v.leaf[k])
  var b = 6 * t
  v.words[p] = f32Bits(v.boxes[b])
  v.words[p + 1] = f32Bits(v.boxes[b + 1])
  v.words[p + 2] = f32Bits(v.boxes[b + 2])
  v.words[p + 3] = im.a + 3 * k
  v.words[p + 4] = f32Bits(v.boxes[b + 3])
  v.words[p + 5] = f32Bits(v.boxes[b + 4])
  v.words[p + 6] = f32Bits(v.boxes[b + 5])
  v.words[p + 7] = 1
  var a = vertex(v, v.idx[3 * t])
  var e1 = vertex(v, v.idx[3 * t + 1]) - a
  var e2 = vertex(v, v.idx[3 * t + 2]) - a
  var q = 4 * (im.a + 3 * k)
  v.words[q] = f32Bits(a.x)
  v.words[q + 1] = f32Bits(a.y)
  v.words[q + 2] = f32Bits(a.z)
  v.words[q + 3] = t
  v.words[q + 4] = f32Bits(e1.x)
  v.words[q + 5] = f32Bits(e1.y)
  v.words[q + 6] = f32Bits(e1.z)
  v.words[q + 8] = f32Bits(e2.x)
  v.words[q + 9] = f32Bits(e2.y)
  v.words[q + 10] = f32Bits(e2.z)
  v.words[q + 11] = t  // (its cluster 0, its index there its own)
}

fn unorderly(u: num): num { return f32FromBits((u & 0x80000000) != 0 ? u ^ 0x80000000 : u ^ 0xffffffff) }
fn round32(x: num): num { return f32FromBits(f32Bits(x)) }

// n triangles, positions (f32s, 3 each) and indices (u32s, 3 a triangle, each a position's), checked: {buffer, size,
// header, count, nodes}
pub fn triangles(r, positions: f32s, indices: u32s, n: num): map {
  if n == 0 {
    var w = r.zeros(4 * HEAD)
    return finished(r, w, 4 * HEAD, header(1, 1, 0, 0, 0, nil, nil, 0), 0, 0)
  }
  var pos = r.upload(positions)
  var idx = r.upload(indices)
  var boxes = r.upload(f32s(6 * n))
  var bounds = r.upload(u32s([0xffffffff, 0xffffffff, 0xffffffff, 0, 0, 0]))
  r.run("triBoxes", triBoxes, n, [{pos: pos, idx: idx, boxes: boxes, bounds: bounds}], {})
  var nodes = 2 * n - 1
  var triAt = HEAD + 2 * nodes
  var size = 4 * (triAt + 3 * n)
  var words = r.zeros(size)
  var leaf = r.zeros(n)
  var order
  var root
  if n == 1 {
    order = r.zeros(1)
    root = r.read(boxes, 0, 6)
  } else {
    var bw = r.read(bounds, 0, 6)
    var im = {}
    var names = ["a", "b", "c", "d", "e", "f"]
    for k in 0..3 {
      var lo = unorderly(bw[k])
      var ext = round32(unorderly(bw[3 + k]) - lo)
      im[names[k]] = f32Bits(lo)
      im[names[3 + k]] = f32Bits(ext > 0 ? round32(1024 / ext) : 0)
    }
    var keys = r.zeros(n)
    order = r.zeros(n)
    r.run("triCodes", triCodes, n, [{boxes: boxes, keys: keys, order: order}], im)
    var s = sorted(r, keys, order, n, 30)
    keys = s[0]
    order = s[1]
    var kids = r.zeros(2 * (n - 1))
    var inner = r.zeros(n - 1)
    r.run("karras", karras, n - 1, [{keys: keys, kids: kids, inner: inner, leaf: leaf}], {a: n})
    var ibox = r.upload(f32s(6 * (n - 1)))
    var done = r.zeros(n - 1)
    var pass = 1
    var finishedAt = 0
    while finishedAt == 0 {
      for k in 0..4 {
        r.run("refit", refit, n - 1, [{kids: kids, boxes: boxes, order: order, ibox: ibox, done: done}], {a: pass})
        pass += 1
      }
      finishedAt = wordAt(r, done, 0)
      if pass > n + 8 { throw "rays.build: a BVH's boxes never reached its root" }
    }
    r.run("putInner", putInner, n - 1, [{inner: inner, ibox: ibox, words: words}], {})
    root = r.read(ibox, 0, 6)
    for b in [keys, kids, inner, ibox, done] { r.free(b) }
  }
  r.run("putLeaf", putLeaf, n, [{leaf: leaf, order: order, boxes: boxes, pos: pos, idx: idx, words: words}], {a: triAt})
  for b in [pos, idx, boxes, bounds, leaf, order] { r.free(b) }
  return finished(r, words, size, header(1, 1, HEAD, n, nodes, root.slice(0, 3), root.slice(3, 6), 0), n, nodes)
}

// ---- a runner on the CPU: each kernel's workgroups by gpuDispatch ----

class Cpu {
  fn zeros(words: num) { return u32s(words < 1 ? 1 : words) }
  fn upload(data) {
    if typeOf(data) != "u8s" { return data.slice(0, data.len()) }
    var w = u32s(int((data.len() + 3) / 4))
    for i in 0..data.len() { w[i >> 2] = w[i >> 2] | (data[i] << (8 * (i & 3))) }
    return w
  }
  fn run(name: str, f, n: num, groups: list, args: map) {
    if n == 0 { return }
    var wgs = int((n + 255) / 256)
    var x = wgs < 65535 ? wgs : 65535
    var im = {n: n, stride: 256 * x, a: 0, b: 0, c: 0, d: 0, e: 0, f: 0}
    for k in args.keys() { im[k] = args[k] }
    gpuDispatch(f, {workgroups: [x, int((wgs + x - 1) / x), 1], groups: groups, immediates: im})
  }
  fn read(b, at: num, words: num): u32s {
    var out = u32s(words)
    for i in 0..words { out[i] = typeOf(b) == "u32s" ? b[at + i] : f32Bits(b[at + i]) }
    return out
  }
  fn write(b, at: num, data: u32s) { for i in 0..data.len() { b[at + i] = data[i] } }
  fn free(b) {}
  fn local(b) { return b }
}
// a runner building on the CPU, as the GPU does: rays.build(rays.cpu(), ...)
pub fn cpu() { return Cpu() }
