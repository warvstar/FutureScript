// std/rays: rays traced through a scene's words by gpu fns, on the CPU here (std/gpu's tests trace them on the GPU)
import "./rays.fut" as rays
import "std/math" as math
import "std/mesh" as mesh
fn err(f) { try { f() } catch e { return "{e}" } return "" }

// a scene's group, as a gpu fn takes it on the CPU
fn W(s: map): map { return {words: s.words} }
fn shoot(w: map, r: map): map { return rays.trace(w, r, 0xff) }
gpu fn shootIn(w: rays.RayScene, r: rays.Ray): rays.RayHit { return rays.trace(w, r, 0xff) }
var sceneSeed = 12345
fn sceneRnd(): num { sceneSeed = (sceneSeed * 16807) % 2147483647 return sceneSeed / 2147483647 }
// the nearest of every triangle, in doubles: what the scene's walk must find
fn nearest(tris: list, r: map): map {
  var best = {hit: false, t: r.tmax, tri: 0}
  for i in 0..tris.len() {
    var a = tris[i][0]
    var e1 = tris[i][1] - a
    var e2 = tris[i][2] - a
    var p = r.dir.cross(e2)
    var det = e1.dot(p)
    if math.abs(det) < 0.000000000001 { continue }
    var s = r.origin - a
    var u = s.dot(p) / det
    var q = s.cross(e1)
    var v = r.dir.dot(q) / det
    var t = e2.dot(q) / det
    if u >= 0 && v >= 0 && u + v <= 1 && t > r.tmin && t < best.t { best = {hit: true, t: t, tri: i} }
  }
  return best
}

test "ray scenes: the nearest triangle a ray hits, a geometry's placed by its instance, as every triangle tried finds" {
  var tris = []
  for i in 0..400 {
    var p = vec3f(sceneRnd() * 20 - 10, sceneRnd() * 20 - 10, sceneRnd() * 20 - 10)
    tris.push([p, p + vec3f(sceneRnd() * 4 - 2, sceneRnd() * 4 - 2, sceneRnd() * 4 - 2), p + vec3f(sceneRnd() * 4 - 2, sceneRnd() * 4 - 2, sceneRnd() * 4 - 2)])
  }
  var s = rays.scene(tris)
  expect s.geometries == 1 && s.instances == 1 && s.triangles == 400 && s.nodes > 100
  // the same triangles as a geometry built quickly, and as clusters of 100 (a cluster's tri the geometry's own index)
  var cs = []
  for i in 0..4 { cs.push(rays.cluster(tris.slice(i * 100, i * 100 + 100))) }
  var clustered = rays.geometry({clusters: cs})
  expect clustered.triangles == 400 && clustered.clusters == 4 && cs[0].kind == "cluster"
  var ways = [W(s), W(rays.scene({instances: [{geometry: rays.geometry({triangles: tris, prefer: "build"})}]})), W(rays.scene({instances: [{geometry: clustered}]}))]
  var hits = 0
  var same = true
  for i in 0..300 {
    var r = {origin: vec3f(sceneRnd(), sceneRnd(), -15), dir: vec3f(sceneRnd() * 0.8 - 0.4, sceneRnd() * 0.8 - 0.4, 1), tmin: 0, tmax: 1000}
    var b = nearest(tris, r)
    if b.hit { hits += 1 }
    for w in ways {
      var h = shoot(w, r)
      if h.hit != b.hit || h.tri != b.tri || math.abs(h.t - b.t) > 0.0001 * b.t { same = false }
    }
  }
  expect same && hits > 60
  // a triangle's u and v, its front (its corners counter-clockwise, seen from the ray), tmin and tmax, nothing to hit
  var one = W(rays.scene([{a: vec3f(0, 0, 0), b: vec3f(4, 0, 0), c: vec3f(0, 4, 0)}]))
  var h = shoot(one, {origin: vec3f(1, 2, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 10})
  expect h.hit && h.t == 5 && h.u == 0.25 && h.v == 0.5 && h.front && h.tri == 0 && h.instance == 0
  expect !shoot(one, {origin: vec3f(1, 2, -5), dir: vec3f(0, 0, 1), tmin: 0, tmax: 10}).front
  expect !shoot(one, {origin: vec3f(1, 2, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 5}).hit
  expect !shoot(one, {origin: vec3f(1, 2, 5), dir: vec3f(0, 0, -1), tmin: 6, tmax: 10}).hit
  expect !shoot(one, {origin: vec3f(3, 3, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 10}).hit
  expect shoot(W(rays.scene([])), {origin: vec3f(0), dir: vec3f(0, 0, 1), tmin: 0, tmax: 10}) == {hit: false, t: 10, u: 0, v: 0, front: false, instance: 0, id: 0, tri: 0, cluster: 0, local: 0, normal: vec3f(0)}
  // instances: a mesh twice, the second twice the size 100 along x; masks pick which a ray sees, and a hit gives its id
  var square = [[vec3f(0, 0, 0), vec3f(1, 0, 0), vec3f(1, 1, 0)], [vec3f(0, 0, 0), vec3f(1, 1, 0), vec3f(0, 1, 0)]]
  var m = mat4x4f(vec4f(2, 0, 0, 0), vec4f(0, 2, 0, 0), vec4f(0, 0, 2, 0), vec4f(100, 0, 0, 1))
  var sq = rays.geometry(square)
  var twoScene = rays.scene({instances: [{geometry: sq, mask: 1}, {geometry: sq, transform: m, mask: 2, id: 77}]})
  var two = W(twoScene)
  expect twoScene.geometries == 1 && twoScene.instances == 2
  var far = {origin: vec3f(101.5, 0.5, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100}
  var hf = shoot(two, far)
  expect hf.hit && hf.instance == 1 && hf.id == 77 && hf.tri == 0 && hf.t == 5 && hf.u == 0.5 && hf.v == 0.25
  expect !rays.trace(two, far, 1).hit && rays.trace(two, far, 3).hit
  var near = {origin: vec3f(0.25, 0.5, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100}
  var hn = shoot(two, near)
  expect hn.instance == 0 && hn.id == 0 && hn.tri == 1
  expect rays.occluded(two, near, 1) && !rays.occluded(two, near, 2) && !rays.occluded(two, far, 1) && rays.occluded(two, far, 2)
  // a geometry of positions and indices
  var quad = rays.geometry({positions: f32s([0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0]), indices: u32s([0, 1, 2, 0, 2, 3])})
  var hq = shoot(W(rays.scene({instances: [{geometry: quad}, {geometry: sq, transform: m}]})), {origin: vec3f(0.25, 0.75, 1), dir: vec3f(0, 0, -1), tmin: 0, tmax: 9})
  expect hq.hit && hq.tri == 1 && hq.instance == 0
  // a scene of the same geometries shares their place (key, top): only its instances and top differ
  var moved = rays.scene({instances: [{geometry: sq, mask: 1}, {geometry: sq, transform: m, mask: 2, id: 78}]})
  expect moved.key == twoScene.key && moved.top == twoScene.top && moved.key != rays.scene({instances: [{geometry: quad}]}).key
  expect err(fn() { rays.scene({instances: [{geometry: square}]}) }).has("an instance's geometry is a geometry (rays.geometry's)")
  expect err(fn() { rays.scene({instances: [{geometry: cs[0]}]}) }).has("gather clusters with rays.geometry(\{clusters")
  expect err(fn() { rays.scene({instances: [{geometry: sq, mask: 256}]}) }).has("mask is 0..255")
  expect err(fn() { rays.geometry([[vec3f(0), vec3f(1)]]) }).has("a triangle is [a, b, c] or \{a, b, c}")
  expect err(fn() { rays.cluster(tris) }).has("a cluster holds at most 256 triangles, got 400")
  expect err(fn() { rays.geometry({triangles: square, structure: "kd"}) }).has("a geometry of triangles is a bvh")
  expect !shoot({words: u32s(8)}, near).hit  // (not a scene's words: nothing to hit)
  // in a gpu fn as from plain code, its scene a read-only storage buffer of the group RayScene
  expect shootIn(two, far) == hf
  var info = wgsl(shootIn)
  expect info.wgsl.has("var<storage, read> RayScene_words: array<u32>;") && info.groups[0].name == "RayScene" && info.groups[0].resources[0].type == "read-only-storage"
}

// the nearest of every voxel (a cube from x, y, z to each + 1), in doubles: what the octree's walk must find
fn nearestVoxel(vox: list, r: map): map {
  var best = {hit: false, t: r.tmax, value: 0, axis: 0}
  var o = [r.origin.x, r.origin.y, r.origin.z]
  var d = [r.dir.x, r.dir.y, r.dir.z]
  for v in vox {
    var t0 = r.tmin
    var t1 = best.t
    var axis = -1
    for k in 0..3 {
      var a = (v[k] - o[k]) / d[k]
      var b = (v[k] + 1 - o[k]) / d[k]
      var n = math.min(a, b)
      if n > t0 { t0 = n axis = k }
      t1 = math.min(t1, math.max(a, b))
    }
    if t0 <= t1 && axis >= 0 && t0 > r.tmin && t0 < best.t { best = {hit: true, t: t0, value: v[3], axis: axis} }
  }
  return best
}

test "ray scenes: voxels in a sparse octree, beside triangles, as every voxel tried finds" {
  var pts = []
  var vox = []
  for i in 0..300 {
    var v = [floor(sceneRnd() * 16), floor(sceneRnd() * 16), floor(sceneRnd() * 16), 1 + floor(sceneRnd() * 9)]
    var dup = false
    for u in vox { if u[0] == v[0] && u[1] == v[1] && u[2] == v[2] { dup = true } }
    if dup { continue }
    vox.push(v)
    for k in 0..4 { pts.push(v[k]) }
  }
  var g = rays.geometry({voxels: {size: 16, points: u32s(pts)}})
  expect g.kind == "voxels" && g.structure == "svo" && g.voxels == vox.len()
  var ws = rays.scene({instances: [{geometry: g}]})
  var w = W(ws)
  expect ws.kinds == "voxels"
  var hits = 0
  var same = true
  for i in 0..300 {
    var r = {origin: vec3f(sceneRnd() * 16, sceneRnd() * 16, -10), dir: vec3f(sceneRnd() * 0.6 - 0.3, sceneRnd() * 0.6 - 0.3, 1), tmin: 0, tmax: 100}
    var h = shoot(w, r)
    var b = nearestVoxel(vox, r)
    if b.hit { hits += 1 }
    if h.hit != b.hit || (b.hit && (h.tri != b.value || math.abs(h.t - b.t) > 0.0001 * b.t || math.abs(h.normal[b.axis]) != 1)) { same = false }
  }
  expect same && hits > 100
  // a solid block is one node: 8 of a value gathered, and again up
  var cells = u8s(8 * 8 * 8)
  for i in 0..512 { cells[i] = 5 }
  var solid = rays.geometry({voxels: {size: 8, cells: cells}})
  expect solid.nodes == 1 && solid.voxels == 512
  var hs = shoot(W(rays.scene({instances: [{geometry: solid}]})), {origin: vec3f(2.5, 3.25, 20), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100})
  expect hs.hit && hs.t == 12 && hs.tri == 5 && hs.u == 2.5 / 8 && hs.v == 3.25 / 8 && hs.normal == vec3f(0, 0, 1)
  // beside triangles, a scene of both kinds; a voxel's normal turned with its instance
  var turn = mat4x4f(vec4f(0, 0, -1, 0), vec4f(0, 1, 0, 0), vec4f(1, 0, 0, 0), vec4f(0, 0, 0, 1))
  var ms = rays.scene({instances: [{geometry: solid, transform: turn, id: 4}, {geometry: rays.geometry([[vec3f(20, 0, 0), vec3f(24, 0, 0), vec3f(20, 4, 0)]])}]})
  var mixed = W(ms)
  expect ms.kinds == "triangles voxels"
  var hm = shoot(mixed, {origin: vec3f(1, 1, -20), dir: vec3f(0, 0, 1), tmin: 0, tmax: 100})
  expect hm.hit && hm.id == 4 && hm.t == 12 && hm.normal == vec3f(0, 0, -1)
  var ht = shoot(mixed, {origin: vec3f(21, 1, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100})
  expect ht.hit && ht.instance == 1 && ht.front && ht.normal == vec3f(0, 0, 1)
  // a walk of one kind passes the others by
  expect !rays.traceOnly(mixed, {origin: vec3f(1, 1, -20), dir: vec3f(0, 0, 1), tmin: 0, tmax: 100}, 0xff, rays.TRIANGLES).hit
  expect rays.traceOnly(mixed, {origin: vec3f(21, 1, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100}, 0xff, rays.TRIANGLES).hit
  expect rays.occludedOnly(mixed, {origin: vec3f(1, 1, -20), dir: vec3f(0, 0, 1), tmin: 0, tmax: 100}, 0xff, rays.VOXELS)
  expect err(fn() { rays.geometry({voxels: {size: 6, cells: u8s(216)}}) }).has("voxels' size is a power of 2")
  expect err(fn() { rays.geometry({voxels: {size: 4, points: u32s([4, 0, 0, 1])}}) }).has("is outside size 4")
  expect err(fn() { rays.geometry({voxels: {size: 4, cells: u8s(64)}, structure: "bvh"}) }).has("a geometry of voxels is an svo")
}

// rays.build: a geometry built by gpu compute fns (on the GPU by std/gpu's g.runner(), here by gpuDispatch): voxels
// word for word as rays.geometry builds them; triangles in a linear BVH, each ray finding what every triangle tried does
fn sameWords(a: u32s, b: u32s): bool {
  if a.len() != b.len() { return false }
  for i in 0..a.len() { if a[i] != b[i] { return false } }
  return true
}
test "ray scenes: geometries built by gpu compute fns, voxels as rays.geometry's and triangles in a linear BVH" {
  var r = rays.cpu()
  for n in [1, 2, 8] {
    var cells = u8s(n * n * n)
    for i in 0..cells.len() { var x = sceneRnd() cells[i] = x < 0.4 ? 0 : x < 0.9 ? 3 : 5 }
    if n == 8 { for i in 0..8 { cells[(i & 1) + 8 * ((i >> 1) & 1) + 64 * (i >> 2)] = 2 } }  // (8 the same: one node)
    var want = rays.geometry({voxels: {size: n, cells: cells}})
    var got = rays.build(r, {voxels: {size: n, cells: cells}})
    expect sameWords(got.words, want.words) && got.voxels == want.voxels && got.nodes == want.nodes && got.size == want.words.len()
    var wide = u32s(cells.len())
    for i in 0..cells.len() { wide[i] = cells[i] * 1000 }
    expect sameWords(rays.build(r, {voxels: {size: n, cells: wide}}).words, rays.geometry({voxels: {size: n, cells: wide}}).words)
  }
  var pts = []
  for i in 0..120 { pts.push(floor(sceneRnd() * 8)) pts.push(floor(sceneRnd() * 8)) pts.push(floor(sceneRnd() * 8)) pts.push(sceneRnd() < 0.2 ? 0 : 1 + floor(sceneRnd() * 3)) }
  var p = u32s(pts)
  expect sameWords(rays.build(r, {voxels: {size: 8, points: p}}).words, rays.geometry({voxels: {size: 8, points: p}}).words)
  expect sameWords(rays.build(r, {voxels: {size: 4, cells: u8s(64)}}).words, rays.geometry({voxels: {size: 4, cells: u8s(64)}}).words)
  // triangles: every ray's nearest, as every triangle tried finds (two the same: their codes the same)
  var tris = []
  for i in 0..150 {
    var q = vec3f(sceneRnd() * 20 - 10, sceneRnd() * 20 - 10, sceneRnd() * 20 - 10)
    tris.push([q, q + vec3f(sceneRnd() * 4 - 2, sceneRnd() * 4 - 2, sceneRnd() * 4 - 2), q + vec3f(sceneRnd() * 4 - 2, sceneRnd() * 4 - 2, sceneRnd() * 4 - 2)])
  }
  tris.push(tris[3])
  var bvh = rays.build(r, tris)
  expect bvh.kind == "triangles" && bvh.triangles == 151 && bvh.nodes == 301 && bvh.words.len() == bvh.size
  var w = W(rays.scene({instances: [{geometry: bvh}]}))
  var same = true
  var hits = 0
  for i in 0..200 {
    var ray = {origin: vec3f(sceneRnd(), sceneRnd(), -15), dir: vec3f(sceneRnd() * 0.8 - 0.4, sceneRnd() * 0.8 - 0.4, 1), tmin: 0, tmax: 1000}
    var b = nearest(tris, ray)
    var h = shoot(w, ray)
    if b.hit { hits += 1 }
    if h.hit != b.hit || (b.hit && math.abs(h.t - b.t) > 0.0001 * b.t) { same = false }
  }
  expect same && hits > 30
  // by positions and indices; one triangle (a leaf at the root); none
  var pos = f32s([0, 0, 0, 4, 0, 0, 0, 4, 0, 9, 9, 9])
  var one = rays.build(r, {positions: pos, indices: u32s([0, 1, 2])})
  expect one.nodes == 1 && shoot(W(rays.scene({instances: [{geometry: one}]})), {origin: vec3f(1, 1, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 10}).t == 5
  var none = rays.build(r, [])
  expect none.triangles == 0 && !shoot(W(rays.scene({instances: [{geometry: none}]})), {origin: vec3f(1, 1, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 10}).hit
  expect err(fn() { rays.build(r, {positions: pos, indices: u32s([0, 1, 7])}) }).has("index 7 is past the 4 positions")
  expect err(fn() { rays.build(r, {voxels: {size: 4, points: u32s([4, 0, 0, 1])}}) }).has("rays.build: voxel (4, 0, 0) is outside size 4")
  expect err(fn() { rays.build(r, {clusters: []}) }).has("clusters and meshlets are gathered by rays.geometry")
}

// a sphere of radius 5, its triangles sharing their corners
fn ball(rings: num, segs: num): map {
  var pos = []
  for r in 0..rings + 1 {
    var th = math.pi * r / rings
    for s in 0..segs {
      var ph = 2 * math.pi * s / segs
      for x in [5 * math.sin(th) * math.cos(ph), 5 * math.sin(th) * math.sin(ph), 5 * math.cos(th)] { pos.push(x) }
    }
  }
  var idx = []
  for r in 0..rings {
    for s in 0..segs {
      var a = r * segs + s
      var b = r * segs + (s + 1) % segs
      if r > 0 { for k in [a, a + segs, b] { idx.push(k) } }
      if r < rings - 1 { for k in [b, a + segs, b + segs] { idx.push(k) } }
    }
  }
  return {positions: f32s(pos), indices: u32s(idx)}
}

test "ray scenes: a mesh's meshlets, each a cluster, a hit naming its meshlet and its triangle there and the mesh's" {
  var b = ball(20, 28)
  var m = mesh.meshlets({positions: b.positions, indices: b.indices, maxVertices: 64, maxTriangles: 96})
  var g = rays.geometry({meshlets: m})
  var plain = rays.geometry(b)
  expect g.kind == "triangles" && g.triangles == m.triangleCount && g.clusters == m.count && m.count > 10
  var ws = W(rays.scene({instances: [{geometry: g}]}))
  var wp = W(rays.scene({instances: [{geometry: plain}]}))
  var same = true
  var hits = 0
  var named = true
  for i in 0..300 {
    var o = vec3f(sceneRnd() * 30 - 15, sceneRnd() * 30 - 15, sceneRnd() * 30 - 15)
    var r = {origin: o, dir: vec3f(sceneRnd() * 8 - 4, sceneRnd() * 8 - 4, sceneRnd() * 8 - 4) - o, tmin: 0, tmax: 1000}
    var h = shoot(ws, r)
    var p = shoot(wp, r)
    // the same triangle where the mesh's own geometry finds it, at the same t
    if h.hit != p.hit || h.tri != p.tri || h.t != p.t || h.front != p.front { same = false }
    if p.hit && (p.cluster != 0 || p.local != p.tri) { named = false }
    if h.hit {
      hits += 1
      if h.cluster >= m.count || h.local >= m.meshlets[4 * h.cluster + 3] || m.source[m.meshlets[4 * h.cluster + 1] + h.local] != h.tri { named = false }
    }
  }
  expect same && named && hits > 200
  // clusters: a hit's cluster its index in them, local its index there
  var tris = []
  for i in 0..60 {
    var p = vec3f(sceneRnd() * 10 - 5, sceneRnd() * 10 - 5, 0)
    tris.push([p, p + vec3f(1, 0, 0), p + vec3f(0, 1, 0)])
  }
  var cs = []
  for i in 0..3 { cs.push(rays.cluster(tris.slice(i * 20, i * 20 + 20))) }
  var wc = W(rays.scene({instances: [{geometry: rays.geometry({clusters: cs})}]}))
  var ok = true
  var ch = 0
  for i in 0..200 {
    var h = shoot(wc, {origin: vec3f(sceneRnd() * 10 - 5, sceneRnd() * 10 - 5, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100})
    if h.hit { ch += 1 if h.tri != h.cluster * 20 + h.local || h.local >= 20 { ok = false } }
  }
  expect ok && ch > 20
  expect err(fn() { rays.geometry({meshlets: {kind: "cluster"}}) }).has("meshlets are std/mesh's (mesh.meshlets), got a cluster")
  expect err(fn() { rays.build(rays.cpu(), {meshlets: m}) }).has("clusters and meshlets are gathered by rays.geometry")
}
