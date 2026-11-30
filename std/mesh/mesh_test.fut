// std/mesh: meshlets, each triangle in one, within their limits, their bounds holding them and their cones culling only
// what faces away (std/gpu's tests read them on the GPU)
import "./mesh.fut" as mesh
import "std/math" as math
fn err(f) { try { f() } catch e { return "{e}" } return "" }

var sd = 777
fn rnd(): num { sd = (sd * 16807) % 2147483647 return sd / 2147483647 }

// a w by h grid of quads in the z = 0 plane, each two triangles counter-clockwise seen from +z
fn grid(w: num, h: num): map {
  var pos = f32s(3 * (w + 1) * (h + 1))
  for y in 0..h + 1 {
    for x in 0..w + 1 {
      var i = y * (w + 1) + x
      pos[3 * i] = x
      pos[3 * i + 1] = y
    }
  }
  var idx = []
  for y in 0..h {
    for x in 0..w {
      var a = y * (w + 1) + x
      for k in [a, a + 1, a + w + 2, a, a + w + 2, a + w + 1] { idx.push(k) }
    }
  }
  return {positions: pos, indices: u32s(idx)}
}
// a sphere of radius 5 about (1, 2, 3), its triangles counter-clockwise seen from outside
fn ball(rings: num, segs: num): map {
  var pos = []
  for r in 0..rings + 1 {
    var th = math.pi * r / rings
    for s in 0..segs {
      var ph = 2 * math.pi * s / segs
      pos.push(1 + 5 * math.sin(th) * math.cos(ph))
      pos.push(2 + 5 * math.sin(th) * math.sin(ph))
      pos.push(3 + 5 * math.cos(th))
    }
  }
  var idx = []
  for r in 0..rings {
    for s in 0..segs {
      var a = r * segs + s
      var b = r * segs + (s + 1) % segs
      var c = a + segs
      var d = b + segs
      if r > 0 { for k in [a, c, b] { idx.push(k) } }
      if r < rings - 1 { for k in [b, c, d] { idx.push(k) } }
    }
  }
  return {positions: f32s(pos), indices: u32s(idx)}
}

gpu fn cornerOf(m: mesh.Meshlets, i: u32, t: u32, k: u32): u32 { return mesh.corner(m, i, t, k) }
gpu fn awayFrom(m: mesh.Meshlets, i: u32, eye: vec3f): bool { return mesh.backfacing(m, i, eye) }
gpu fn sphereOf(m: mesh.Meshlets, i: u32): vec4f { return mesh.sphere(m, i) }
gpu fn countOf(m: mesh.Meshlets, i: u32): u32 { return mesh.meshlet(m, i).triangleCount }

// each triangle once, each meshlet within its limits, its corners the mesh's (its winding kept), its vertices its own
fn whole(d: map, m: map): bool {
  var n = d.indices.len() / 3
  var seen = u8s(n)
  var ok = m.kind == "meshlets" && m.triangleCount == n && m.source.len() == n && m.meshlets.len() == 4 * m.count
  var tris = 0
  for i in 0..m.count {
    var vo = m.meshlets[4 * i]
    var to = m.meshlets[4 * i + 1]
    var vc = m.meshlets[4 * i + 2]
    var tc = m.meshlets[4 * i + 3]
    if to != tris || vc > m.maxVertices || tc > m.maxTriangles || tc == 0 || vc == 0 { ok = false }
    var mine = {}
    for v in 0..vc { if mine[m.vertices[vo + v]] != nil { ok = false } mine[m.vertices[vo + v]] = 1 }
    for t in 0..tc {
      var s = m.source[to + t]
      if seen[s] == 1 { ok = false }
      seen[s] = 1
      var w = m.triangles[to + t]
      for k in 0..3 {
        if ((w >> (8 * k)) & 255) >= vc { ok = false }
        if cornerOf(m, i, t, k) != d.indices[3 * s + k] { ok = false }
      }
    }
    if countOf(m, i) != tc { ok = false }
    tris += tc
  }
  for s in 0..n { if seen[s] == 0 { ok = false } }
  return ok && tris == n
}
// each meshlet's sphere and box holding its vertices
fn held(m: map): bool {
  var p = m.positions
  var ok = true
  for i in 0..m.count {
    var s = sphereOf(m, i)
    var b = 16 * i
    for v in 0..m.meshlets[4 * i + 2] {
      var k = 3 * m.vertices[m.meshlets[4 * i] + v]
      var q = vec3f(p[k], p[k + 1], p[k + 2])
      if q.distance(s.xyz) > s.w { ok = false }
      for a in 0..3 { if p[k + a] < m.bounds[b + 8 + a] || p[k + a] > m.bounds[b + 12 + a] { ok = false } }
    }
  }
  return ok
}
// over eyes about it: a meshlet backfacing only when every triangle of it faces away (in doubles); how many were
fn culls(d: map, m: map, eyes: num): map {
  var p = d.positions
  var ok = true
  var away = 0
  var tried = 0
  for e in 0..eyes {
    var eye = vec3f(rnd() * 40 - 19, rnd() * 40 - 18, rnd() * 40 - 17)
    for i in 0..m.count {
      tried += 1
      if !awayFrom(m, i, eye) { continue }
      away += 1
      for t in 0..m.meshlets[4 * i + 3] {
        var s = m.source[m.meshlets[4 * i + 1] + t]
        var a = 3 * d.indices[3 * s]
        var b = 3 * d.indices[3 * s + 1]
        var c = 3 * d.indices[3 * s + 2]
        var ax = p[a]
        var ay = p[a + 1]
        var az = p[a + 2]
        var e1 = [p[b] - ax, p[b + 1] - ay, p[b + 2] - az]
        var e2 = [p[c] - ax, p[c + 1] - ay, p[c + 2] - az]
        var n = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
        var facing = n[0] * (eye.x - ax) + n[1] * (eye.y - ay) + n[2] * (eye.z - az)
        if facing > 0 { ok = false }
      }
    }
  }
  return {ok: ok, away: away, tried: tried}
}

test "meshlets: each triangle in one, within their limits, their corners the mesh's, their bounds holding them" {
  var g = grid(48, 40)
  var m = mesh.meshlets(g)
  expect whole(g, m) && held(m) && m.maxVertices == 64 && m.maxTriangles == 124
  // a grid's meshlets nearly full: 64 vertices hold 98 triangles at most as a square
  expect m.count <= int(3840 / 80) + 1
  // a sphere's, smaller limits, a cone each: some culled from outside, none wrongly
  var b = ball(24, 32)
  for lim in [[64, 124], [128, 128], [256, 256], [32, 16], [3, 1]] {
    var bm = mesh.meshlets({positions: b.positions, indices: b.indices, maxVertices: lim[0], maxTriangles: lim[1]})
    expect whole(b, bm) && held(bm)
  }
  var bm = mesh.meshlets(b)
  var c = culls(b, bm, 40)
  expect c.ok && c.away > c.tried / 6
  // a flat grid's from below: every meshlet faces away; from above none
  var below = 0
  var above = 0
  for i in 0..m.count {
    if awayFrom(m, i, vec3f(20, 20, -30)) { below += 1 }
    if awayFrom(m, i, vec3f(20, 20, 30)) { above += 1 }
  }
  expect below == m.count && above == 0
}

test "meshlets: of triangles sharing nothing, gathered by where they are; of none; what they take" {
  // a soup: each triangle its own 3 vertices, so 21 to a meshlet of 64; neighbours together, so their spheres small
  var pos = []
  for i in 0..600 {
    var x = rnd() * 100
    var y = rnd() * 100
    var z = rnd() * 100
    for k in [x, y, z, x + 1, y, z, x, y + 1, z] { pos.push(k) }
  }
  var d = {positions: f32s(pos), indices: nil}
  var m = mesh.meshlets(d)
  var idx = u32s(1800)
  for i in 0..1800 { idx[i] = i }
  expect whole({positions: d.positions, indices: idx}, m) && held(m) && m.count == 29
  var r = 0
  for i in 0..m.count { r += sphereOf(m, i).w }
  expect r / m.count < 40
  // a degenerate triangle (a corner twice) and one of no area: in a meshlet, culling nothing alone
  var odd = mesh.meshlets({positions: f32s([0, 0, 0, 1, 0, 0, 2, 0, 0]), indices: u32s([0, 0, 1, 0, 1, 2])})
  expect odd.count == 1 && odd.meshlets[2] == 3 && odd.bounds[7] == 1 && !awayFrom(odd, 0, vec3f(0, 0, 5))
  var none = mesh.meshlets({positions: f32s(0), indices: u32s(0)})
  expect none.count == 0 && none.triangleCount == 0 && none.source.len() == 0
  expect err(fn() { mesh.meshlets([1, 2]) }).has("takes \{positions")
  expect err(fn() { mesh.meshlets({positions: f32s(4)}) }).has("x, y and z each")
  expect err(fn() { mesh.meshlets({positions: f32s(9), indices: u32s([0, 1, 3])}) }).has("index 3 is past the 3 positions")
  expect err(fn() { mesh.meshlets({positions: f32s(9), indices: u32s([0, 1])}) }).has("3 a triangle")
  expect err(fn() { mesh.meshlets({positions: f32s(9), maxVertices: 300}) }).has("maxVertices is a whole number from 3 to 256")
  expect err(fn() { mesh.meshlets({positions: f32s(9), maxTriangles: 0}) }).has("maxTriangles is a whole number from 1 to 256")
}

test "meshlets: culled by a compute fn on the CPU, only those wholly out of view or facing away" {
  var b = ball(24, 32)  // (radius 5 about (1, 2, 3))
  var m = mesh.meshlets({positions: b.positions, indices: b.indices, maxTriangles: 48})
  var p = b.positions
  var f = 1 / math.tan(math.pi / 6)
  var a = 50 / (1 - 50)
  // looking down -z from (0, 0, 12): the sphere's right side past the view's edge at x = 3.5 there (a narrower view)
  var clip = mat4x4f(vec4f(2 * f, 0, 0, 0), vec4f(0, 2 * f, 0, 0), vec4f(0, 0, a, -1), vec4f(0, 0, -12 * a + a, 12))
  for cones in [0, 1] {
    var view = {clip: clip, eye: vec3f(0, 0, 12), cones: cones}
    var o = {draw: u32s([0, 1, 0, 0]), drawn: u32s(m.triangleCount)}
    gpuDispatch(mesh.cull, {workgroups: int((m.count + 63) / 64), groups: {Meshlets: m, Culled: o}, immediates: view})
    var kept = u8s(m.count)
    for i in 0..o.draw[0] / 3 { kept[o.drawn[i] >> 8] = 1 }
    var ok = true
    var out = 0
    for i in 0..m.count {
      var vo = m.meshlets[4 * i]
      var to = m.meshlets[4 * i + 1]
      // each triangle drawn once a meshlet is kept, in order
      var mine = 0
      for j in 0..o.draw[0] / 3 { if (o.drawn[j] >> 8) == i { if (o.drawn[j] & 255) != mine { ok = false } mine += 1 } }
      if kept[i] == 1 { if mine != m.meshlets[4 * i + 3] { ok = false } continue }
      out += 1
      // culled: all its vertices outside one of the view's planes, or (cones) every triangle facing away
      var outside = false
      for k in 0..6 {
        var all = true
        for v in 0..m.meshlets[4 * i + 2] {
          var q = 3 * m.vertices[vo + v]
          var c = clip * vec4f(p[q], p[q + 1], p[q + 2], 1)
          var d = [c.w + c.x, c.w - c.x, c.w + c.y, c.w - c.y, c.z, c.w - c.z][k]
          if d >= 0 { all = false }
        }
        if all { outside = true }
      }
      var away = cones == 1
      for t in 0..m.meshlets[4 * i + 3] {
        var s = m.source[to + t]
        var ia = 3 * b.indices[3 * s]
        var ib = 3 * b.indices[3 * s + 1]
        var ic = 3 * b.indices[3 * s + 2]
        var e1 = vec3f(p[ib] - p[ia], p[ib + 1] - p[ia + 1], p[ib + 2] - p[ia + 2])
        var e2 = vec3f(p[ic] - p[ia], p[ic + 1] - p[ia + 1], p[ic + 2] - p[ia + 2])
        if e1.cross(e2).dot(vec3f(0, 0, 12) - vec3f(p[ia], p[ia + 1], p[ia + 2])) > 0 { away = false }
      }
      if !outside && !away { ok = false }
    }
    expect ok && out > (cones == 1 ? m.count / 3 : 1) && o.draw[1] == 1
  }
}

test "meshlets: made quickly in the order given, a meshlet ending at its limits or where the triangles turn" {
  // a grid's quads, then a wall's (facing +x), then the grid again: in order, never mixed across the turns
  var g = grid(12, 12)
  var pos = []
  for x in g.positions { pos.push(x) }
  var base = pos.len() / 3
  for y in 0..3 {
    for z in 0..3 {
      for k in [0, y, z, 0, y, z + 1, 0, y + 1, z + 1, 0, y + 1, z] { pos.push(k) }
    }
  }
  var idx = []
  for i in g.indices { idx.push(i) }
  var wall = idx.len() / 3
  for q in 0..9 {
    var a = base + 4 * q
    for k in [a, a + 2, a + 1, a, a + 3, a + 2] { idx.push(k) }
  }
  for i in g.indices { idx.push(i) }
  var d = {positions: f32s(pos), indices: u32s(idx)}
  var m = mesh.meshlets({positions: d.positions, indices: d.indices, maxVertices: 64, maxTriangles: 40, prefer: "build"})
  var n = idx.len() / 3
  var inOrder = true
  for i in 0..n { if m.source[i] != i { inOrder = false } }
  expect whole(d, m) && held(m) && inOrder
  // each meshlet one way: its cone flat (cutoff 0, near enough) and the wall's 18 triangles in meshlets of their own
  var flat = true
  var walls = 0
  for i in 0..m.count {
    if m.bounds[16 * i + 7] > 0.001 { flat = false }
    if m.bounds[16 * i + 4] < -0.9 || m.bounds[16 * i + 4] > 0.9 {
      walls += m.meshlets[4 * i + 3]
      if m.meshlets[4 * i + 1] < wall || m.meshlets[4 * i + 1] + m.meshlets[4 * i + 3] > wall + 18 { flat = false }
    }
  }
  expect flat && walls == 18
  expect err(fn() { mesh.meshlets({positions: f32s(9), prefer: "fast"}) }).has("prefer is \"cull\" or \"build\", not fast")
}
