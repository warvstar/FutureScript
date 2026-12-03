// Meshes in meshlets: a mesh's triangles in small groups (64 vertices and 124 triangles at most, by default), each its
// own vertices and its triangles' corners as indices into them (a byte each), with a sphere, a box and a cone of its
// normals for culling it whole. A raster pass culls and draws them; std/rays traces them, each a cluster
// (rays.geometry({meshlets})), its hits naming the meshlet and the triangle in it, so both find the same triangle.
//
//   var m = mesh.meshlets({positions, indices})
//   gpu fn cornerOf(m: mesh.Meshlets, i: u32, t: u32, k: u32): u32 { return mesh.corner(m, i, t, k) }
//
// with the meshlets a gpu fn's group (on the CPU, m itself; on the GPU its four buffers):
//  - meshlets: 4 words each, {vertexOffset, triangleOffset, vertexCount, triangleCount}
//  - vertices: each meshlet's vertices (the mesh's indices), from its vertexOffset
//  - triangles: each meshlet's triangles from its triangleOffset, a word each: its corners' indices into the
//    meshlet's vertices, a byte each (a | b << 8 | c << 16), in the mesh's order (its winding kept)
//  - bounds: 16 numbers each, {center.xyz, radius}, {axis.xyz, cutoff}, {lo.xyz, 0}, {hi.xyz, 0}: a sphere and a box
//    holding its vertices, and a cone of its triangles' normals (cross(b - a, c - a)): backfacing(m, i, eye) when
//    every triangle faces away from eye
// and source: each triangle's (in the meshlets' order) index in the mesh.

import "std/math" as math

// a meshlet's place in the words
pub type Meshlet = {vertexOffset: u32, triangleOffset: u32, vertexCount: u32, triangleCount: u32}
// a mesh's meshlets, a gpu fn's group
pub type Meshlets = {meshlets: storage<list<u32>>, vertices: storage<list<u32>>, triangles: storage<list<u32>>, bounds: storage<list<f32>>}

// meshlet i
pub gpu fn meshlet(m: Meshlets, i: u32): Meshlet {
  var p = 4 * i
  return {vertexOffset: m.meshlets[p], triangleOffset: m.meshlets[p + 1], vertexCount: m.meshlets[p + 2], triangleCount: m.meshlets[p + 3]}
}
// corner k (0, 1, 2) of meshlet i's triangle t: its vertex, the mesh's index
pub gpu fn corner(m: Meshlets, i: u32, t: u32, k: u32): u32 {
  var tri = m.triangles[m.meshlets[4 * i + 1] + t]
  return m.vertices[m.meshlets[4 * i] + ((tri >> (8 * k)) & 255)]
}
// meshlet i's sphere: its center (xyz) and radius (w)
pub gpu fn sphere(m: Meshlets, i: u32): vec4f {
  var b = 16 * i
  return vec4f(m.bounds[b], m.bounds[b + 1], m.bounds[b + 2], m.bounds[b + 3])
}
// whether every triangle of meshlet i faces away from eye (its corners clockwise seen from there), by its cone: never
// true of a meshlet whose normals spread past a half sphere
pub gpu fn backfacing(m: Meshlets, i: u32, eye: vec3f): bool {
  var b = 16 * i
  var v = vec3f(m.bounds[b], m.bounds[b + 1], m.bounds[b + 2]) - eye
  var axis = vec3f(m.bounds[b + 4], m.bounds[b + 5], m.bounds[b + 6])
  return v.dot(axis) >= m.bounds[b + 7] * v.length() + m.bounds[b + 3]
}

// ---- culling and drawing them: a compute fn culls them, a drawIndirect draws those left ----
//
//   var draw = g.storage(u32s([0, 1, 0, 0]))       // a draw's words: its vertices, counted up, and 1 instance
//   var drawn = g.zeros(4 * m.triangleCount)        // a word each triangle drawn
//   var culling = g.compute({entry: mesh.cull, groups: [meshGroup, g.group({draw, drawn})]})
//   each frame: draw.write(u32s([0, 1, 0, 0])), culling.immediates = {clip, eye, cones: 1}, g.run(culling, m.count),
//   then frame.drawIndirect(pipe, nil, draw, 0), pipe's vertex fn finding each vertex by mesh.drawn(m, d, v.index)

// what a cull sees, in the mesh's space: clip its object-to-clip matrix (projection * view * model), eye where it looks
// from; cones 1 culls meshlets facing away, 0 only those outside the view
pub type View = {clip: mat4x4f, eye: vec3f, cones: u32}
// a cull's output: a draw's 4 words (its vertices counted up as meshlets pass), and the triangles drawn, a word each:
// meshlet << 8 | its triangle there
pub type Culled = {draw: storage<list<atomic<u32>>>, drawn: storage<list<u32>>}
// the triangles drawn, as a vertex fn reads them
pub type Drawn = {drawn: storage<list<u32>>}
// a vertex drawn: its meshlet, its triangle there, and its vertex (the mesh's index)
pub type Corner = {meshlet: u32, triangle: u32, vertex: u32}

// whether a sphere (center xyz, radius w) is wholly outside plane p (p.xyz . x + p.w >= 0 inside)
gpu fn beyond(p: vec4f, s: vec4f): bool { return p.xyz.dot(s.xyz) + p.w < -s.w * p.xyz.length() }
// whether a sphere may be seen through clip (its planes, Gribb and Hartmann's, z from 0 to w as WebGPU's)
pub gpu fn inView(clip: mat4x4f, s: vec4f): bool {
  var r0 = vec4f(clip[0].x, clip[1].x, clip[2].x, clip[3].x)
  var r1 = vec4f(clip[0].y, clip[1].y, clip[2].y, clip[3].y)
  var r2 = vec4f(clip[0].z, clip[1].z, clip[2].z, clip[3].z)
  var r3 = vec4f(clip[0].w, clip[1].w, clip[2].w, clip[3].w)
  return !(beyond(r3 + r0, s) || beyond(r3 - r0, s) || beyond(r3 + r1, s) || beyond(r3 - r1, s) || beyond(r2, s) || beyond(r3 - r2, s))
}
// whether meshlet i may be seen: its sphere in view, and (cones 1) not facing away from the eye
pub gpu fn visible(m: Meshlets, i: u32, v: View): bool {
  if !inView(v.clip, sphere(m, i)) { return false }
  return v.cones == 0 || !backfacing(m, i, v.eye)
}
// each meshlet (an invocation each) that may be seen: its triangles onto o.drawn, its vertices onto the draw's count
pub gpu compute(64) fn cull(c: ComputeIn, m: Meshlets, o: Culled, v: immediate<View>) {
  var tc: u32 = 0
  if c.x < m.meshlets.len() / 4 {
    tc = m.meshlets[4 * c.x + 3]
    if tc > 0 && !visible(m, c.x, v) { tc = 0 }
  }
  keep(o, c.x, tc)
}
// meshlet i's first triangles (all of them, or 0 for one culled) onto o.drawn, its vertices onto the draw's count. A
// cull's every invocation calls it once, with no return before (uniform control flow, as for its subgroup operations):
// each subgroup's places are taken at once, by one atomic add (subgroups where the device has them, else workgroup
// memory's), each meshlet's after those before it in its subgroup
pub gpu fn keep(o: Culled, i: u32, triangles: u32) {
  var before = subgroupExclusiveAdd(triangles)
  var all = subgroupAdd(triangles)
  var first: u32 = 0
  if subgroupElect() && all > 0 { first = o.draw[0].add(3 * all) / 3 }
  var at = subgroupBroadcastFirst(first) + before
  for t in 0..triangles {
    if at + t < o.drawn.len() { o.drawn[at + t] = (i << 8) | t }
  }
}
// vertex i (a vertex fn's index) of a draw of what cull left
pub gpu fn drawn(m: Meshlets, d: Drawn, i: u32): Corner {
  var e = d.drawn[i / 3]
  var ml = e >> 8
  var t = e & 255
  return {meshlet: ml, triangle: t, vertex: corner(m, ml, t, i % 3)}
}

// ---- building them ----
var LEAF = 8      // points in a leaf of a Near
var BIG = 1e300
var serial = 0    // each meshlets' own number

fn finite(x: num): bool { return x - x == 0 }
fn round32(x: num): num { return f32FromBits(f32Bits(x)) }
// x as an f32 no less than it
fn up32(x: num): num {
  var r = round32(x)
  if r >= x { return r }
  var b = f32Bits(r)
  return f32FromBits(r >= 0 ? b + 1 : b - 1)
}

// order[begin..end) arranged so the point at k is the one there in order along axis (Hoare's selection)
fn select(order: u32s, p: f64s, axis: num, begin: num, end: num, k: num) {
  var l = begin
  var h = end - 1
  while l < h {
    var pivot = p[3 * order[floor((l + h) / 2)] + axis]
    var i = l
    var j = h
    while i <= j {
      while p[3 * order[i] + axis] < pivot { i += 1 }
      while p[3 * order[j] + axis] > pivot { j -= 1 }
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

// A k-d tree over n points (3 numbers each), for the nearest of those not yet taken: each node counts those left
// under it, so a search passes by what is all taken
class Near {
  var p
  var order
  var axis    // a node's: 0, 1, 2, or 3 a leaf
  var split
  var left    // its children: left and left + 1; a leaf's points: count from first of order
  var first
  var count
  var alive
  var parent
  var leafOf  // each point's leaf
  var taken
  var nodes = 0
  fn init(p: f64s, n: num) {
    self.p = p
    self.order = u32s(n)
    for i in 0..n { self.order[i] = i }
    var most = n < 1 ? 1 : 2 * n
    self.axis = u8s(most)
    self.split = f64s(most)
    self.left = u32s(most)
    self.first = u32s(most)
    self.count = u32s(most)
    self.alive = u32s(most)
    self.parent = u32s(most)
    self.leafOf = u32s(n < 1 ? 1 : n)
    self.taken = u8s(n < 1 ? 1 : n)
    if n > 0 {
      self.nodes = 1
      self.build(0, 0, n)
    }
  }
  fn build(at: num, begin: num, end: num) {
    var n = end - begin
    self.alive[at] = n
    if n <= LEAF {
      self.axis[at] = 3
      self.first[at] = begin
      self.count[at] = n
      for i in begin..end { self.leafOf[self.order[i]] = at }
      return
    }
    var lo = [BIG, BIG, BIG]
    var hi = [-BIG, -BIG, -BIG]
    for i in begin..end {
      var k = 3 * self.order[i]
      for a in 0..3 {
        if self.p[k + a] < lo[a] { lo[a] = self.p[k + a] }
        if self.p[k + a] > hi[a] { hi[a] = self.p[k + a] }
      }
    }
    var axis = 0
    if hi[1] - lo[1] > hi[axis] - lo[axis] { axis = 1 }
    if hi[2] - lo[2] > hi[axis] - lo[axis] { axis = 2 }
    var mid = begin + floor(n / 2)
    select(self.order, self.p, axis, begin, end, mid)
    var f = self.nodes
    self.nodes += 2
    self.axis[at] = axis
    self.split[at] = self.p[3 * self.order[mid] + axis]
    self.left[at] = f
    self.parent[f] = at
    self.parent[f + 1] = at
    self.build(f, begin, mid)
    self.build(f + 1, mid, end)
  }
  fn take(i: num) {
    self.taken[i] = 1
    var node = self.leafOf[i]
    while true {
      self.alive[node] -= 1
      if node == 0 { break }
      node = self.parent[node]
    }
  }
  // the point not yet taken nearest q (x, y, z), or -1
  fn nearest(qx: num, qy: num, qz: num): num {
    var best = -1
    var bd = BIG
    if self.nodes == 0 { return best }
    var stack = [0]
    var bound = [0]
    while stack.len() > 0 {
      var node = stack.pop()
      var b = bound.pop()
      if b >= bd || self.alive[node] == 0 { continue }
      if self.axis[node] == 3 {
        for j in self.first[node]..self.first[node] + self.count[node] {
          var i = self.order[j]
          if self.taken[i] == 1 { continue }
          var dx = self.p[3 * i] - qx
          var dy = self.p[3 * i + 1] - qy
          var dz = self.p[3 * i + 2] - qz
          var d = dx * dx + dy * dy + dz * dz
          if d < bd || (d == bd && i < best) { bd = d best = i }
        }
        continue
      }
      var a = self.axis[node]
      var diff = (a == 0 ? qx : a == 1 ? qy : qz) - self.split[node]
      var l = self.left[node]
      stack.push(diff <= 0 ? l + 1 : l)  // the far side, then the near (taken first)
      bound.push(diff * diff)
      stack.push(diff <= 0 ? l : l + 1)
      bound.push(0)
    }
    return best
  }
}

// The meshlets of n triangles (idx, 3 each) over nv vertices (pos, 3 numbers each), made one at a time: each begun with
// a triangle and grown by those sharing its vertices, fewest new vertices first, then nearest its middle; one with
// none left beside it takes the nearest triangle anywhere, and a triangle that won't fit begins the next
class Builder {
  var pos
  var idx
  var n
  var maxV
  var maxT
  var c          // each triangle's middle
  var tn         // and its normal, of length 1 (0 for one of no area)
  var cw         // how much a meshlet's normals' spread counts against nearness (0..1)
  var radius     // how big a meshlet of maxT triangles is likely to be
  var near
  var adjFirst   // each vertex's triangles: adj from adjFirst[v] to adjFirst[v + 1]
  var adj
  var used
  var slot       // a vertex's index in the meshlet being made, or -1
  var stamp      // a triangle's: the meshlet number + 1 when it's that one's candidate
  var mv = []    // the meshlet being made: its vertices, its triangles, the triangles beside it, its middles' sum
  var mt = []
  var cand = []
  var sx = 0
  var sy = 0
  var sz = 0
  var nx = 0     // and its normals' sum
  var ny = 0
  var nz = 0
  var made = 0
  var meshlets
  var vertices
  var nverts = 0
  var triangles
  var ntris = 0
  var source
  var bounds
  fn init(pos: f32s, idx: u32s, n: num, maxV: num, maxT: num, cw: num, inOrder: bool) {
    self.cw = cw
    self.pos = pos
    self.idx = idx
    self.n = n
    self.maxV = maxV
    self.maxT = maxT
    var nv = pos.len() / 3
    self.c = f64s(inOrder ? 3 : 3 * n)
    if !inOrder {
      for t in 0..n {
        for a in 0..3 {
          self.c[3 * t + a] = (pos[3 * idx[3 * t] + a] + pos[3 * idx[3 * t + 1] + a] + pos[3 * idx[3 * t + 2] + a]) / 3
        }
      }
    }
    // (its words as made: room for the most there could be, cut to those made)
    self.meshlets = u32s(4 * (n < 1 ? 1 : n))
    self.vertices = u32s(3 * (n < 1 ? 1 : n))
    self.triangles = u32s(n < 1 ? 1 : n)
    self.source = u32s(n < 1 ? 1 : n)
    self.bounds = f32s(16 * (n < 1 ? 1 : n))
    self.tn = f64s(3 * n)
    var area = 0
    for t in 0..n {
      var a = 3 * idx[3 * t]
      var b = 3 * idx[3 * t + 1]
      var c = 3 * idx[3 * t + 2]
      var e1x = pos[b] - pos[a]
      var e1y = pos[b + 1] - pos[a + 1]
      var e1z = pos[b + 2] - pos[a + 2]
      var e2x = pos[c] - pos[a]
      var e2y = pos[c + 1] - pos[a + 1]
      var e2z = pos[c + 2] - pos[a + 2]
      var x = e1y * e2z - e1z * e2y
      var y = e1z * e2x - e1x * e2z
      var z = e1x * e2y - e1y * e2x
      var len = sqrt(x * x + y * y + z * z)
      area += len / 2
      if len > 0 {
        self.tn[3 * t] = x / len
        self.tn[3 * t + 1] = y / len
        self.tn[3 * t + 2] = z / len
      }
    }
    self.radius = n > 0 ? sqrt(area / n * maxT * 0.5) : 1
    if !(self.radius > 0) { self.radius = 1 }
    self.slot = i32s(nv < 1 ? 1 : nv)
    for v in 0..nv { self.slot[v] = -1 }
    if inOrder {
      if n > 0 { self.runInOrder() }
      return
    }
    self.near = Near(self.c, n)
    self.adjFirst = u32s(nv + 1)
    for j in 0..3 * n { self.adjFirst[idx[j] + 1] += 1 }
    for v in 0..nv { self.adjFirst[v + 1] += self.adjFirst[v] }
    var fill = self.adjFirst.slice(0, nv + 1)
    self.adj = u32s(3 * n < 1 ? 1 : 3 * n)
    for j in 0..3 * n {
      var v = idx[j]
      self.adj[fill[v]] = floor(j / 3)
      fill[v] += 1
    }
    self.used = u8s(n < 1 ? 1 : n)
    self.stamp = u32s(n < 1 ? 1 : n)
    if n > 0 { self.run() }
  }
  // the vertices of t not yet in the meshlet
  fn extra(t: num): num {
    var a = self.idx[3 * t]
    var b = self.idx[3 * t + 1]
    var c = self.idx[3 * t + 2]
    var e = self.slot[a] < 0 ? 1 : 0
    if self.slot[b] < 0 && b != a { e += 1 }
    if self.slot[c] < 0 && c != a && c != b { e += 1 }
    return e
  }
  fn fits(t: num): bool { return self.mt.len() < self.maxT && self.mv.len() + self.extra(t) <= self.maxV }
  fn add(t: num) {
    var inOrder = self.near == nil
    if !inOrder {
      self.used[t] = 1
      self.near.take(t)
    }
    var id = self.made + 1
    for k in 0..3 {
      var v = self.idx[3 * t + k]
      if self.slot[v] >= 0 { continue }
      self.slot[v] = self.mv.len()
      self.mv.push(v)
      if inOrder { continue }
      for j in self.adjFirst[v]..self.adjFirst[v + 1] {
        var o = self.adj[j]
        if self.used[o] == 0 && self.stamp[o] != id {
          self.stamp[o] = id
          self.cand.push(o)
        }
      }
    }
    self.mt.push(t)
    if !inOrder {
      self.sx += self.c[3 * t]
      self.sy += self.c[3 * t + 1]
      self.sz += self.c[3 * t + 2]
    }
    self.nx += self.tn[3 * t]
    self.ny += self.tn[3 * t + 1]
    self.nz += self.tn[3 * t + 2]
  }
  // in the order given: each meshlet the next triangles while they fit and their normals stay within 45 degrees of
  // its first's (those of no area anywhere)
  fn runInOrder() {
    var fx = 0
    var fy = 0
    var fz = 0
    for t in 0..self.n {
      var x = self.tn[3 * t]
      var y = self.tn[3 * t + 1]
      var z = self.tn[3 * t + 2]
      if self.mt.len() > 0 {
        var turned = (x != 0 || y != 0 || z != 0) && (fx != 0 || fy != 0 || fz != 0) && x * fx + y * fy + z * fz < 0.7071
        if turned || !self.fits(t) { self.finish() }
      }
      if self.mt.len() == 0 || (fx == 0 && fy == 0 && fz == 0) {
        fx = x
        fy = y
        fz = z
      }
      self.add(t)
    }
    self.finish()
  }
  fn run() {
    var seed = 0
    while seed >= 0 {
      self.add(seed)
      seed = -1
      while true {
        var m = self.mt.len()
        var mx = self.sx / m
        var my = self.sy / m
        var mz = self.sz / m
        var nl = sqrt(self.nx * self.nx + self.ny * self.ny + self.nz * self.nz)
        var ax = nl > 0 ? self.nx / nl : 0
        var ay = nl > 0 ? self.ny / nl : 0
        var az = nl > 0 ? self.nz / nl : 0
        // the best beside it: fewest new vertices, then nearest its middle, its normal nearest theirs (meshoptimizer's
        // score: (1 + distance / radius * (1 - cw)) * (1 - cw * spread)); and the best of those that fit
        var best = -1
        var be = 4
        var bd = BIG
        var fit = -1
        var fe = 4
        var fd = BIG
        var i = 0
        while i < self.cand.len() {
          var t = self.cand[i]
          if self.used[t] == 1 {  // (taken since: dropped)
            self.cand[i] = self.cand[self.cand.len() - 1]
            self.cand.pop()
            continue
          }
          i += 1
          var e = self.extra(t)
          var dx = self.c[3 * t] - mx
          var dy = self.c[3 * t + 1] - my
          var dz = self.c[3 * t + 2] - mz
          var spread = self.tn[3 * t] * ax + self.tn[3 * t + 1] * ay + self.tn[3 * t + 2] * az
          var cone = 1 - spread * self.cw
          var d = (1 + sqrt(dx * dx + dy * dy + dz * dz) / self.radius * (1 - self.cw)) * (cone < 0.001 ? 0.001 : cone)
          if e < be || (e == be && (d < bd || (d == bd && t < best))) { best = t be = e bd = d }
          if self.mt.len() < self.maxT && self.mv.len() + e <= self.maxV {
            if e < fe || (e == fe && (d < fd || (d == fd && t < fit))) { fit = t fe = e fd = d }
          }
        }
        if fit >= 0 {
          self.add(fit)
          continue
        }
        if best < 0 { best = self.near.nearest(mx, my, mz) }  // nothing beside it: the nearest anywhere
        if best < 0 { break }  // (all made)
        if self.fits(best) {
          self.add(best)
          continue
        }
        seed = best
        break
      }
      self.finish()
    }
  }
  // the meshlet made: its words and bounds, then the next begun empty
  fn finish() {
    var nv = self.mv.len()
    var nt = self.mt.len()
    var k = 4 * self.made
    self.meshlets[k] = self.nverts
    self.meshlets[k + 1] = self.ntris
    self.meshlets[k + 2] = nv
    self.meshlets[k + 3] = nt
    for v in self.mv {
      self.vertices[self.nverts] = v
      self.nverts += 1
    }
    for t in self.mt {
      var a = self.slot[self.idx[3 * t]]
      var b = self.slot[self.idx[3 * t + 1]]
      var c = self.slot[self.idx[3 * t + 2]]
      self.triangles[self.ntris] = a | (b << 8) | (c << 16)
      self.source[self.ntris] = t
      self.ntris += 1
    }
    self.putBounds()
    for v in self.mv { self.slot[v] = -1 }
    self.mv = []
    self.mt = []
    self.cand = []
    self.sx = 0
    self.sy = 0
    self.sz = 0
    self.nx = 0
    self.ny = 0
    self.nz = 0
    self.made += 1
  }
  // a sphere and a box holding its vertices, as f32s no smaller, and its normals' cone (cutoff 1, culling nothing, when
  // they spread past a half sphere)
  fn putBounds() {
    var p = self.pos
    var lx = BIG
    var ly = BIG
    var lz = BIG
    var hx = -BIG
    var hy = -BIG
    var hz = -BIG
    for v in self.mv {
      var x = p[3 * v]
      var y = p[3 * v + 1]
      var z = p[3 * v + 2]
      if x < lx { lx = x }
      if x > hx { hx = x }
      if y < ly { ly = y }
      if y > hy { hy = y }
      if z < lz { lz = z }
      if z > hz { hz = z }
    }
    var cx = round32((lx + hx) / 2)
    var cy = round32((ly + hy) / 2)
    var cz = round32((lz + hz) / 2)
    var r2 = 0
    for v in self.mv {
      var dx = p[3 * v] - cx
      var dy = p[3 * v + 1] - cy
      var dz = p[3 * v + 2] - cz
      var d = dx * dx + dy * dy + dz * dz
      if d > r2 { r2 = d }
    }
    var r = sqrt(r2)
    r = up32(r + r * 0.000001)
    // the normals' mean (of those with area: a side), and how far from it the farthest is
    var tn = self.tn
    var ax = 0
    var ay = 0
    var az = 0
    for t in self.mt {
      ax += tn[3 * t]
      ay += tn[3 * t + 1]
      az += tn[3 * t + 2]
    }
    var alen = sqrt(ax * ax + ay * ay + az * az)
    var cutoff = 1
    if alen > 0 {
      ax = round32(ax / alen)
      ay = round32(ay / alen)
      az = round32(az / alen)
      var least = 1
      for t in self.mt {
        var x = tn[3 * t]
        var y = tn[3 * t + 1]
        var z = tn[3 * t + 2]
        if x == 0 && y == 0 && z == 0 { continue }
        var d = x * ax + y * ay + z * az
        if d < least { least = d }
      }
      if least > 0.001 { cutoff = up32(math.min(1, sqrt(1 - least * least) + 0.00001)) }
    } else {
      ax = 0
      ay = 0
      az = 0
    }
    var b = 16 * self.made
    var o = self.bounds
    o[b] = cx
    o[b + 1] = cy
    o[b + 2] = cz
    o[b + 3] = r
    o[b + 4] = ax
    o[b + 5] = ay
    o[b + 6] = az
    o[b + 7] = cutoff
    o[b + 8] = lx
    o[b + 9] = ly
    o[b + 10] = lz
    o[b + 12] = hx
    o[b + 13] = hy
    o[b + 14] = hz
  }
}

fn intOf(x, lo: num, hi: num, what: str): num {
  if typeOf(x) != "number" || floor(x) != x || x < lo || x > hi { throw "mesh.meshlets: {what} is a whole number from {lo} to {hi}, got {x}" }
  return x
}

// meshlets({positions: f32s (x, y, z each), indices: u32s (3 a triangle; left out: the positions' own order),
// maxVertices: 64 (3..256), maxTriangles: 124 (1..256), coneWeight: 0.25 (0..1: how much tighter cones, for culling
// meshlets facing away, count against smaller spheres), prefer: "cull" (meshlets grown by nearness: the default) or
// "build" (made quickly: the triangles in their order, a meshlet ending where they turn past 45 degrees from its
// first's, for a mesher that makes them in order)}): the mesh's triangles in meshlets, {kind: "meshlets", count,
// triangleCount, meshlets, vertices, triangles, bounds, source, positions, maxVertices, maxTriangles, serial}; each
// triangle in one, its winding kept; a gpu fn's Meshlets group on the CPU as it is
pub fn meshlets(d): map {
  if typeOf(d) != "map" { throw "mesh.meshlets: takes \{positions: f32s, indices: u32s}, got {typeOf(d)}" }
  var pos = d.positions
  if typeOf(pos) != "f32s" || pos.len() % 3 != 0 { throw "mesh.meshlets: positions are a f32s, x, y and z each, got {typeOf(pos)}" }
  for i in 0..pos.len() { if !finite(pos[i]) { throw "mesh.meshlets: positions[{i}] isn't finite" } }
  var nv = pos.len() / 3
  var idx = d.indices
  if idx == nil {
    idx = u32s(nv)
    for i in 0..nv { idx[i] = i }
  }
  if typeOf(idx) != "u32s" { throw "mesh.meshlets: indices are a u32s, got {typeOf(idx)}" }
  if idx.len() % 3 != 0 { throw "mesh.meshlets: indices are 3 a triangle, and there are {idx.len()}" }
  for j in 0..idx.len() { if idx[j] >= nv { throw "mesh.meshlets: index {idx[j]} is past the {nv} positions" } }
  var maxV = intOf(d.maxVertices == nil ? 64 : d.maxVertices, 3, 256, "maxVertices")
  var maxT = intOf(d.maxTriangles == nil ? 124 : d.maxTriangles, 1, 256, "maxTriangles")
  var n = idx.len() / 3
  var cw = d.coneWeight == nil ? 0.25 : d.coneWeight
  if typeOf(cw) != "number" || !(cw >= 0 && cw <= 1) { throw "mesh.meshlets: coneWeight is a number from 0 to 1, got {cw}" }
  if d.prefer != nil && d.prefer != "cull" && d.prefer != "build" { throw "mesh.meshlets: prefer is \"cull\" or \"build\", not {d.prefer}" }
  var b = Builder(pos, idx, n, maxV, maxT, cw, d.prefer == "build")
  serial += 1
  var k = b.made
  return {kind: "meshlets", count: k, triangleCount: n, meshlets: k < 1 ? u32s(4) : b.meshlets.slice(0, 4 * k),
          vertices: b.nverts < 1 ? u32s(1) : b.vertices.slice(0, b.nverts), triangles: n < 1 ? u32s(1) : b.triangles,
          bounds: k < 1 ? f32s([0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0]) : b.bounds.slice(0, 16 * k), source: b.source.slice(0, n),
          positions: pos, maxVertices: maxV, maxTriangles: maxT, serial: serial}
}
