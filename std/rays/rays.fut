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
//    {a.xyz, its index}, {b - a}, {c - a}. Voxels (kind 3) in a sparse octree (structure 2), its cube 0 to 2^levels on
//    each side: its nodes, each {children, first, value, 0}, children a bit for each of its 8 octants holding anything
//    (bit 1 x, 2 y, 4 z: the upper half), their nodes together from first in that order; children 0: its cube all one
//    value (a voxel, or 8 the same gathered into one).
// A walk reads only these, so a better structure changes its builder and its walk here, and nothing else.
import "std/math" as math

// A ray from origin along dir (not normalized: t counts dirs), hitting things from max(tmin, 0) to tmax
pub type Ray = {origin: vec3f, dir: vec3f, tmin: num, tmax: num}
// the nearest thing a ray hits (a miss: t tmax, the rest 0). A triangle's: front its corners counter-clockwise seen
// from the ray, in its geometry's space, u and v its b's and c's weights, tri its index there. A voxel's: where the ray
// enters its cube from outside, u and v across the side it enters by, tri its value, front true. instance: its index in
// the scene, id its own; normal: in the world, of length 1
pub type RayHit = {hit: bool, t: num, u: num, v: num, front: bool, instance: u32, id: u32, tri: u32, normal: vec3f}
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
type Hit = {hit: bool, t: num, u: num, v: num, front: bool, instance: u32, id: u32, tri: u32, n: vec3f, at: u32}

gpu fn word(s: RayScene, a: u32, k: u32): u32 { return s.words[a * 4 + k] }
gpu fn vec(s: RayScene, a: u32): vec3f {
  var i = a * 4
  return vec3f(f32FromBits(s.words[i]), f32FromBits(s.words[i + 1]), f32FromBits(s.words[i + 2]))
}
gpu fn row(s: RayScene, a: u32): vec4f { return vec4f(vec(s, a), f32FromBits(s.words[a * 4 + 3])) }
gpu fn away(d: num): num { return d > -1e-20 && d < 1e-20 ? (d < 0 ? -1e-20 : 1e-20) : d }  // (no direction's part 0)
gpu fn inverse(d: vec3f): vec3f { return vec3f(1 / away(d.x), 1 / away(d.y), 1 / away(d.z)) }
// where the ray o + t / inv enters the box lo to hi between near and far, or -1; and which side's plane it enters by
// (0 x, 1 y, 2 z)
gpu fn cube(lo: vec3f, hi: vec3f, o: vec3f, inv: vec3f, near: num, far: num): vec2f {
  var a = (lo - o) * inv
  var b = (hi - o) * inv
  var n = vec3f(math.min(a.x, b.x), math.min(a.y, b.y), math.min(a.z, b.z))
  var f = vec3f(math.max(a.x, b.x), math.max(a.y, b.y), math.max(a.z, b.z))
  var t0 = math.max(math.max(n.x, n.y), math.max(n.z, near))
  var t1 = math.min(math.min(f.x, f.y), math.min(f.z, far))
  var axis: num = n.x >= n.y && n.x >= n.z ? 0 : n.y >= n.z ? 1 : 2
  return vec2f(t0 <= t1 ? t0 : -1, axis)
}
gpu fn box(s: RayScene, a: u32, o: vec3f, inv: vec3f, near: num, far: num): num { return cube(vec(s, a), vec(s, a + 1), o, inv, near, far).x }

gpu fn walk(s: RayScene, ray: Ray, mask: u32, anyHit: const<bool>, kinds: const<u32>): RayHit {
  var b: Hit = {hit: false, t: ray.tmax, u: 0, v: 0, front: false, instance: 0, id: 0, tri: 0, n: vec3f(0), at: 0}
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
      if top + 2 > 64 { break }  // (deeper than any tree gpuScene makes)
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
  return {hit: b.hit, t: b.t, u: b.u, v: b.v, front: b.front, instance: b.instance, id: b.id, tri: b.tri, normal: wn}
}

// an instance's (at m) geometry of triangles in a BVH (from gb), the ray (mo, md) in its space: Moller and Trumbore's
// test of each triangle in each leaf the ray reaches, nearer nodes first
gpu fn triangles(s: RayScene, h: Hit, m: u32, gb: u32, mo: vec3f, md: vec3f, tmin: num, anyHit: const<bool>): Hit {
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
        b = {hit: true, t: t, u: u, v: v, front: det > 0, instance: word(s, m + 3, 3), id: word(s, m + 3, 2), tri: word(s, ta, 3), n: e1.cross(e2), at: m}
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
gpu fn voxels(s: RayScene, h: Hit, m: u32, gb: u32, mo: vec3f, md: vec3f, tmin: num, anyHit: const<bool>): Hit {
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
    var size: num = one << ul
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
      var sgn: num = dd > 0 ? -1 : 1
      var n = vec3f(axis == 0 ? sgn : 0, axis == 1 ? sgn : 0, axis == 2 ? sgn : 0)
      var u = (axis == 0 ? at.y : at.x) / size
      var v = (axis == 2 ? at.y : at.z) / size
      b = {hit: true, t: t, u: u, v: v, front: true, instance: word(s, m + 3, 3), id: word(s, m + 3, 2), tri: word(s, a, 2), n: n, at: m}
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
