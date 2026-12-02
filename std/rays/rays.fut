// Ray scenes: rays traced through geometry, by gpu fns, so on the GPU and on the CPU the same way. A scene's words (a
// u32s; on the GPU a storage buffer) hold its geometries, the instances placing them, and a tree over the instances:
//
//   type Shots = {rays: storage<list<rays.Ray>>, ts: storage<list<num>>}
//   gpu compute(64) fn shoot(c: ComputeIn, s: rays.RayScene, o: Shots) {
//     var h = rays.trace(s, o.rays[c.x], 0xff)
//     o.ts[c.x] = h.hit ? h.t : -1
//   }
//
// with g.scene(words) (std/gpu) its group on the GPU, and {words} on the CPU, where rays.trace(s, ray, mask) also traces
// one from plain code.
//
// The words, as vec4s (4 words; an address is a vec4's index):
//  - a scene's: a header {FUTS, version, the top's root, its instances}; its geometries' words, each once; each instance
//    {its world-to-object rows (3 vec4s of f32s), {its geometry's start, mask, id, index}}; then the top's nodes, each
//    {lo.xyz, first}, {hi.xyz, count} (count 0: inner, its children at first and first + 2; else a leaf of count
//    instances from first).
//  - a geometry's, its addresses its own (from its start): a header {kind, structure, root, count}, {lo.xyz, nodes},
//    {hi.xyz, levels}. Triangles (kind 1) in a BVH (structure 1): its nodes as the top's, a leaf's items triangles, each
//    {a.xyz, its index}, {b - a, its cluster}, {c - a, its index in that cluster}. Voxels (kind 3) in a sparse octree (structure 2), its cube 0 to 2^levels on
//    each side: its nodes, each {children, first, value, 0}, children a bit for each of its 8 octants holding anything
//    (bit 1 x, 2 y, 4 z: the upper half), their nodes together from first in that order; children 0: its cube all one
//    value (a voxel, or 8 the same gathered into one).
// A walk reads only these, so a better structure changes its builder and its walk here, and nothing else.
import "std/math" as math
import "./build.fut" as builder

// A ray from origin along dir (not normalized: t counts dirs), hitting things from max(tmin, 0) to tmax
pub type Ray = {origin: vec3f, dir: vec3f, tmin: f32, tmax: f32}
// the nearest thing a ray hits (a miss: t tmax, the rest 0). A triangle's: front its corners counter-clockwise seen
// from the ray, in its geometry's space, u and v its b's and c's weights, tri its index there. A voxel's: where the ray
// enters its cube from outside, u and v across the side it enters by, tri its value, front true. instance: its index in
// the scene, id its own; cluster: the triangle's cluster in its geometry (of clusters: its index in them; of meshlets:
// the meshlet's), local its index there (a geometry of triangles alone: cluster 0, local tri; a voxel's both 0);
// normal: in the world, of length 1
pub type RayHit = {hit: bool, t: f32, u: f32, v: f32, front: bool, instance: u32, id: u32, tri: u32, cluster: u32, local: u32, normal: vec3f}
// a scene's words, a gpu fn's group
pub type RayScene = {words: storage<list<u32>>}

// the kinds of geometry a walk knows, as bits: traceOnly(s, ray, mask, TRIANGLES) walks only triangles
pub gpu var TRIANGLES: u32 = 1
pub gpu var VOXELS: u32 = 2
pub gpu var ALL: u32 = 3
gpu var MAGIC: u32 = 0x53545546  // "FUTS"
gpu var VERSION: u32 = 2

// the nearest thing ray hits in s, of the instances whose mask shares a bit with mask (0xff: all)
pub gpu fn trace(s: RayScene, ray: Ray, mask: u32): RayHit { return walk(s, ray, mask, false, ALL) }
// whether ray hits anything in s (of those instances): the first found
pub gpu fn occluded(s: RayScene, ray: Ray, mask: u32): bool { return walk(s, ray, mask, true, ALL).hit }
// trace and occluded walking only kinds of geometry (TRIANGLES, VOXELS: a smaller walk), passing others by
pub gpu fn traceOnly(s: RayScene, ray: Ray, mask: u32, kinds: const<u32>): RayHit { return walk(s, ray, mask, false, kinds) }
pub gpu fn occludedOnly(s: RayScene, ray: Ray, mask: u32, kinds: const<u32>): bool { return walk(s, ray, mask, true, kinds).hit }

// the nearest hit so far, its normal in its geometry's space (n) and its instance's address (at)
type Hit = {hit: bool, t: f32, u: f32, v: f32, front: bool, instance: u32, id: u32, tri: u32, cluster: u32, local: u32, n: vec3f, at: u32}

gpu fn word(s: RayScene, a: u32, k: u32): u32 { return s.words[a * 4 + k] }
gpu fn vec(s: RayScene, a: u32): vec3f {
  var i = a * 4
  return vec3f(f32FromBits(s.words[i]), f32FromBits(s.words[i + 1]), f32FromBits(s.words[i + 2]))
}
gpu fn row(s: RayScene, a: u32): vec4f { return vec4f(vec(s, a), f32FromBits(s.words[a * 4 + 3])) }
gpu fn away(d: f32): f32 { return d > -1e-20 && d < 1e-20 ? (d < 0 ? -1e-20 : 1e-20) : d }  // (no direction's part 0)
gpu fn inverse(d: vec3f): vec3f { return vec3f(1 / away(d.x), 1 / away(d.y), 1 / away(d.z)) }
// where the ray o + t / inv enters the box lo to hi between near and far, or -1; and which side's plane it enters by
// (0 x, 1 y, 2 z)
gpu fn cube(lo: vec3f, hi: vec3f, o: vec3f, inv: vec3f, near: f32, far: f32): vec2f {
  var a = (lo - o) * inv
  var b = (hi - o) * inv
  var n = vec3f(math.min(a.x, b.x), math.min(a.y, b.y), math.min(a.z, b.z))
  var f = vec3f(math.max(a.x, b.x), math.max(a.y, b.y), math.max(a.z, b.z))
  var t0 = math.max(math.max(n.x, n.y), math.max(n.z, near))
  var t1 = math.min(math.min(f.x, f.y), math.min(f.z, far))
  var axis: f32 = n.x >= n.y && n.x >= n.z ? 0 : n.y >= n.z ? 1 : 2
  return vec2f(t0 <= t1 ? t0 : -1, axis)
}
gpu fn box(s: RayScene, a: u32, o: vec3f, inv: vec3f, near: f32, far: f32): f32 { return cube(vec(s, a), vec(s, a + 1), o, inv, near, far).x }

gpu fn walk(s: RayScene, ray: Ray, mask: u32, anyHit: const<bool>, kinds: const<u32>): RayHit {
  var b: Hit = {hit: false, t: ray.tmax, u: 0, v: 0, front: false, instance: 0, id: 0, tri: 0, cluster: 0, local: 0, n: vec3f(0), at: 0}
  if s.words.len() >= 4 && s.words[0] == MAGIC && s.words[1] == VERSION && s.words[3] != 0 {
    var o = ray.origin
    var d = ray.dir
    var tmin = math.max(ray.tmin, 0)
    var inv = inverse(d)
    var stack = u32s(64)
    stack[0] = s.words[2]
    var top: i32 = 1  // (i32: a u32's - gives an f32)
    while top > 0 {
      top -= 1
      var na = stack[top]
      if box(s, na, o, inv, tmin, b.t) < 0 { continue }
      var first = word(s, na, 3)
      var count = word(s, na + 1, 3)
      if count != 0 {  // its instances: the ray in each's geometry's space (t the same: dir isn't normalized)
        var k: u32 = 0
        while k < count {
          var m = first + 4 * k
          k += 1
          if (word(s, m + 3, 1) & mask) == 0 { continue }
          var r0 = row(s, m)
          var r1 = row(s, m + 1)
          var r2 = row(s, m + 2)
          var mo = vec3f(r0.xyz.dot(o) + r0.w, r1.xyz.dot(o) + r1.w, r2.xyz.dot(o) + r2.w)
          var md = vec3f(r0.xyz.dot(d), r1.xyz.dot(d), r2.xyz.dot(d))
          var gb = word(s, m + 3, 0)
          var kind = word(s, gb, 0)
          var structure = word(s, gb, 1)
          if (kinds & TRIANGLES) != 0 && kind == 1 && structure == 1 { b = triangles(s, b, m, gb, mo, md, tmin, anyHit) }
          else if (kinds & VOXELS) != 0 && kind == 3 && structure == 2 { b = voxels(s, b, m, gb, mo, md, tmin, anyHit) }
          if anyHit && b.hit { return hitOf(s, b, anyHit) }
        }
        continue
      }
      var tl = box(s, first, o, inv, tmin, b.t)
      var tr = box(s, first + 2, o, inv, tmin, b.t)
      if top + 2 > 64 { break }  // (deeper than any tree scene() makes)
      if tl >= 0 && tr >= 0 {  // both: the farther first, so the nearer comes off the stack next
        var lnear = tl <= tr
        stack[top] = lnear ? first + 2 : first
        stack[top + 1] = lnear ? first : first + 2
        top += 2
      } else if tl >= 0 {
        stack[top] = first
        top += 1
      } else if tr >= 0 {
        stack[top] = first + 2
        top += 1
      }
    }
  }
  return hitOf(s, b, anyHit)
}
// the hit, its normal in the world: by its instance's world-to-object rows' transpose, then of length 1
gpu fn hitOf(s: RayScene, b: Hit, anyHit: const<bool>): RayHit {
  var wn = vec3f(0)
  if b.hit && !anyHit {
    var r0 = vec(s, b.at)
    var r1 = vec(s, b.at + 1)
    var r2 = vec(s, b.at + 2)
    var n = b.n
    wn = vec3f(r0.x * n.x + r1.x * n.y + r2.x * n.z, r0.y * n.x + r1.y * n.y + r2.y * n.z, r0.z * n.x + r1.z * n.y + r2.z * n.z)
    var len = wn.length()
    if len > 0 { wn = wn / len }
  }
  return {hit: b.hit, t: b.t, u: b.u, v: b.v, front: b.front, instance: b.instance, id: b.id, tri: b.tri, cluster: b.cluster, local: b.local, normal: wn}
}

// an instance's (at m) geometry of triangles in a BVH (from gb), the ray (mo, md) in its space: Moller and Trumbore's
// test of each triangle in each leaf the ray reaches, nearer nodes first
gpu fn triangles(s: RayScene, h: Hit, m: u32, gb: u32, mo: vec3f, md: vec3f, tmin: f32, anyHit: const<bool>): Hit {
  var b = h
  var inv = inverse(md)
  var stack = u32s(64)
  stack[0] = gb + word(s, gb, 2)
  var top: i32 = 1
  while top > 0 {
    top -= 1
    var na = stack[top]
    if box(s, na, mo, inv, tmin, b.t) < 0 { continue }
    var first = gb + word(s, na, 3)
    var count = word(s, na + 1, 3)
    if count != 0 {
      var j: u32 = 0
      while j < count {
        var ta = first + 3 * j
        j += 1
        var a = vec(s, ta)
        var e1 = vec(s, ta + 1)
        var e2 = vec(s, ta + 2)
        var p = md.cross(e2)
        var det = e1.dot(p)
        if det > -1e-30 && det < 1e-30 { continue }
        var id = 1 / det
        var sa = mo - a
        var u = sa.dot(p) * id
        if u < 0 || u > 1 { continue }
        var q = sa.cross(e1)
        var v = md.dot(q) * id
        if v < 0 || u + v > 1 { continue }
        var t = e2.dot(q) * id
        if !(t > tmin && t < b.t) { continue }
        b = {hit: true, t: t, u: u, v: v, front: det > 0, instance: word(s, m + 3, 3), id: word(s, m + 3, 2), tri: word(s, ta, 3), cluster: word(s, ta + 1, 3), local: word(s, ta + 2, 3), n: e1.cross(e2), at: m}
        if anyHit { return b }
      }
      continue
    }
    var tl = box(s, first, mo, inv, tmin, b.t)
    var tr = box(s, first + 2, mo, inv, tmin, b.t)
    if top + 2 > 64 { break }
    if tl >= 0 && tr >= 0 {
      var lnear = tl <= tr
      stack[top] = lnear ? first + 2 : first
      stack[top + 1] = lnear ? first : first + 2
      top += 2
    } else if tl >= 0 {
      stack[top] = first
      top += 1
    } else if tr >= 0 {
      stack[top] = first + 2
      top += 1
    }
  }
  return b
}

// an instance's geometry of voxels in a sparse octree: each node's cube from its place (x, y, z at 10 bits each) and
// level, its octants the ray enters nearer first; a cube of one value hit where the ray enters it (from outside: a ray
// from inside one leaves it freely), u and v there across the side it enters by
gpu fn voxels(s: RayScene, h: Hit, m: u32, gb: u32, mo: vec3f, md: vec3f, tmin: f32, anyHit: const<bool>): Hit {
  var b = h
  var inv = inverse(md)
  var sa = u32s(80)  // each node's address, place and level
  var sc = u32s(80)
  var sl = i32s(80)
  var ca = u32s(8)  // a node's octants the ray enters, farthest first
  var cc = u32s(8)
  var ct = f32s(8)
  sa[0] = gb + word(s, gb, 2)
  var levels: i32 = word(s, gb + 2, 3)
  sl[0] = levels
  var top: i32 = 1
  while top > 0 {
    top -= 1
    var a = sa[top]
    var c = sc[top]
    var l = sl[top]
    var one: u32 = 1
    var ul: u32 = l
    var size: f32 = one << ul
    var lo = vec3f(c & 1023, (c >> 10) & 1023, (c >> 20) & 1023)
    var hit = cube(lo, lo + vec3f(size), mo, inv, tmin, b.t)
    var t = hit.x
    if t < 0 { continue }
    var children = word(s, a, 0)
    if children == 0 {
      if !(t > tmin && t < b.t) { continue }
      var axis = hit.y
      var at = mo + md * t - lo
      var dd = axis == 0 ? md.x : axis == 1 ? md.y : md.z
      var sgn: f32 = dd > 0 ? -1 : 1
      var n = vec3f(axis == 0 ? sgn : 0, axis == 1 ? sgn : 0, axis == 2 ? sgn : 0)
      var u = (axis == 0 ? at.y : at.x) / size
      var v = (axis == 2 ? at.y : at.z) / size
      b = {hit: true, t: t, u: u, v: v, front: true, instance: word(s, m + 3, 3), id: word(s, m + 3, 2), tri: word(s, a, 2), cluster: 0, local: 0, n: n, at: m}
      if anyHit { return b }
      continue
    }
    var first = gb + word(s, a, 1)
    var half = (one << ul) >> 1
    var k: i32 = 0
    var o: u32 = 0
    while o < 8 {
      var oc = o
      o += 1
      if ((children >> oc) & 1) == 0 { continue }
      var cx = (c & 1023) + (oc & 1) * half
      var cy = ((c >> 10) & 1023) + ((oc >> 1) & 1) * half
      var cz = ((c >> 20) & 1023) + ((oc >> 2) & 1) * half
      var clo = vec3f(cx, cy, cz)
      var tt = cube(clo, clo + vec3f(half), mo, inv, tmin, b.t).x
      if tt < 0 { continue }
      var j = k
      k += 1
      while j > 0 && ct[j - 1] < tt {
        ct[j] = ct[j - 1]
        ca[j] = ca[j - 1]
        cc[j] = cc[j - 1]
        j -= 1
      }
      ct[j] = tt
      ca[j] = first + countOneBits(children & ((0xffffffff << oc) ^ 0xffffffff))  // (those before it)
      cc[j] = cx | (cy << 10) | (cz << 20)
    }
    if top + k > 80 { break }
    var j: i32 = 0
    while j < k {
      sa[top] = ca[j]
      sc[top] = cc[j]
      sl[top] = l - 1
      top += 1
      j += 1
    }
  }
  return b
}

// ---- building scenes, in the levels GPUs trace them in ----
// A geometry (rays.geometry: a bottom level, a BLAS) of triangles, or of clusters (rays.cluster: up to 256 triangles
// each, built once and gathered quickly, as CLASes are), or of voxels; and a scene (rays.scene: the top level, a TLAS)
// of instances placing geometries. Trees split by the surface area heuristic over 16 bins (or, prefer: "build", at the
// middle of their centers), below sahDepth at the median, so a path down stays within a walk's stack of 64.
var HEAD = 3          // a geometry's header: 3 vec4s
var BINS = 16
var MAX_CLUSTER = 256  // triangles in a cluster (a CLAS's most)
var MAX_LEVELS = 10    // a geometry of voxels is at most 1024 on a side
var BIG = 1e39         // (past any f32)
var serial = 0         // each geometry's own number (a scene's key: which geometries, where)

fn round32(x: num): num { return f32FromBits(f32Bits(x)) }
fn finite(x: num): bool { return x - x == 0 }

// A tree over n items, each's box (lo, hi) and center (c), 3 numbers each: its nodes in the order made, node 0 the root
// and a node's two children made together (first and first + 1), each a box and, a leaf, count items from first of
// order (the items, each leaf's together)
class Tree {
  var lo
  var hi
  var c
  var order
  var nlo
  var nhi
  var first
  var count
  var nodes = 0
  var leaf = 1
  var sah = true
  var sahDepth = 32
  fn init(lo: f64s, hi: f64s, c: f64s, n: num, leaf: num, sah: bool, sahDepth: num) {
    self.lo = lo
    self.hi = hi
    self.c = c
    self.leaf = leaf
    self.sah = sah
    self.sahDepth = sahDepth
    self.order = u32s(n)
    for i in 0..n { self.order[i] = i }
    var most = n < 1 ? 1 : 2 * n
    self.nlo = f64s(3 * most)
    self.nhi = f64s(3 * most)
    self.first = u32s(most)
    self.count = u32s(most)
    if n > 0 {
      self.nodes = 1
      self.build(0, 0, n, 0)
    }
  }
  fn build(at: num, begin: num, end: num, depth: num) {
    var lo = self.lo
    var hi = self.hi
    var c = self.c
    var order = self.order
    var b0 = BIG
    var b1 = BIG
    var b2 = BIG
    var B0 = -BIG
    var B1 = -BIG
    var B2 = -BIG
    var c0 = BIG
    var c1 = BIG
    var c2 = BIG
    var C0 = -BIG
    var C1 = -BIG
    var C2 = -BIG
    for i in begin..end {
      var k = 3 * order[i]
      if lo[k] < b0 { b0 = lo[k] }
      if lo[k + 1] < b1 { b1 = lo[k + 1] }
      if lo[k + 2] < b2 { b2 = lo[k + 2] }
      if hi[k] > B0 { B0 = hi[k] }
      if hi[k + 1] > B1 { B1 = hi[k + 1] }
      if hi[k + 2] > B2 { B2 = hi[k + 2] }
      if c[k] < c0 { c0 = c[k] }
      if c[k + 1] < c1 { c1 = c[k + 1] }
      if c[k + 2] < c2 { c2 = c[k + 2] }
      if c[k] > C0 { C0 = c[k] }
      if c[k + 1] > C1 { C1 = c[k + 1] }
      if c[k + 2] > C2 { C2 = c[k + 2] }
    }
    self.nlo[3 * at] = b0
    self.nlo[3 * at + 1] = b1
    self.nlo[3 * at + 2] = b2
    self.nhi[3 * at] = B0
    self.nhi[3 * at + 1] = B1
    self.nhi[3 * at + 2] = B2
    var n = end - begin
    if n <= self.leaf {
      self.first[at] = begin
      self.count[at] = n
      return
    }
    var axis = 0
    var cl = c0
    var ext = C0 - c0
    if C1 - c1 > ext { axis = 1 cl = c1 ext = C1 - c1 }
    if C2 - c2 > ext { axis = 2 cl = c2 ext = C2 - c2 }
    var mid = begin
    if ext > 0 && depth < self.sahDepth && self.sah {  // the cheapest of the 15 places between 16 bins: each side's area times its count
      var bl = f64s(3 * BINS)
      var bh = f64s(3 * BINS)
      var counts = u32s(BINS)
      for b in 0..BINS { for k in 0..3 { bl[3 * b + k] = BIG bh[3 * b + k] = -BIG } }
      for i in begin..end {
        var k = 3 * order[i]
        var b = floor((c[k + axis] - cl) / ext * BINS)
        if b > BINS - 1 { b = BINS - 1 }
        counts[b] += 1
        for j in 0..3 {
          if lo[k + j] < bl[3 * b + j] { bl[3 * b + j] = lo[k + j] }
          if hi[k + j] > bh[3 * b + j] { bh[3 * b + j] = hi[k + j] }
        }
      }
      var right = f64s(BINS)
      var al = f64s(3)
      var ah = f64s(3)
      for j in 0..3 { al[j] = BIG ah[j] = -BIG }
      var cnt = 0
      var b = BINS - 1
      while b > 0 {
        for j in 0..3 {
          if bl[3 * b + j] < al[j] { al[j] = bl[3 * b + j] }
          if bh[3 * b + j] > ah[j] { ah[j] = bh[3 * b + j] }
        }
        cnt += counts[b]
        right[b] = area(al, ah) * cnt
        b -= 1
      }
      for j in 0..3 { al[j] = BIG ah[j] = -BIG }
      cnt = 0
      var best = BIG
      var split = -1
      for s in 0..BINS - 1 {
        for j in 0..3 {
          if bl[3 * s + j] < al[j] { al[j] = bl[3 * s + j] }
          if bh[3 * s + j] > ah[j] { ah[j] = bh[3 * s + j] }
        }
        cnt += counts[s]
        var cost = area(al, ah) * cnt + right[s + 1]
        if cnt > 0 && cnt < n && cost < best { best = cost split = s + 1 }
      }
      if split > 0 {  // those in the bins before split first
        var i = begin
        var j = end
        while true {
          while i < j && binOf(c[3 * order[i] + axis], cl, ext) < split { i += 1 }
          while i < j && binOf(c[3 * order[j - 1] + axis], cl, ext) >= split { j -= 1 }
          if i >= j { break }
          var t = order[i]
          order[i] = order[j - 1]
          order[j - 1] = t
          i += 1
          j -= 1
        }
        mid = i
      }
    } else if ext > 0 && depth < self.sahDepth {  // the middle of the centers
      var m = cl + ext / 2
      var i = begin
      var j = end
      while true {
        while i < j && c[3 * order[i] + axis] < m { i += 1 }
        while i < j && c[3 * order[j - 1] + axis] >= m { j -= 1 }
        if i >= j { break }
        var t = order[i]
        order[i] = order[j - 1]
        order[j - 1] = t
        i += 1
        j -= 1
      }
      mid = i
    }
    if mid == begin || mid == end {  // the median, along the axis
      mid = begin + floor(n / 2)
      select(order, c, axis, begin, end, mid)
    }
    var f = self.nodes
    self.nodes += 2
    self.first[at] = f
    self.count[at] = 0
    self.build(f, begin, mid, depth + 1)
    self.build(f + 1, mid, end, depth + 1)
  }
}
fn binOf(x: num, cl: num, ext: num): num {
  var b = floor((x - cl) / ext * BINS)
  return b > BINS - 1 ? BINS - 1 : b
}
fn area(lo: f64s, hi: f64s): num {
  if !(lo[0] <= hi[0]) { return 0 }
  var x = hi[0] - lo[0]
  var y = hi[1] - lo[1]
  var z = hi[2] - lo[2]
  return x * y + y * z + z * x
}
// order[begin..end) arranged so the item at k is the one there in order of center along axis, those before it no
// further along, those after no nearer (Hoare's selection)
fn select(order: u32s, c: f64s, axis: num, begin: num, end: num, k: num) {
  var l = begin
  var h = end - 1
  while l < h {
    var pivot = c[3 * order[floor((l + h) / 2)] + axis]
    var i = l
    var j = h
    while i <= j {
      while c[3 * order[i] + axis] < pivot { i += 1 }
      while c[3 * order[j] + axis] > pivot { j -= 1 }
      if i <= j {
        var t = order[i]
        order[i] = order[j]
        order[j] = t
        i += 1
        j -= 1
      }
    }
    if k <= j { h = j } else if k >= i { l = i } else { break }
  }
}
// node i of tree t as words at w[p..p + 8): {lo.xyz, first}, {hi.xyz, count}
fn putNode(w: u32s, p: num, t: Tree, i: num, first: num) {
  for k in 0..3 {
    w[p + k] = f32Bits(t.nlo[3 * i + k])
    w[p + 4 + k] = f32Bits(t.nhi[3 * i + k])
  }
  w[p + 3] = first
  w[p + 7] = t.count[i]
}
// a geometry's header: {kind, structure, root, count}, {lo.xyz, nodes}, {hi.xyz, levels}
fn putHead(w: u32s, kind: num, structure: num, root: num, count: num, nodes: num, lo, hi, levels: num) {
  w[0] = kind
  w[1] = structure
  w[2] = root
  w[3] = count
  for k in 0..3 {
    w[4 + k] = lo == nil ? 0 : f32Bits(lo[k])
    w[8 + k] = hi == nil ? 0 : f32Bits(hi[k])
  }
  w[7] = nodes
  w[11] = levels
}
fn geometryOf(words: u32s, kind: str, structure: str, count: num, nodes: num, clusters: num): map {
  serial += 1
  var g = {kind: kind, structure: structure, words: words, nodes: nodes, serial: serial}
  if kind == "voxels" { g.voxels = count } else { g.triangles = count }
  if clusters > 0 { g.clusters = clusters }
  return g
}

fn pointOf(p, what: str, out: f64s, at: num) {
  if typeOf(p) != "vec3f" { throw "{what} is a vec3f, got {typeOf(p)}" }
  for k in 0..3 {
    if !finite(p[k]) { throw "{what} isn't finite" }
    out[at + k] = p[k]
  }
}
// triangles: a list ([a, b, c] or {a, b, c}, vec3fs), or {positions: f32s (x y z each), indices: u32s (3 a triangle;
// left out: the positions' own order)}: 9 numbers each
fn trianglesOf(m, fname: str): f64s {
  var w = "{fname}: "
  if typeOf(m) == "list" {
    var t = f64s(9 * m.len())
    for i in 0..m.len() {
      var x = m[i]
      if typeOf(x) == "list" && x.len() == 3 {
        for k in 0..3 { pointOf(x[k], w + "a triangle's corner", t, 9 * i + 3 * k) }
      } else if typeOf(x) == "map" {
        pointOf(x.a, w + "a triangle's a", t, 9 * i)
        pointOf(x.b, w + "a triangle's b", t, 9 * i + 3)
        pointOf(x.c, w + "a triangle's c", t, 9 * i + 6)
      } else { throw "{w}a triangle is [a, b, c] or \{a, b, c}, its corners vec3fs, got {typeOf(x)}" }
    }
    return t
  }
  var pos = typeOf(m) == "map" ? m.positions : nil
  if typeOf(pos) != "f32s" || pos.len() % 3 != 0 { throw "{w}triangles are a list of them ([a, b, c] or \{a, b, c}), or \{positions: f32s (x, y, z each), indices: u32s}, got {typeOf(m)}" }
  var nv = pos.len() / 3
  for i in 0..pos.len() { if !finite(pos[i]) { throw "{w}positions[{i}] isn't finite" } }
  var ix = m.indices
  if ix != nil && typeOf(ix) != "u32s" { throw "{w}indices are a u32s, got {typeOf(ix)}" }
  var n = ix == nil ? nv : ix.len()
  if n % 3 != 0 { throw "{w}indices are 3 a triangle, and there are {n}" }
  var t = f64s(3 * n)
  for j in 0..n {
    var i = ix == nil ? j : ix[j]
    if i >= nv { throw "{w}index {i} is past the {nv} positions" }
    for k in 0..3 { t[3 * j + k] = pos[3 * i + k] }
  }
  return t
}
// prefer: "trace" (the default: a tree rays walk quickest) or "build" (one made quickly)
fn preferBuild(d: map, fname: str): bool {
  var p = d.prefer
  if p != nil && p != "trace" && p != "build" { throw "{fname}: prefer is \"trace\" or \"build\", not {p}" }
  var s = d.structure
  if s != nil && s != "bvh" { throw "{fname}: a geometry of triangles is a bvh (its structure), not {s}" }
  return p == "build"
}

// a geometry's (or cluster's) words: its triangles (t, 9 numbers each) in a BVH
fn buildTriangles(t: f64s, kind: num, fast: bool): map {
  var n = t.len() / 9
  var lo = f64s(3 * n)
  var hi = f64s(3 * n)
  var c = f64s(3 * n)
  for k in 0..n {
    for a in 0..3 {
      var p = t[9 * k + a]
      var q = t[9 * k + 3 + a]
      var r = t[9 * k + 6 + a]
      lo[3 * k + a] = math.min(p, math.min(q, r))
      hi[3 * k + a] = math.max(p, math.max(q, r))
      c[3 * k + a] = (p + q + r) / 3
    }
  }
  var tree = Tree(lo, hi, c, n, 4, !fast, kind == 2 ? 8 : 32)
  var triAt = HEAD + 2 * tree.nodes
  var w = u32s(4 * (triAt + 3 * n))
  var some = tree.nodes > 0
  putHead(w, kind, 1, some ? HEAD : 0, n, tree.nodes, some ? tree.nlo.slice(0, 3) : nil, some ? tree.nhi.slice(0, 3) : nil, 0)
  for i in 0..tree.nodes {
    var f = tree.first[i]
    putNode(w, 4 * (HEAD + 2 * i), tree, i, tree.count[i] > 0 ? triAt + 3 * f : HEAD + 2 * f)
  }
  for j in 0..n {
    var k = tree.order[j]
    var p = 4 * (triAt + 3 * j)
    for a in 0..3 {
      var x = t[9 * k + a]
      w[p + a] = f32Bits(x)
      w[p + 4 + a] = f32Bits(t[9 * k + 3 + a] - x)  // (each rounded once: as the f32 subtraction)
      w[p + 8 + a] = f32Bits(t[9 * k + 6 + a] - x)
    }
    w[p + 3] = k
    w[p + 11] = k  // (cluster 0, w[p + 7]: one of clusters gets its own)
  }
  return {words: w, nodes: tree.nodes}
}
// a geometry of clusters: a top over their boxes, each leaf a cluster's root, their nodes and triangles after it (each
// cluster's moved: its addresses from where it lands, its triangles numbered after the clusters' before it, or, by
// sources, as the mesh numbers them; each its cluster's index and its own there)
fn buildClusters(cs: list, fast: bool, sources): map {
  var nc = cs.len()
  var triFirst = u32s(nc)
  var tris = 0
  var items = []  // the clusters with triangles
  for i in 0..nc {
    triFirst[i] = tris
    tris += cs[i][3]
    if cs[i][2] != 0 { items.push(i) }
  }
  var ni = items.len()
  var lo = f64s(3 * ni)
  var hi = f64s(3 * ni)
  var c = f64s(3 * ni)
  for j in 0..ni {
    var w = cs[items[j]]
    for k in 0..3 {
      lo[3 * j + k] = f32FromBits(w[4 + k])
      hi[3 * j + k] = f32FromBits(w[8 + k])
      c[3 * j + k] = (lo[3 * j + k] + hi[3 * j + k]) / 2
    }
  }
  var top = Tree(lo, hi, c, ni, 1, !fast, 24)
  var at = HEAD + 2 * top.nodes
  var base = u32s(nc)
  for i in 0..nc {
    base[i] = at
    at += cs[i].len() / 4
  }
  var w = u32s(4 * at)
  var nodes = top.nodes
  for i in 0..nc {  // each cluster, moved
    var cw = cs[i]
    var p = 4 * base[i]
    for k in 0..cw.len() { w[p + k] = cw[k] }
    for j in 0..cw[7] { w[p + 4 * (HEAD + 2 * j) + 3] += base[i] }
    var triAt = HEAD + 2 * cw[7]
    for j in 0..cw[3] {
      var q = p + 4 * (triAt + 3 * j)
      w[q + 3] = sources == nil ? w[q + 3] + triFirst[i] : sources[triFirst[i] + w[q + 11]]
      w[q + 7] = i
    }
    nodes += cw[7]
  }
  for i in 0..top.nodes {
    var p = 4 * (HEAD + 2 * i)
    if top.count[i] > 0 {  // a cluster: its root, as moved
      var ci = items[top.order[top.first[i]]]
      var r = 4 * (base[ci] + cs[ci][2])
      for k in 0..8 { w[p + k] = w[r + k] }
    } else { putNode(w, p, top, i, HEAD + 2 * top.first[i]) }
  }
  var some = top.nodes > 0
  putHead(w, 1, 1, some ? HEAD : 0, tris, nodes, some ? top.nlo.slice(0, 3) : nil, some ? top.nhi.slice(0, 3) : nil, 0)
  return {words: w, nodes: nodes, triangles: tris}
}

// x, y and z's bits interleaved (x's first), each below 2^10
var SPREAD = spreadTable()
fn spreadTable(): u32s {
  var s = u32s(1024)
  for x in 0..1024 {
    var m = 0
    for i in 0..MAX_LEVELS { m = m | (((x >> i) & 1) << (3 * i)) }
    s[x] = m
  }
  return s
}
fn morton(x: num, y: num, z: num): num { return SPREAD[x] | (SPREAD[y] << 1) | (SPREAD[z] << 2) }
// the order of keys (each below 2^32) from least, those the same in the order given (a radix sort, 8 bits at a time)
fn sortedOrder(keys: u32s): u32s {
  var n = keys.len()
  var order = u32s(n)
  for i in 0..n { order[i] = i }
  var other = u32s(n)
  for pass in 0..4 {
    var shift = 8 * pass
    var at = u32s(257)
    for i in 0..n { at[((keys[i] >> shift) & 255) + 1] += 1 }
    for b in 0..256 { at[b + 1] += at[b] }
    for i in 0..n {
      var k = order[i]
      var b = (keys[k] >> shift) & 255
      other[at[b]] = k
      at[b] += 1
    }
    var t = order
    order = other
    other = t
  }
  return order
}
// {voxels: {size, cells: u8s | u32s (size^3, x fastest, then y, then z; 0 empty) | points: u32s (x, y, z, value each)}}:
// a geometry's words, its voxels in a sparse octree built from the bottom up, a level at a time: each node's place (its
// Morton code at its level), whether it is one cube of one value, and its children's first in the level below; 8
// octants of one value gathered into one; the levels then laid out from the top down
// voxels {size, cells | points}, checked: {size, levels, cells, points}
fn voxelsOf(vx, fname: str): map {
  if typeOf(vx) != "map" { throw "{fname}: voxels is \{size, cells} or \{size, points}, got {typeOf(vx)}" }
  var sz = vx.size
  if typeOf(sz) != "number" { throw "{fname}: voxels' size is a number, got {typeOf(sz)}" }
  var levels = 0
  while levels < MAX_LEVELS && (1 << levels) < sz { levels += 1 }
  if (1 << levels) != sz { throw "{fname}: voxels' size is a power of 2 from 1 to 1024, got {sz}" }
  var n = sz
  if vx.cells != nil {
    var cells = vx.cells
    if typeOf(cells) != "u8s" && typeOf(cells) != "u32s" { throw "{fname}: voxels' cells are a u8s or u32s, got {typeOf(cells)}" }
    if cells.len() != n * n * n { throw "{fname}: voxels' cells are size^3 ({n * n * n}), got {cells.len()}" }
    return {size: n, levels: levels, cells: cells}
  }
  if vx.points != nil {
    var p = vx.points
    if typeOf(p) != "u32s" || p.len() % 4 != 0 { throw "{fname}: voxels' points are a u32s, x, y, z and value each, got {typeOf(p)}" }
    for i in 0..p.len() / 4 {
      var x = p[4 * i]
      var y = p[4 * i + 1]
      var z = p[4 * i + 2]
      if x >= n || y >= n || z >= n { throw "{fname}: voxel ({x}, {y}, {z}) is outside size {n}" }
    }
    return {size: n, levels: levels, points: p}
  }
  throw "{fname}: voxels is \{size, cells: u8s | u32s} or \{size, points: u32s}"
}
fn buildVoxels(vx): map {
  var vo = voxelsOf(vx, "rays.geometry")
  var levels = vo.levels
  var n = vo.size
  var codes = []
  var vals = []
  if vo.cells != nil {
    var cells = vo.cells
    var i = 0
    for z in 0..n {
      for y in 0..n {
        for x in 0..n {
          var v = cells[i]
          if v != 0 { codes.push(morton(x, y, z)) vals.push(v) }
          i += 1
        }
      }
    }
  } else {
    var p = vo.points
    for i in 0..p.len() / 4 {
      codes.push(morton(p[4 * i], p[4 * i + 1], p[4 * i + 2]))
      vals.push(p[4 * i + 3])
    }
  }
  var keys = u32s(codes)
  var order = sortedOrder(keys)
  // the leaves, by place: the last of a place's wins, and an empty one (value 0) is none
  var lk = []
  var lv = []
  var j = 0
  while j < order.len() {
    var k = keys[order[j]]
    var v = vals[order[j]]
    j += 1
    while j < order.len() && keys[order[j]] == k {
      v = vals[order[j]]
      j += 1
    }
    if v != 0 { lk.push(k) lv.push(v) }
  }
  var count = lk.len()
  var lo = nil
  var hi = nil
  if count > 0 {
    lo = f64s([BIG, BIG, BIG])
    hi = f64s([-BIG, -BIG, -BIG])
    for i in 0..count {
      var x = 0
      var y = 0
      var z = 0
      for b in 0..MAX_LEVELS {
        x = x | (((lk[i] >> (3 * b)) & 1) << b)
        y = y | (((lk[i] >> (3 * b + 1)) & 1) << b)
        z = z | (((lk[i] >> (3 * b + 2)) & 1) << b)
      }
      if x < lo[0] { lo[0] = x }
      if y < lo[1] { lo[1] = y }
      if z < lo[2] { lo[2] = z }
      if x + 1 > hi[0] { hi[0] = x + 1 }
      if y + 1 > hi[1] { hi[1] = y + 1 }
      if z + 1 > hi[2] { hi[2] = z + 1 }
    }
  }
  // each level, from the leaves up: its nodes' keys, children (0: one cube of value), values and children's first
  var ks = [lk]
  var chs = [u32s(count)]
  var vs = [lv]
  var fs = [u32s(count)]
  for l in 0..levels {
    var k = ks[l]
    var ch = chs[l]
    var v = vs[l]
    var m = k.len()
    var keep = u32s(m)  // 1: kept (not gathered into its parent)
    var pk = []
    var pch = []
    var pv = []
    var pf = []  // (the first's index in this level, before it drops what its parents gather)
    var i = 0
    while i < m {
      var key = k[i] >> 3
      var e = i
      var bits = 0
      while e < m && (k[e] >> 3) == key {
        bits = bits | (1 << (k[e] & 7))
        e += 1
      }
      var solid = e - i == 8
      for q in i..e { if ch[q] != 0 || v[q] != v[i] { solid = false } }
      pk.push(key)
      if solid {
        pch.push(0)
        pv.push(v[i])
        pf.push(0)
      } else {
        pch.push(bits)
        pv.push(0)
        pf.push(i)
        for q in i..e { keep[q] = 1 }
      }
      i = e
    }
    var at = u32s(m + 1)  // each node's index once those not kept are gone
    for q in 0..m { at[q + 1] = at[q] + keep[q] }
    var nk = []
    var nch = []
    var nv = []
    var nf = []
    for q in 0..m {
      if keep[q] == 1 {
        nk.push(k[q])
        nch.push(ch[q])
        nv.push(v[q])
        nf.push(fs[l][q])
      }
    }
    ks[l] = nk
    chs[l] = u32s(nch)
    vs[l] = nv
    fs[l] = u32s(nf)
    var pfirst = u32s(pf.len())
    for q in 0..pf.len() { pfirst[q] = pch[q] == 0 ? 0 : at[pf[q]] }
    ks.push(pk)
    chs.push(u32s(pch))
    vs.push(pv)
    fs.push(pfirst)
  }
  // laid out from the top: level levels (the root, if any) first, then each below
  var nodes = 0
  var start = u32s(levels + 1)
  var l = levels
  while l >= 0 {
    start[l] = HEAD + nodes
    nodes += count > 0 ? ks[l].len() : 0
    l -= 1
  }
  var w = u32s(4 * (HEAD + nodes))
  putHead(w, 3, 2, count > 0 ? HEAD : 0, count, nodes, lo, hi, levels)
  if count > 0 {
    for lv2 in 0..levels + 1 {
      for q in 0..ks[lv2].len() {
        var p = 4 * (start[lv2] + q)
        var c = chs[lv2][q]
        w[p] = c
        w[p + 1] = c == 0 ? 0 : start[lv2 - 1] + fs[lv2][q]
        w[p + 2] = vs[lv2][q]
      }
    }
  }
  return {words: w, nodes: nodes, voxels: count}
}
// a geometry's words (or a built one's on the GPU: its header's), a cluster's words
fn wordsOf(g, what: str, kind: str): u32s {
  var w = typeOf(g) == "map" ? g.words : nil
  if w == nil && kind == "geometry" && typeOf(g) == "map" && typeOf(g.size) == "number" { w = g.header }
  var k = typeOf(g) == "map" ? g.kind : nil
  var ok = kind == "geometry" ? k == "triangles" || k == "voxels" : k == kind
  if typeOf(w) != "u32s" || w.len() < 4 * HEAD || !ok {
    throw "{what} is a {kind == "cluster" ? "cluster (rays.cluster's)" : "geometry (rays.geometry's)"}, got {typeOf(g) == "map" ? "a {k}" : typeOf(g)}"
  }
  return w
}

// a mesh's meshlets (std/mesh's), checked
fn meshletsOf(m, fname: str): map {
  if typeOf(m) != "map" || m.kind != "meshlets" { throw "{fname}: meshlets are std/mesh's (mesh.meshlets), got {typeOf(m) == "map" ? "a {m.kind}" : typeOf(m)}" }
  if typeOf(m.meshlets) != "u32s" || typeOf(m.vertices) != "u32s" || typeOf(m.triangles) != "u32s" || typeOf(m.source) != "u32s" || typeOf(m.positions) != "f32s" || m.meshlets.len() < 4 * m.count {
    throw "{fname}: meshlets are std/mesh's (mesh.meshlets), and these aren't whole"
  }
  for i in 0..m.count { if m.meshlets[4 * i + 3] > MAX_CLUSTER { throw "{fname}: a meshlet is a cluster, at most {MAX_CLUSTER} triangles, and meshlet {i} has {m.meshlets[4 * i + 3]}" } }
  return m
}
// meshlet i's triangles, 9 numbers each
fn meshletTriangles(m: map, i: num): f64s {
  var vo = m.meshlets[4 * i]
  var to = m.meshlets[4 * i + 1]
  var tc = m.meshlets[4 * i + 3]
  var p = m.positions
  var t = f64s(9 * tc)
  for j in 0..tc {
    var w = m.triangles[to + j]
    for k in 0..3 {
      var v = 3 * m.vertices[vo + ((w >> (8 * k)) & 255)]
      for a in 0..3 { t[9 * j + 3 * k + a] = p[v + a] }
    }
  }
  return t
}

// geometry(triangles | {triangles | positions, indices | clusters: [cluster's] | meshlets: std/mesh's, prefer: "trace" |
// "build", structure: "bvh"} | {voxels: {size, cells | points}, structure: "svo"}): a bottom level, which a scene's
// instances place: {kind, structure, words, triangles | voxels, nodes, serial, clusters}. Of meshlets, each a cluster: a
// hit's cluster its meshlet, local its triangle there, and tri the mesh's (the meshlets' source)
pub fn geometry(d): map {
  if typeOf(d) == "map" && d.voxels != nil {
    if d.structure != nil && d.structure != "svo" { throw "rays.geometry: a geometry of voxels is an svo (its structure), not {d.structure}" }
    var v = buildVoxels(d.voxels)
    return geometryOf(v.words, "voxels", "svo", v.voxels, v.nodes, 0)
  }
  var fast = typeOf(d) == "map" && preferBuild(d, "rays.geometry")
  if typeOf(d) == "map" && d.meshlets != nil {
    var m = meshletsOf(d.meshlets, "rays.geometry")
    var cs = []
    for i in 0..m.count { cs.push(buildTriangles(meshletTriangles(m, i), 2, fast).words) }
    var r = buildClusters(cs, fast, m.source)
    return geometryOf(r.words, "triangles", "bvh", r.triangles, r.nodes, cs.len())
  }
  if typeOf(d) == "map" && d.clusters != nil {
    if typeOf(d.clusters) != "list" { throw "rays.geometry: clusters is a list of rays.cluster's, got {typeOf(d.clusters)}" }
    var cs = []
    for c in d.clusters { cs.push(wordsOf(c, "rays.geometry: a cluster", "cluster")) }
    var r = buildClusters(cs, fast, nil)
    return geometryOf(r.words, "triangles", "bvh", r.triangles, r.nodes, cs.len())
  }
  var t = trianglesOf(typeOf(d) == "map" && d.triangles != nil ? d.triangles : d, "rays.geometry")
  var r = buildTriangles(t, 1, fast)
  return geometryOf(r.words, "triangles", "bvh", t.len() / 9, r.nodes, 0)
}
// cluster(triangles | {triangles | positions, indices, prefer}): up to 256 triangles, built once, which
// geometry({clusters}) gathers quickly (a CLAS)
pub fn cluster(d): map {
  var fast = typeOf(d) == "map" && preferBuild(d, "rays.cluster")
  var t = trianglesOf(typeOf(d) == "map" && d.triangles != nil ? d.triangles : d, "rays.cluster")
  if t.len() / 9 > MAX_CLUSTER { throw "rays.cluster: a cluster holds at most {MAX_CLUSTER} triangles, got {t.len() / 9}" }
  var r = buildTriangles(t, 2, fast)
  return geometryOf(r.words, "cluster", "bvh", t.len() / 9, r.nodes, 0)
}

// build(runner, d): a geometry as geometry(d) makes (of triangles or voxels; not clusters or meshlets), built by gpu
// compute fns, on the runner: g.runner() (std/gpu) on the GPU, where its words stay, or cpu() on the CPU, the same
// words. Its triangles in a linear BVH (a leaf each), quick to build; its voxels in the octree geometry(d) builds, word
// for word. {kind, structure, triangles | voxels, nodes, serial, header (its first 12 words), size (its words), buffer
// (the runner's), words (cpu()'s)}; a scene's instance takes it as a geometry, g.scene copying a GPU one's words in there
pub fn build(r, d): map {
  var fname = "rays.build"
  if typeOf(d) == "map" && d.voxels != nil {
    if d.structure != nil && d.structure != "svo" { throw "{fname}: a geometry of voxels is an svo (its structure), not {d.structure}" }
    var vo = voxelsOf(d.voxels, fname)
    return built(r, builder.voxels(r, vo.size, vo.levels, vo.cells, vo.points), "voxels", "svo")
  }
  if typeOf(d) == "map" {
    if d.clusters != nil || d.meshlets != nil { throw "{fname}: clusters and meshlets are gathered by rays.geometry(\{clusters | meshlets})" }
    if d.structure != nil && d.structure != "bvh" { throw "{fname}: a geometry of triangles is a bvh (its structure), not {d.structure}" }
  }
  var m = typeOf(d) == "map" && d.triangles != nil ? d.triangles : d
  var t = trianglesOf(m, fname)  // (checked)
  var n = t.len() / 9
  var pos
  var idx = typeOf(m) == "map" ? m.indices : nil
  if typeOf(m) == "map" {
    pos = m.positions
  } else {
    pos = f32s(9 * n)
    for i in 0..9 * n { pos[i] = t[i] }
  }
  if idx == nil {
    idx = u32s(3 * n)
    for i in 0..3 * n { idx[i] = i }
  }
  return built(r, builder.triangles(r, pos, idx, n), "triangles", "bvh")
}
fn built(r, v: map, kind: str, structure: str): map {
  serial += 1
  var g = {kind: kind, structure: structure, nodes: v.nodes, serial: serial, header: v.header, size: v.size, buffer: v.buffer}
  if kind == "voxels" { g.voxels = v.count } else { g.triangles = v.count }
  var w = r.local(v.buffer)
  if w != nil { g.words = w }
  return g
}
// a runner of build's gpu compute fns on the CPU (by gpuDispatch), as the GPU runs them
pub fn cpu() { return builder.cpu() }

// scene(triangles | {instances: [{geometry, transform, mask, id}], prefer}): the top level, rays' way into its
// geometries: {words, instances, geometries, triangles, voxels, nodes, kinds, key, top}. An instance places a geometry
// by transform (a mat4x4f, affine; left out: as it is), seen by rays whose mask shares a bit with its mask (0..255, 255
// when left out), a hit on it giving id (below 2^24, its index when left out). key and top: the geometries (by their
// serial numbers, and where they are), and where the instances begin, which a scene of the same geometries shares
pub fn scene(d): map {
  var insts = []  // each {g: its geometry's words (or header), geom: it, serial, mask, id, m: object-to-world rows (12 numbers)}
  var fast = false
  var identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0]
  if typeOf(d) == "list" {
    var made = geometry(d)
    insts.push({g: made.words, geom: made, serial: made.serial, mask: 255, id: 0, m: identity})
  } else if typeOf(d) == "map" {
    if d.prefer != nil && d.prefer != "trace" && d.prefer != "build" { throw "rays.scene: prefer is \"trace\" or \"build\", not {d.prefer}" }
    fast = d.prefer == "build"
    var is = d.instances
    if typeOf(is) != "list" { throw "rays.scene: a scene is a list of triangles, or \{instances: [\{geometry, transform, mask, id}]}, got {typeOf(is)}" }
    if is.len() >= 16777216 { throw "rays.scene: at most 2^24 instances" }
    for x in is {
      if typeOf(x) != "map" { throw "rays.scene: an instance is \{geometry, transform, mask, id}, got {typeOf(x)}" }
      var gv = x.geometry
      if typeOf(gv) == "map" && gv.kind == "cluster" { throw "rays.scene: an instance's geometry is rays.geometry's, and this is a cluster: gather clusters with rays.geometry(\{clusters: [...]})" }
      var inst = {g: wordsOf(gv, "rays.scene: an instance's geometry", "geometry"), geom: gv, serial: gv.serial, mask: 255, id: insts.len(), m: identity}
      if x.mask != nil {
        var v = x.mask
        if typeOf(v) != "number" || v < 0 || v > 255 || v != floor(v) { throw "rays.scene: an instance's mask is 0..255 (8 bits, as a GPU's), got {v}" }
        inst.mask = v
      }
      if x.id != nil {
        var v = x.id
        if typeOf(v) != "number" || v < 0 || v >= 16777216 || v != floor(v) { throw "rays.scene: an instance's id is a whole number below 2^24 (as a GPU's), got {v}" }
        inst.id = v
      }
      var t = x.transform
      if t != nil {
        var kind = typeOf(t)
        if (kind != "mat4x4f" && kind != "list") || t.len() != 4 { throw "rays.scene: an instance's transform is a mat4x4f (4 columns), got {kind}" }
        var m = []
        for r in 0..3 { for col in 0..4 { m.push(0) } }
        for col in 0..4 {
          var cv = t[col]
          if typeOf(cv) != "vec4f" { throw "rays.scene: an instance's transform is a mat4x4f (4 columns of 4), got {typeOf(cv)}" }
          for r in 0..3 { m[4 * r + col] = cv[r] }
        }
        var det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8])
        if !(math.abs(det) > 1e-30) { throw "rays.scene: instance {insts.len()}'s transform flattens it (no inverse)" }
        inst.m = m
      }
      insts.push(inst)
    }
  } else { throw "rays.scene: a scene is a list of triangles, or \{instances: [\{geometry, transform, mask, id}]}, got {typeOf(d)}" }

  // its geometries, each once (by serial), in the order instances first use them
  var geoms = []
  var serials = []
  var gAt = []
  var instGeom = []
  var key = ""
  var at = 1
  var tris = 0
  var voxels = 0
  var nodes = 0
  var hasTris = false
  var hasVox = false
  for inst in insts {
    var g = 0
    while g < geoms.len() && serials[g] != inst.serial { g += 1 }
    if g == geoms.len() {
      geoms.push(inst.geom)
      serials.push(inst.serial)
      gAt.push(at)
      key += "{inst.serial}@{at} "
      at += (inst.geom.words != nil ? inst.geom.words.len() : inst.geom.size) / 4
      var h = inst.g
      if h[0] == 3 { voxels += h[3] hasVox = true } else { tris += h[3] hasTris = true }
      nodes += h[7]
    }
    instGeom.push(g)
  }
  // the instances of geometries with something in them, each its geometry's box placed in the world, a little wider
  // so rounding as the walk places the ray misses nothing at its edges
  var items = []
  for i in 0..insts.len() { if insts[i].g[2] != 0 { items.push(i) } }
  var ni = items.len()
  var lo = f64s(3 * ni)
  var hi = f64s(3 * ni)
  var c = f64s(3 * ni)
  for j in 0..ni {
    var inst = insts[items[j]]
    var h = inst.g
    var m = inst.m
    var bl = [BIG, BIG, BIG]
    var bh = [-BIG, -BIG, -BIG]
    for corner in 0..8 {
      var p = [f32FromBits(h[(corner & 1) != 0 ? 8 : 4]), f32FromBits(h[(corner & 2) != 0 ? 9 : 5]), f32FromBits(h[(corner & 4) != 0 ? 10 : 6])]
      for r in 0..3 {
        var v = round32(m[4 * r] * p[0] + m[4 * r + 1] * p[1] + m[4 * r + 2] * p[2] + m[4 * r + 3])
        if v < bl[r] { bl[r] = v }
        if v > bh[r] { bh[r] = v }
      }
    }
    for k in 0..3 {
      var pad = (bh[k] - bl[k]) * 0.00001 + 0.000001 * math.max(math.abs(bl[k]), math.abs(bh[k]))
      lo[3 * j + k] = round32(bl[k] - pad)
      hi[3 * j + k] = round32(bh[k] + pad)
      c[3 * j + k] = (lo[3 * j + k] + hi[3 * j + k]) / 2
    }
  }
  var top = Tree(lo, hi, c, ni, 1, !fast, 32)
  var instAt = at
  var topAt = at + 4 * ni
  var w = u32s(4 * (topAt + 2 * top.nodes))
  w[0] = 0x53545546  // "FUTS"
  w[1] = 2
  w[2] = topAt
  w[3] = ni
  var fills = []  // built geometries' words on the GPU, which g.scene copies in: {geometry, at}
  for g in 0..geoms.len() {
    var gw = geoms[g].words
    if gw == nil {
      fills.push({geometry: geoms[g], at: gAt[g]})
      continue
    }
    var p = 4 * gAt[g]
    for k in 0..gw.len() { w[p + k] = gw[k] }
  }
  for j in 0..ni {  // in the top's leaves' order; world-to-object: the inverse of its rows
    var i = items[top.order[j]]
    var m = insts[i].m
    var a = m[0]
    var b = m[1]
    var cc = m[2]
    var dd = m[4]
    var e = m[5]
    var f = m[6]
    var g = m[8]
    var hh = m[9]
    var k = m[10]
    var det = a * (e * k - f * hh) - b * (dd * k - f * g) + cc * (dd * hh - e * g)
    var inv = [(e * k - f * hh) / det, (cc * hh - b * k) / det, (b * f - cc * e) / det,
               (f * g - dd * k) / det, (a * k - cc * g) / det, (cc * dd - a * f) / det,
               (dd * hh - e * g) / det, (b * g - a * hh) / det, (a * e - b * dd) / det]
    var r = 4 * (instAt + 4 * j)
    for row in 0..3 {
      var tr = -(inv[3 * row] * m[3] + inv[3 * row + 1] * m[7] + inv[3 * row + 2] * m[11])
      for col in 0..3 { w[r + 4 * row + col] = f32Bits(inv[3 * row + col]) }
      w[r + 4 * row + 3] = f32Bits(tr)
    }
    w[r + 12] = gAt[instGeom[i]]
    w[r + 13] = insts[i].mask
    w[r + 14] = insts[i].id
    w[r + 15] = i
  }
  for i in 0..top.nodes {
    var f = top.first[i]
    putNode(w, 4 * (topAt + 2 * i), top, i, top.count[i] > 0 ? instAt + 4 * f : topAt + 2 * f)
  }
  var kinds = hasTris && hasVox ? "triangles voxels" : hasTris ? "triangles" : hasVox ? "voxels" : ""
  return {words: w, instances: insts.len(), geometries: geoms.len(), triangles: tris, voxels: voxels, nodes: nodes + top.nodes, kinds: kinds, key: key, top: instAt, fills: fills}
}
