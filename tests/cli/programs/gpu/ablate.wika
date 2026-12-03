import "std/gpu"
var g = gpu.open({headless: true, width: 1024, height: 1024})
type Tri = {position: vec4f, shade: num}
gpu vertex fn triVs(v: VertexIn): Tri {
  var pts = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  var p = pts[v.index]
  return {position: vec4f(p, 0, 1), shade: p.x * 0.25 + 0.25}
}
gpu fragment fn triFs(o: Tri, f: FragmentIn): vec4f {
  var s = o.shade
  for i in 0..300 { s = s * 1.0001 + 0.0001 }
  return vec4f(s, f.coord.y / 1024, 0, 1)
}
var p = g.render({vertex: triVs, fragment: triFs})
for i in 0..10 { g.frame(0x102030).draw(p, nil, 3)  var px = g.pixels()  frameMark() }
