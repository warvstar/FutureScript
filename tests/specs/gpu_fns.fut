// gpu fn: a function that also runs on the GPU. On the CPU it is an ordinary function; its WGSL (wgsl(f)) is what
// std/gpu runs. Its values are numbers (f32 on the GPU), u32 whole numbers, bools and vectors: vec2f, vec3f, vec4f,
// which on the CPU are f32s of 2, 3 and 4. It reads its file's gpu vars: numbers, and tables of them, that never change.
import "std/math" as math
import "../lib/glow.fut" as glow
fn err(f) { try { f() } catch e { return "{e}" } return "" }
fn compileErr(src) { return run({source: src}).err }

test "vectors: made, read, swizzled, and computed elementwise" {
  var a = vec2f(1, 2)
  var b = vec2f(3, 5)
  expect a + b == vec2f(4, 7)  // (a vector is a value: == compares its components, anywhere)
  expect a * 2 == vec2f(2, 4)
  expect 1 - a == vec2f(0, -1)
  expect -b == vec2f(-3, -5)
  expect b % 2 == vec2f(1, 1)
  expect b / a == vec2f(3, 2.5)
  expect a.x == 1 && a.y == 2
  expect a.yx == vec2f(2, 1)
  var c = vec4f(1, 2, 3, 4)
  expect c.rgb == vec3f(1, 2, 3)
  expect c.wzyx == vec4f(4, 3, 2, 1)
  expect c.a == 4
  expect vec3f(3, 0, 4).length() == 5 && a.dot(b) == 13
  expect vec2f(3, 4).normalize() == vec2f(0.6, 0.8)
  expect vec3f(1, 0, 0).cross(vec3f(0, 1, 0)) == vec3f(0, 0, 1)
  expect a == vec2f(1, 2) && a != vec2f(1, 3) && typeOf(a) == "vec2f" && "{c}" == "vec4f(1, 2, 3, 4)"
  var each = []
  for x in a { each.push(x * 10) }
  expect len(c) == 4 && c[3] == 4 && each == [10, 20] && f32s(a) == f32s([1, 2])
  expect {vec2f(1, 2): "k"}[a] == "k"  // (by value, as a map's key too)
  expect freeze({p: a}).p == a && json(a) == "[1, 2]"
  expect err(fn() { a.z }).has(".z of a vec2f: it has no z")
  expect err(fn() { a + c }).has("vectors of different sizes: vec2f and vec4f")
  expect err(fn() { a.q }).has("has no field 'q'")
}

test "vec2f, vec3f and vec4f are types: a vector of that size" {
  var f = fn(v: vec3f): vec3f { return v * 2 }
  expect f(vec3f(1, 2, 3)) == vec3f(2, 4, 6)
  expect err(fn() { f(vec2f(1, 2)) }).has("must be vec3f")
  expect err(fn() { f(f32s(3)) }).has("must be vec3f")  // (an f32s is a buffer: f32s(v) and vec3f(...) convert)
}

gpu fn wave(x: f32, t: f32): f32 {
  var y = math.sin(x * 2 + t) ** 2
  for i in 0..3 { y += i % 2 }
  return x > 0 ? y : -y
}
gpu fn shade(uv: vec2f, t: f32): vec4f {
  var c = uv * 0.5 + vec2f(wave(uv.x, t), 0)
  if c.length() > 1 { c = c.normalize() } else if c.x < 0 { c = -c }
  return vec4f(c.x, c.y, 0, 1)
}

test "a gpu fn runs on the CPU like any fn" {
  expect wave(0.5, 0) > 1.7 && wave(-0.5, 0) < -1.7
  expect shade(vec2f(0, 0), 0) == vec4f(1, 0, 0, 1)  // wave(0, 0) is -1, and c = -c makes it 1
}

test "wgsl(f): its WGSL, with the gpu fns it calls, and its signature" {
  var w = wgsl(shade)
  expect w.entry == "gpu_fns_shade" && w.name == "shade" && w.result == "vec4f"
  expect w.names == ["uv", "t"]
  expect w.types == ["vec2f", "f32"]
  expect w.wgsl.has("fn gpu_fns_shade(p_uv: vec2f, p_t: f32) -> vec4f \{")
  expect w.wgsl.has("fn gpu_fns_wave(p_x: f32, p_t: f32) -> f32 \{")
  expect w.wgsl.has("(sin(((l_x * 2.0) + l_t)) * sin(((l_x * 2.0) + l_t)))")  // x ** 2 is x * x; numbers are f32
  expect w.wgsl.has("select((-l_y), l_y, (l_x > 0.0))")                   // ?: is select
  expect w.wgsl.has("(l_i - 2.0 * floor(l_i / 2.0))")                     // % keeps the divisor's sign, as fut's does
  expect w.wgsl.has("normalize(l_c)") && w.wgsl.has("length(l_c)")       // vector methods are WGSL's builtins
  expect err(fn() { wgsl(err) }).has("err is not a gpu fn")
}

test "what the GPU doesn't have is a compile error, saying what to write" {
  expect compileErr("gpu fn f(x): f32 \{ return x }").has("give each parameter of a gpu fn a type: x: f32 [gpu]")
  expect compileErr("var K = 2\ngpu fn f(x: f32): f32 \{ return x * K }").has("pass K in as a parameter")
  expect compileErr("gpu fn f(x: f32): f32 \{ print(x) return x }").has("print is not a gpu fn of this file")
  expect compileErr("gpu fn f(x: f32): f32 \{ return f(x) }").has("can't call itself")
  expect compileErr("gpu fn f(v: vec2f): vec2f \{ v.x = v return v }").has("a component is a number, not vec2f")
  expect compileErr("gpu fn f(x: f32): str \{ return \"\" }").has("not str")
  expect compileErr("fn h(x) \{ return x }\ngpu fn f(x: f32): f32 \{ return h(x) }").has("h is not a gpu fn of this file")
  expect compileErr("import \"std/math\" as math\ngpu fn f(x: f32): f32 \{ return math.hypot(x, x) }").has("not math.hypot")
}

test "u32 is a type: a whole number from 0 to 2^32 - 1" {
  var f = fn(x: u32): u32 { return x }
  expect f(0) == 0 && f(4294967295) == 4294967295
  expect err(fn() { f(-1) }).has("must be u32")
  expect err(fn() { f(1.5) }).has("must be u32")
  expect err(fn() { f(4294967296) }).has("must be u32")
}

// Two rows of eight 4-bit inks, as a sprite or a pattern stores them
gpu var INKS: list<list<u32>> = [
  [0x12345678, 0x9abcdef0],
  [0x00000000, 0xffffffff]
]
gpu var MASK: u32 = 15
gpu var WEIGHTS = [0.25, 0.5]  // an f32 table
gpu fn ink(row: u32, i: u32): u32 {
  return (INKS[row][i >> 3] >> ((7 - (i & 7)) * 4)) & MASK
}
gpu fn inkShade(row: u32, i: u32): f32 {
  var k = ink(row, i)            // a u32 local
  var w = WEIGHTS[i % 2]         // an f32 from a table
  return k == 15 ? 1 : f32(k) * w  // a u32 meets an f32 as num(k)
}

test "u32s and gpu vars: bits on the CPU, as on the GPU" {
  expect ink(0, 0) == 1 && ink(0, 7) == 8 && ink(0, 8) == 9 && ink(0, 15) == 0 && ink(1, 9) == 15
  expect inkShade(0, 2) == 0.75 && inkShade(0, 3) == 2 && inkShade(1, 8) == 1
  expect err(fn() { ink(2, 0) }).has("index")       // a table's rows are 0..len-1, as a list's
  expect err(fn() { INKS[0][0] = 1 }).has("frozen")  // a gpu var never changes
  var w = wgsl(inkShade)
  expect w.types == ["u32", "u32"]
  expect w.result == "f32"
  expect w.wgsl.has("const gpu_fns_INKS: array<array<u32, 2>, 2> = array<array<u32, 2>, 2>(array<u32, 2>(305419896u, 2596069104u), array<u32, 2>(0u, 4294967295u));")
  expect w.wgsl.has("const gpu_fns_MASK: u32 = 15u;") && w.wgsl.has("const gpu_fns_WEIGHTS: array<f32, 2> = array<f32, 2>(0.25, 0.5);")
  expect w.wgsl.has("(gpu_fns_INKS[l_row][(l_i >> 3u)] >> ((7u - (l_i & 7u)) * 4u))")  // a u32's - is a u32's, as in plain fns
  expect w.wgsl.has("var l_k: u32 = gpu_fns_ink(l_row, l_i);") && w.wgsl.has("var l_w: f32 = gpu_fns_WEIGHTS[(l_i % 2u)];")
  expect w.wgsl.has("select((f32(l_k) * l_w), 1.0, (l_k == 15u))")
  expect wgsl(ink).wgsl.has("fn gpu_fns_ink(p_row: u32, p_i: u32) -> u32 \{")
}

test "u32s and gpu vars: what doesn't mean the same on both is a compile error" {
  expect compileErr("gpu var T = [1, 2]\nfn f() \{ T = [3] }").has("T is a gpu var: it never changes")
  expect compileErr("gpu var T = [1, 2]\ngpu fn f(i: u32): f32 \{ T = 1 return 0 }").has("T is a gpu var: it never changes")
  expect compileErr("gpu var T = [[1, 2], [3]]\ngpu fn f(i: u32): f32 \{ return T[i][0] }").has("lists at one depth are one length")
  expect compileErr("gpu var T = [[1, 2], 3]\ngpu fn f(i: u32): f32 \{ return T[i][0] }").has("numbers or lists, the same at every depth")
  expect compileErr("gpu var T: list<u32> = [1, 0.5]\ngpu fn f(i: u32): u32 \{ return T[i] }").has("0.5 is not a u32")
  expect compileErr("gpu var T: list<u32> = [1, 2]\ngpu fn f(i: u32): u32 \{ return T }").has("T is a table: index it (T[i])")
  expect compileErr("gpu var T = [1, 2]\ngpu fn f(i: u32): f32 \{ return T[i][0] }").has("indexes its gpu vars, lists, vectors and matrices, not f32")
  expect compileErr("gpu var T = len([1])\ngpu fn f(): f32 \{ return T }").has("written out")
  expect compileErr("gpu fn f(i: u32): u32 \{ var k = i  k = 0.5  return k }").has("k holds a u32")
  expect compileErr("gpu fn f(i: u32): u32 \{ return -1 }").has("-1.0 is not a u32")
  expect compileErr("gpu fn f(x: f32): f32 \{ if x \{ return 1 } return 0 }").has("conditions are bools")
  expect compileErr("gpu fn f(a: vec2f, b: vec2f): bool \{ return a == b }").has("compare their fields")
  expect compileErr("gpu fn f(x: f32): f32 \{ return x.y }").has("f32 has no .y")
}

// Structs, matrices and setting one component, as a posed box needs them
type Box = {center: vec3f, size: vec3f, lit: bool}
gpu fn turn(a: f32): mat3x3f {
  var c = math.cos(a); var s = math.sin(a)    // ; between statements, as on the CPU
  return mat3x3f(vec3f(c, 0, -s), vec3f(0, 1, 0), vec3f(s, 0, c))
}
gpu fn pose(b: Box, a: f32, lift: f32): Box {
  var p = b.center
  p.y += lift                       // a new vector on the CPU: b.center doesn't change
  var m = turn(a) * turn(0)         // m * m
  var size = b.size
  if b.lit { size.x = size.x * 2 }
  return {center: m * p, size: size, lit: b.lit}
}
gpu fn setColumn(m: mat2x2f, i: u32, col: vec2f): mat2x2f {
  m[i] = col
  return m
}

test "structs, matrices and v.x = e: the same on the CPU as in WGSL" {
  var b = {center: vec3f(1, 0, 0), size: vec3f(1, 2, 3), lit: true}
  var q = pose(b, math.pi / 2, 0.5)
  expect (q.center - vec3f(0, 0.5, -1)).length() < 1e-6
  expect q.size == vec3f(2, 2, 3)
  expect b.center == vec3f(1, 0, 0)  // its vectors are as they were
  expect b.size == vec3f(1, 2, 3)
  var m = turn(math.pi / 2)
  expect (m[0] - vec3f(0, 0, -1)).length() < 1e-6            // m[i] is a column
  expect (vec3f(1, 0, 0) * m - vec3f(0, 0, 1)).length() < 1e-6  // v * m: v as a row
  expect (m * 2)[1] == vec3f(0, 2, 0)
  var w = wgsl(pose)
  expect w.types == ["Box", "f32", "f32"]
  expect w.wgsl.has("struct Box \{\n  center: vec3f,\n  size: vec3f,\n  lit: bool,\n}")
  expect w.wgsl.has("l_p.y = (l_p.y + l_lift);") && w.wgsl.has("l_size.x = (l_size.x * 2.0);")
  expect w.wgsl.has("var l_m: mat3x3f = (gpu_fns_turn(l_a) * gpu_fns_turn(0.0));")
  expect w.wgsl.has("return Box((l_m * l_p), l_size, l_b.lit);")
  expect wgsl(turn).wgsl.has("var l_c: f32 = cos(l_a);\n  var l_s: f32 = sin(l_a);")
  // v.x = e on a variable: it becomes a new vector, as in a gpu fn; a vector another variable holds doesn't change
  var v = vec2f(1, 2)
  var u = v
  v.x = 3
  v[1] += 1
  expect v == vec2f(3, 3) && u == vec2f(1, 2)
  var t: vec3f = vec3f(0)
  t.z = 5
  expect t == vec3f(0, 0, 5)
  var bx = {p: vec2f(1, 2)}
  expect err(fn() { bx.p.x = 3 }).has("a vector is a value")  // (a field's: write bx.p = vec2f(3, bx.p.y))
}

test "structs and matrices: what doesn't mean the same on both is a compile error" {
  var box = "type B = \{c: vec3f}\n"
  expect compileErr(box + "gpu fn f(b: B): B \{ b.c = vec3f(0, 0, 0) return b }").has("structs don't change in place")
  expect compileErr(box + "gpu fn f(b: B): B \{ return \{c: vec3f(0, 0, 0), d: 1} }").has("B has no field d")
  expect compileErr(box + "gpu fn f(b: B): B \{ return \{} }").has("c is missing")
  expect compileErr(box + "gpu fn f(b: B): f32 \{ return b.d }").has("'d' is not a field of B")
  expect compileErr("type B = \{c: str}\ngpu fn f(b: B): f32 \{ return 1 }").has("not str")
  expect compileErr("type B = \{c: B}\ngpu fn f(b: B): f32 \{ return 1 }").has("can't hold itself")
  expect compileErr("gpu fn f(m: mat2x2f): mat2x2f \{ return m + m }").has("doesn't + them")
  expect compileErr("gpu fn f(m: mat2x2f, v: vec3f): vec3f \{ return m * v }").has("a vector of 2")
  expect compileErr("gpu fn f(m: mat2x2f): f32 \{ return m.x }").has("index a matrix's columns")
  expect compileErr("gpu fn f(v: vec2f): f32 \{ return v.z }").has("vec2f has no .z")
  expect compileErr("gpu fn f(x: f32): f32 \{ return x > 0 ? mat2x2f(vec2f(1, 0), vec2f(0, 1)) : x }").has("use if for mat2x2f")
}

test "u32, mat and a struct of a file are types on the CPU too" {
  var f = fn(m: mat2x2f): mat2x2f { return m }
  expect f(mat2x2f(vec2f(1, 0), vec2f(0, 1)))[1] == vec2f(0, 1)
  expect err(fn() { f([vec2f(1, 0)]) }).has("must be mat2x2f")
  expect err(fn() { mat2x2f(vec2f(1, 0), vec3f(0, 1, 0)) }).has("each a vector of 2")
  expect err(fn() { pose({center: vec3f(0, 0, 0)}, 0, 0) }).has("must be Box")
}

test "matrix columns are immutable values on the CPU and in GPU functions" {
  var x = vec2f(1, 2)
  var y = vec2f(3, 4)
  var original = mat2x2f(x, y)
  var m: mat2x2f = original
  m[0] = y
  expect m == mat2x2f(y, y) && original[0] == x
  expect setColumn(original, 0, y) == m && original[0] == x
  expect wgsl(setColumn).wgsl.has("l_m[l_i] = l_col;")
  var inferred = mat2x2f(x, y)
  inferred[1] += x
  expect inferred == mat2x2f(x, vec2f(4, 6))
  expect typeOf(original) == "mat2x2f" && original.len() == 2
  expect freeze(original) == original && parseJson(json(original)) == [[1, 2], [3, 4]]
  var keys = {}
  keys[original] = true
  expect keys[mat2x2f(x, y)]
  var cols = []
  for col in original { cols.push(col) }
  expect cols == [x, y]
  var legacy = [x, y]
  var converted: mat2x2f = legacy
  legacy[0] = y
  expect converted == original
}

gpu fn tint(part: u32, packed: u32, t: f32): vec3f {
  var rgb = vec3f(0)                     // one number for every component
  match part {
    0 { rgb = unpack4x8unorm(packed).rgb }
    1, 2 { rgb = math.mix(vec3f(1, 0, 0), vec3f(0, 0, 1), t) }
    4..8 { rgb = vec3f(vec2f(t, 1), math.smoothstep(0, 1, t)) }
  }
  return rgb
}

test "match, vector shorthands, unpack4x8unorm, mix and smoothstep: the same on the CPU as in WGSL" {
  expect vec3f(2) == vec3f(2, 2, 2)
  expect vec4f(vec2f(1, 2), 3, 4) == vec4f(1, 2, 3, 4)
  expect vec4f(1, vec3f(2, 3, 4)) == vec4f(1, 2, 3, 4)
  expect unpack4x8unorm(0x80ff00) == vec4f(0, 1, 128 / 255, 0)
  expect tint(0, 0x0000ff, 0) == vec3f(1, 0, 0)
  expect tint(2, 0, 0.25) == vec3f(0.75, 0, 0.25)
  expect tint(5, 0, 0.5) == vec3f(0.5, 1, 0.5)
  expect tint(8, 0, 0.5) == vec3f(0, 0, 0)  // no arm: nothing runs
  var w = wgsl(tint).wgsl
  expect w.has("switch (l_part) \{")
  expect w.has("case 1u, 2u: \{") && w.has("case 4u, 5u, 6u, 7u: \{") && w.has("default: \{}")
  expect w.has("var l_rgb: vec3f = vec3f(0.0);")
  expect w.has("unpack4x8unorm(l_packed).rgb") && w.has("mix(vec3f(1.0, 0.0, 0.0), vec3f(0.0, 0.0, 1.0), l_t)")
  expect w.has("vec3f(vec2f(l_t, 1.0), smoothstep(0.0, 1.0, l_t))")
  expect err(fn() { vec3f(1, 2) }).has("vec3f() takes one number for every component, or numbers and vectors of 3 components in all, got 2")
  expect err(fn() { unpack4x8unorm(-1) }).has("takes a u32")
}

test "match and the shorthands: what doesn't mean the same on both is a compile error" {
  var m = "import \"std/math\" as math\n"
  expect compileErr("gpu fn f(x: f32): f32 \{ match x \{ 1 \{ return 1 } } return 0 }").has("matches a u32 or an i32 (WGSL's switch), not f32: declare it u32")
  expect compileErr("gpu fn f(k: u32): f32 \{ match k \{ 1.5 \{ return 1 } } return 0 }").has("matches whole numbers from 0 to 4294967295")
  expect compileErr("gpu fn f(k: u32): f32 \{ match k \{ 0..1000 \{ return 1 } } return 0 }").has("at most 256 numbers")
  expect compileErr("gpu fn f(k: u32): f32 \{ while true \{ match k \{ 1 \{ break } } } return 0 }").has("match arm doesn't break its loop")
  expect compileErr("gpu fn f(x: f32): vec3f \{ return vec3f(x, x) }").has("vec3f() takes one number for every component")
  expect compileErr(m + "gpu fn f(a: vec2f, b: vec3f): vec2f \{ return math.mix(a, b, 0.5) }").has("mix() blends values of one type")
  expect compileErr(m + "gpu fn f(a: vec2f): f32 \{ return math.smoothstep(0, 1, a) }").has("smoothstep() takes numbers")
}

// A gpu fn calls an imported file's gpu fns (x.name), reads its gpu vars and uses its types (x.Name). Their WGSL
// comes along, named by that file's stem; a struct keeps its name.
gpu fn bright(n: vec3f, k: u32): f32 {
  var sun: glow.Light = {dir: vec3f(0, 1, 0), power: 2}
  return glow.lit(sun, n) * f32(k % glow.LEVELS)
}

test "gpu fns, gpu vars and types of an imported file" {
  expect bright(vec3f(0, 1, 0), 7) == 6 && bright(vec3f(0, -1, 0), 7) == 0
  var w = wgsl(bright)
  expect w.wgsl.has("struct Light \{\n  dir: vec3f,\n  power: f32,\n}") && w.wgsl.has("const glow_LEVELS: u32 = 4u;")
  expect w.wgsl.has("fn glow_lit(p_l: Light, p_n: vec3f) -> f32 \{")
  expect w.wgsl.has("var l_sun: Light = Light(vec3f(0.0, 1.0, 0.0), 2.0);")
  expect w.wgsl.has("return (glow_lit(l_sun, l_n) * f32((l_k % glow_LEVELS)));")
  expect w.wgsl.find("fn glow_lit") < w.wgsl.find("fn gpu_fns_bright")  // what it calls comes first
}

gpu fn ripple(p: vec2f, center: vec2f): f32 { return math.fract(p.distance(center) * 2) }
gpu fn cellOf(p: vec3f): vec3f { return math.fract(floor(p * 4) * 0.37) }

test "math.fract, floor of a vector and v.distance(w): the same on the CPU as in WGSL" {
  expect floor(vec2f(1.5, -0.5)) == vec2f(1, -1)
  expect sqrt(vec2f(4, 9)) == vec2f(2, 3)
  expect math.fract(vec2f(1.25, -0.25)) == vec2f(0.25, 0.75)
  expect cellOf(vec3f(0.3, 0.6, -0.1)) == math.fract(vec3f(1, 2, -1) * 0.37)
  expect wgsl(cellOf).wgsl.has("return fract((floor((l_p * 4.0)) * 0.37));")
  expect vec2f(3, 4).distance(vec2f(0, 0)) == 5 && vec3f(1, 2, 3).distance(vec3f(1, 2, 3)) == 0
  expect err(fn() { vec2f(0, 0).distance(vec3f(0, 0, 0)) }).has("different sizes")
  expect ripple(vec2f(3, 4), vec2f(0, 0.5)) == 0.2195444107055664  // in f32, as the GPU has it (in doubles, 0.2195444572...)
  expect wgsl(ripple).wgsl.has("return fract((distance(l_p, l_center) * 2.0));")
}

// On the CPU a gpu fn runs as the GPU would: in f32, with u32 + and * that wrap and u32(x) that drops x's fraction.
gpu fn third(x: f32): f32 { return x / 3 }
gpu fn wrapped(a: u32, b: u32, x: f32): u32 {
  var k: u32 = x  // u32(x): the fraction dropped
  return a * b + k
}
gpu fn spare(x: f32): f32 { return (x + 100000000) - 100000000 }

gpu fn swap(v: vec2f): vec2f {
  var p = v
  p = vec2f(p.y, p.x)  // the whole value, then the assignment, as in WGSL
  return p
}
gpu fn exact(): f32 { return (16777216 + 1) - 16777216 }  // literals alone: computed in double, as WGSL's abstract floats
gpu fn exactBy(x: f32): f32 { return (x + 1) - x }
gpu fn square(x: f32, y: f32): f32 { return x ** 2 + x ** y }

test "gpu fns on the CPU: f32 arithmetic and u32s that wrap" {
  expect third(1) == 0.3333333432674408 && third(1) != 1 / 3
  expect spare(1) == 0 && spare(8) == 8  // 100000001 rounds to 100000000 in f32
  expect wrapped(5, 1, 2.75) == 7 && wrapped(65536, 65536, 3.5) == 3 && wrapped(65535, 65537, 1) == 0  // 2^32 wraps to 0
  expect wgsl(wrapped).wgsl.has("var l_k: u32 = fut_u32_f32(l_x);")
  expect swap(vec2f(1, 2)) == vec2f(2, 1)
  expect exact() == 1 && exactBy(16777216) == 0
  expect square(3, 1) == 12 && square(-3, 2) != square(-3, 2)  // x ** 2 is x * x; x ** y of a negative x is NaN, as GPUs give
  expect wgsl(square).wgsl.has("return ((l_x * l_x) + pow(l_x, l_y));")
  expect compileErr("gpu fn f(x: f32): f32 \{ if x > 0 \{ return 1 } }").has("can reach its end without returning")
  expect compileErr("gpu fn f(x: f32): f32 \{ while true \{ return 1 } }").has("can reach its end without returning")
  expect compileErr("gpu fn f(k: u32): u32 \{ return k << 32 }").has("shifts by 0 to 31, not 32")
}

// i32: whole numbers from -2^31 to 2^31 - 1, wrapping through + - * and unary -, as WGSL's i32
gpu fn steps(a: i32, b: i32): i32 { return a - b * 3 }
gpu fn half(x: f32): i32 {
  var k: i32 = x  // i32(x): toward zero
  return -k >> 1  // >> keeps the sign
}
gpu fn spread(k: i32): f32 { return math.abs(k) + math.min(k, 2) + math.clamp(k, -1, 1) }
gpu fn rings(k: i32): f32 {
  match k {
    -1 { return 10 }
    0, 1 { return 20 }
    else { return 30 }
  }
}

test "i32: signed whole numbers, the same on the CPU as in WGSL" {
  expect steps(1, 2) == -5 && steps(-2147483648, 1) == 2147483645  // wraps
  expect half(-7.9) == 3 && half(9.5) == -5
  expect spread(-4) == 4 - 4 - 1 && spread(5) == 5 + 2 + 1
  expect rings(-1) == 10 && rings(1) == 20 && rings(7) == 30
  var w = wgsl(steps).wgsl
  expect w.has("fn gpu_fns_steps(p_a: i32, p_b: i32) -> i32") && w.has("return (l_a - (l_b * 3i));")
  expect wgsl(half).wgsl.has("var l_k: i32 = fut_i32_f32(l_x);")
  expect wgsl(rings).wgsl.has("case -1i:")
  expect compileErr("gpu fn f(a: i32, b: u32): i32 \{ return a + b }").has("an i32 and a u32 don't mix")
  expect compileErr("gpu fn f(): i32 \{ var k: i32 = 3000000000; return k }").has("3000000000 is not an i32")
  // a u32 or i32 meeting an f32 is [mix]: convert one; a counter over literal bounds and whole literals adapt
  expect compileErr("gpu fn f(a: u32, b: f32): f32 \{ return a * b }").has("a u32 and an f32 don't mix")
  expect compileErr("gpu fn f(a: i32): f32 \{ return a + 0.5 }").has("don't mix")
  expect run({source: "gpu fn f(a: u32, b: f32): f32 \{ return f32(a) * b }\nprint(f(3, 0.5))"}).out == "1.5\n"
  expect run({source: "gpu fn f(a: u32): u32 \{ var s: u32 = 0; for i in 0..4 \{ s += a * i }; return a > 2 ? s : 7 }\nprint(f(3))"}).out == "18\n"
}

// f32s(n), u32s(n) and i32s(n): a local list of n zeros; [a, b, c]: one of those values (WGSL's array<T, n>)
gpu fn histogram(x: f32): f32 {
  var counts = u32s(4)
  for i in 0..10 {
    var j: u32 = i * x
    counts[j % 4] += 1
  }
  var weights = [0.5, 1, 2, 4]
  var s = 0
  for i in 0..counts.len() { s += f32(counts[i]) * weights[i] }
  return s
}
gpu fn pick(i: u32): f32 {
  var a = [1, 2, 3]
  return a[i]
}
gpu fn corners(): vec3f {
  var c = [vec3f(0), vec3f(1, 0, 0), vec3f(0, 1, 0)]
  c[1] += c[2]
  return c[1] + c[0]
}

test "local lists: f32s(n), u32s(n), i32s(n) and [a, b], indexed and set" {
  expect histogram(1) == 3 * 0.5 + 3 * 1 + 2 * 2 + 2 * 4  // counts [3, 3, 2, 2]
  expect corners() == vec3f(1, 1, 0)
  var w = wgsl(histogram).wgsl
  expect w.has("var l_counts: array<u32, 4> = array<u32, 4>();") && w.has("var l_weights: array<f32, 4> = array<f32, 4>(0.5, 1.0, 2.0, 4.0);")
  expect compileErr("gpu fn f(): f32 \{ var a = [1, 2]; var b = a; return b[0] }").has("a is a list: a gpu fn reads its elements (a[i]) and its len(), and doesn't copy, pass or return it")
  expect compileErr("gpu fn f(): f32 \{ var a = f32s(0); return a[0] }").has("f32s() in a gpu fn takes how many, a whole number from 1 to 65536")
  expect compileErr("gpu fn f(): u32 \{ var a: list<u32> = f32s(2); return a[0] }").has("this var is a list<u32>, and f32s() makes f32s")
  expect compileErr("gpu fn f(): f32 \{ var a = [vec2f(0)]; a[0].x = 1; return a[0].y }").has("sets a vector's component or a list's whole element")
  expect pick(2) == 3 && err(fn() { pick(3) }).has("index 3 of a list of 3 (") && err(fn() { pick(3) }).has("gpu_fns.fut:391, in gpu fn pick)")
}

// Entry points: gpu vertex fn, gpu fragment fn and gpu compute(x, y, z) fn take the GPU's built-ins (VertexIn,
// FragmentIn, ComputeIn) and, between vertex and fragment, a struct with position: vec4f. Each runs on the CPU too.
type Sky = {position: vec4f, h: f32, tag: u32}
type Two = {color: vec4f, glow: vec4f, depth: f32}
gpu vertex fn skyVs(v: VertexIn): Sky {
  var pts = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  var p = pts[v.index]
  return {position: vec4f(p, 0.99, 1), h: p.y * 0.5 + 0.5, tag: v.instance}
}
gpu fragment fn skyFs(o: Sky, f: FragmentIn): vec4f {
  if o.h > 0.9 { discard }
  return vec4f(o.h, f.coord.x / 100, 0, 1)
}
gpu fragment fn twoFs(f: FragmentIn): Two { return {color: f.coord, glow: vec4f(1), depth: 0.5} }
gpu compute(8, 8) fn tile(c: ComputeIn) { var k = c.x + c.y }

test "entry points: stages, their built-ins and what passes between them" {
  expect skyVs({index: 1, instance: 7}) == {position: vec4f(3, -1, 0.99, 1), h: 0, tag: 7}
  expect skyFs({position: vec4f(0), h: 0.5, tag: 0}, {coord: vec4f(50, 0, 0, 1), front: true}) == vec4f(0.5, 0.5, 0, 1)
  expect skyFs({position: vec4f(0), h: 0.95, tag: 0}, {coord: vec4f(50, 0, 0, 1), front: true}) == nil  // discarded
  var w = wgsl([skyVs, skyFs, twoFs, tile]).wgsl
  expect w.has("struct Sky_io \{\n  @builtin(position) position: vec4f,\n  @location(0) h: f32,\n  @location(1) @interpolate(flat) tag: u32,\n}")
  expect w.has("@vertex fn gpu_fns_skyVs_main(@builtin(vertex_index) vi: u32, @builtin(instance_index) ii: u32) -> Sky_io \{\n  let r = gpu_fns_skyVs(VertexIn(vi, ii));\n  return Sky_io(r.position, r.h, r.tag);\n}")
  expect w.has("@fragment fn gpu_fns_skyFs_main(io: Sky_io, @builtin(front_facing) front: bool) -> @location(0) vec4f \{\n  return gpu_fns_skyFs(Sky(io.position, io.h, io.tag), FragmentIn(io.position, front));\n}")
  expect w.has("  @builtin(frag_depth) depth: f32,") && w.has("@compute @workgroup_size(8, 8, 1) fn gpu_fns_tile_main(")
  expect w.has("    discard;")
  var i = wgsl(tile)
  expect i.stage == "compute" && i.main == "gpu_fns_tile_main" && i.size == 64
  expect wgsl(skyFs).varyings == "Sky" && wgsl(skyVs).varyings == "Sky" && wgsl(twoFs).varyings == ""
  expect wgsl(ripple).stage == nil
  var bad = fn(src) { return compileErr("type V = \{position: vec4f, h: num}\n" + src) }
  expect bad("gpu vertex fn f(v: VertexIn): V \{ if v.index > 0 \{ discard } return \{position: vec4f(0), h: 0} }").has("discard is a fragment's: this is a gpu vertex fn")
  expect bad("gpu fragment fn f(o: V): vec4f \{ return o.position }").has("read FragmentIn's coord")
  expect bad("gpu vertex fn f(i: u32): V \{ return \{position: vec4f(0), h: 0} }").has("a gpu vertex fn takes VertexIn, a struct of its vertex's values, and groups of resources, not i: u32")
  expect bad("gpu vertex fn f(v: VertexIn): vec4f \{ return vec4f(0) }").has("returns a struct with position: vec4f")
  expect bad("type B = \{position: vec4f, on: bool}\ngpu vertex fn f(v: VertexIn): B \{ return \{position: vec4f(0), on: true} }").has("on is a bool (make it a u32)")
  expect bad("gpu fragment fn f(o: V): f32 \{ return 1 }").has("returns its pixel's color, a vec4f")
  expect bad("gpu compute(64) fn f(c: ComputeIn): f32 \{ return 1 }").has("returns nothing")
  expect bad("gpu compute fn f(c: ComputeIn) \{ }").has("says its workgroup's size: gpu compute(64) fn")
  expect bad("gpu compute(0) fn f(c: ComputeIn) \{ }").has("each 1 to 1024")
}

// A vertex's values from a vertex buffer: a vertex fn's struct of numbers and vectors. How a value passes between
// stages: linear<T>, flat<T>, centroid<T>, sample<T> and invariant<vec4f> (position's), on the CPU a T.
type Corner = {at: vec2f, shade: vec3f, id: u32}
type Lit = {position: invariant<vec4f>, shade: linear<vec3f>, edge: linear<centroid<f32>>, near: sample<f32>, id: u32, k: flat<f32>}
gpu vertex fn cornerVs(c: Corner, v: VertexIn): Lit {
  return {position: vec4f(c.at, 0, 1), shade: c.shade, edge: c.at.x, near: 1, id: c.id + v.instance, k: 2}
}
gpu fragment fn litFs(l: Lit): vec4f { return vec4f(l.shade * l.edge, l.k) }

test "vertex buffers and interpolation: a vertex fn's struct of values, and how they pass between stages" {
  var l: Lit = cornerVs({at: vec2f(0.5, 1), shade: vec3f(1, 0, 0), id: 3}, {index: 0, instance: 2})
  expect l.id == 5 && l.edge == 0.5 && litFs(l) == vec4f(0.5, 0, 0, 2)
  var w = wgsl([cornerVs, litFs])
  expect w.wgsl.has("struct Lit_io \{\n  @builtin(position) @invariant position: vec4f,\n  @location(0) @interpolate(linear) shade: vec3f,\n  @location(1) @interpolate(linear, centroid) edge: f32,\n  @location(2) @interpolate(perspective, sample) near: f32,\n  @location(3) @interpolate(flat) id: u32,\n  @location(4) @interpolate(flat) k: f32,\n}")
  expect w.wgsl.has("struct Corner_in \{\n  @location(0) at: vec2f,\n  @location(1) shade: vec3f,\n  @location(2) id: u32,\n}")
  expect w.wgsl.has("fn gpu_fns_cornerVs_main(@builtin(vertex_index) vi: u32, @builtin(instance_index) ii: u32, a: Corner_in) -> Lit_io \{\n  let r = gpu_fns_cornerVs(Corner(a.at, a.shade, a.id), VertexIn(vi, ii));")
  expect wgsl(cornerVs).attributes == ["float32x2", "float32x3", "uint32"] && wgsl(skyVs).attributes == []
  var bad = fn(src) { return compileErr("type V = \{position: vec4f, h: num}\n" + src) }
  expect bad("type W = \{position: vec4f, n: linear<u32>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("a u32 isn't blended: it passes flat")
  expect bad("type W = \{position: vec4f, n: flat<sample<f32>>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("a flat value isn't sampled")
  expect bad("type W = \{position: vec4f, n: invariant<f32>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("invariant is position's")
  expect bad("type W = \{position: linear<vec4f>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("position isn't blended")
  expect bad("type W = \{position: vec4f, n: linear<flat<f32>>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("n is linear already")
  expect bad("type W = \{position: vec4f, n: linear<mat2x2f>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("not mat2x2f")
  expect bad("type A = \{m: mat2x2f}\ngpu vertex fn f(a: A): V \{ return \{position: vec4f(0), h: 0} }").has("takes its vertex's values (from vertex buffers) as a struct of numbers and vectors")
  expect bad("type A = \{x: f32}\ngpu vertex fn f(a: A, b: A): V \{ return \{position: vec4f(0), h: 0} }").has("takes one struct of its vertex's values")
}

// Groups: resources an entry point reads and writes, a parameter's type. On the CPU a group is a map of its resources'
// values, a storage list set in place.
type Light = {color: vec4f, gain: f32}
type Mote = {at: vec2f, size: f32, hits: u32}
type Field = {light: uniform<Light>, motes: storage<list<Mote>>, total: storage<list<u32>>}
type Look = {light: uniform<Light>}
type Dot = {position: vec4f, size: f32}
gpu fn moteOf(f: Field, i: u32): Mote { return f.motes[i] }
gpu vertex fn dotVs(v: VertexIn, f: Field): Dot {
  var m = moteOf(f, v.instance)
  return {position: vec4f(m.at, 0, 1), size: m.size * f.light.gain}
}
gpu fragment fn dotFs(d: Dot, l: Look): vec4f { return l.light.color * d.size }
type Tally = {count: u32, mean: vec2f}
type Keep = {tally: storage<Tally>, n: storage<u32>, motes: storage<list<Mote>>}
gpu fn take(k: Keep): u32 {
  k.n += 1
  return k.n
}
gpu fn note(k: Keep, i: u32) { k.motes[i].hits += 10 }
gpu compute(1) fn keep(c: ComputeIn, k: Keep) {
  var i = take(k)
  k.tally.count += i
  k.tally.mean.y = 3
  note(k, 0)
  take(k)
}
gpu compute(64) fn settle(c: ComputeIn, f: Field) {
  if c.x >= f.motes.len() { return }
  f.motes[c.x].size *= 2
  f.motes[c.x].at.y = -1
  f.motes[c.x].hits += 1
  f.total[0] += f.motes[c.x].hits
}

test "groups: resources an entry point reads and sets, on the CPU a map of their values" {
  var light = {color: vec4f(1, 0.5, 0, 1), gain: 2}
  var f = {light: light, motes: [{at: vec2f(0.5, 0.5), size: 1, hits: 0}, {at: vec2f(-1, 0), size: 3, hits: 4}], total: [0]}
  expect dotVs({index: 0, instance: 1}, f) == {position: vec4f(-1, 0, 0, 1), size: 6}
  expect dotFs({position: vec4f(0), size: 0.5}, {light: light}) == vec4f(0.5, 0.25, 0, 0.5)
  settle({x: 1, y: 0, z: 0, local: 1}, f)
  settle({x: 2, y: 0, z: 0, local: 2}, f)  // past the end: returns
  expect f.motes[1] == {at: vec2f(-1, -1), size: 6, hits: 5} && f.motes[0].size == 1 && f.total == [5]
  expect err(fn() { moteOf(f, 7) }).has("index 7 of a storage list of 2")
  var w = wgsl([dotVs, dotFs])
  expect w.wgsl.has("@group(0) @binding(0) var<uniform> Field_light: Light;\n@group(0) @binding(1) var<storage, read> Field_motes: array<Mote>;\n@group(0) @binding(2) var<storage, read> Field_total: array<u32>;\n@group(1) @binding(0) var<uniform> Look_light: Light;")
  expect w.wgsl.has("fn gpu_fns_moteOf(p_i: u32) -> Mote \{\n  var l_i = p_i;\n  return Field_motes[l_i];")
  expect w.wgsl.has("gpu_fns_moteOf(l_v.instance)") && w.wgsl.has("let r = gpu_fns_dotVs(VertexIn(vi, ii));")
  expect w.groups == [{name: "Field", resources: [{name: "light", type: "uniform"}, {name: "motes", type: "read-only-storage"}, {name: "total", type: "read-only-storage"}]},
                      {name: "Look", resources: [{name: "light", type: "uniform"}]}]
  var c = wgsl(settle)
  expect c.wgsl.has("var<storage, read_write> Field_motes: array<Mote>;") && c.wgsl.has("if ((l_c.x >= arrayLength(&Field_motes))) \{")
  expect c.wgsl.has("Field_motes[l_c.x].size = (Field_motes[l_c.x].size * 2.0);") && c.wgsl.has("Field_motes[l_c.x].at.y = -1.0;")
  expect c.groups[0].resources[1].type == "storage"
  expect err(fn() { wgsl([dotVs, settle]) }).has("Field.motes: settle sets it, and dotVs, a vertex fn, reads it")
  var tally = {count: 1, mean: vec2f(0, 0)}
  var mote = {at: vec2f(0, 0), size: 1, hits: 0}
  var mean = tally.mean
  var k = {tally: tally, n: 4, motes: [mote]}
  keep({x: 0, y: 0, z: 0, local: 0}, k)
  expect tally == {count: 6, mean: vec2f(0, 3)} && mean == vec2f(0, 0)  // set where they are (a vector is a value: mean keeps its own)
  expect mote.hits == 10 && k.n == 6  // (a number is set in the group)
  var kw = wgsl(keep).wgsl
  expect kw.has("  gpu_fns_note(0u);\n  gpu_fns_take();\n") && kw.has("var<storage, read_write> Keep_n: u32;")
  var bad = fn(src) { return compileErr("type L = \{c: vec4f}\ntype G = \{u: uniform<L>, s: storage<list<num>>}\n" + src) }
  expect bad("gpu fn i(g: G): u32 \{ return 0 }\ngpu fn f(g: G) \{ g.s[i(g)] = 1 }").has("an assignment's index calls no gpu fn")
  expect bad("gpu fn i(g: G): u32 \{ return 0 }\ngpu fn f(g: G) \{ var v = vec2f(0) v[i(g)] += 1 }").has("put it in a var first")
  expect bad("type In = \{a: f32}\ntype U = \{b: f32, i: In}\ntype H = \{u: uniform<U>}\ngpu fn f(h: H) \{ }").has("u: a uniform's struct holds numbers, vectors and matrices")
  expect bad("gpu fn f(g: G) \{ g.u }").has("expected '=': a gpu fn's statement g.name sets a storage buffer")
  expect bad("gpu fn f(g: G) \{ 3 }").has("a gpu fn's statements are var, assignment, a call")
  expect bad("gpu fn f(g: G) \{ g.u.c.x = 1 }").has("G.u is a uniform: the GPU only reads it")
  expect bad("type D = \{position: vec4f}\ngpu vertex fn f(v: VertexIn, g: G): D \{ g.s[0] = 1 return \{position: vec4f(0)} }").has("a gpu vertex fn reads storage buffers, and doesn't set them")
  expect bad("gpu fn f(g: G): f32 \{ var h = g return 1 }").has("G is a group of resources: a gpu fn reads them (g.name) and passes the group on")
  expect bad("gpu fn f(g: G): G \{ return g }").has("G is a group of resources")
  expect bad("gpu fn f(g: G, h: G) \{ }").has("a gpu fn takes a group once")
  expect bad("gpu fn f(g: G): f32 \{ return g.t[0] }").has("'t' is not a field of G")
  expect bad("gpu fn f(g: G): f32 \{ var a = g.s return 1 }").has("g.s is a list: a gpu fn reads and sets its elements (g.s[i])")
  expect bad("type M = \{a: f32, u: uniform<L>}\ngpu fn f(m: M) \{ }").has("M has both")
  expect bad("type B = \{on: bool}\ntype H = \{u: uniform<B>}\ngpu fn f(h: H) \{ }").has("u: a uniform holds numbers, vectors, matrices and structs of them: B's on is a bool (use a u32)")
  expect bad("gpu fn f(g: G) \{ g.s = 1 }").has("g.s is a list")
}

// A resource's value can be the bytes the GPU reads, laid out as WGSL lays out its type: gpuPack(f, "G.r", value)
// makes them, gpuUnpack(f, "G.r", bytes) reads them back, and a gpu fn reads and sets them where they are.
type Pad = {b: f32, a: vec3f, m: mat3x3f, k: u32}
type Pads = {pads: storage<list<Pad>>, one: uniform<Pad>}
gpu fn padSum(p: Pads, i: u32): f32 { return p.pads[i].a.z + p.pads[i].m[2].y + p.one.b + f32(p.pads.len()) }
gpu fn padSet(p: Pads, i: u32) { p.pads[i].k += 1; p.pads[i].m[1].x = 9 }

test "packed resources: the bytes a GPU reads, laid out as WGSL lays them out, read and set on the CPU" {
  var m = fn() { return mat3x3f(vec3f(1, 2, 3), vec3f(4, 5, 6), vec3f(7, 8, 9)) }
  var pads = [{b: 1, a: vec3f(2, 3, 4), m: m(), k: 5}, {b: -1, a: vec3f(0, 0, 0.5), m: m(), k: 0xffffffff}]
  var bytes = gpuPack(padSum, "Pads.pads", pads)
  expect bytes.len() == 2 * 96  // b at 0, a at 16, m at 32 (columns 16 apart), k at 80: 96 each (a multiple of 16)
  var one = gpuPack(padSum, "Pads.one", pads[0])
  expect one.len() == 96 && gpuUnpack(padSum, "Pads.one", one) == pads[0]
  expect gpuUnpack(padSum, "Pads.pads", bytes) == pads
  var g = {pads: bytes, one: one}
  expect padSum(g, 1) == padSum({pads: pads, one: pads[0]}, 1) && padSum(g, 1) == 0.5 + 8 + 1 + 2
  padSet(g, 1)
  padSet({pads: pads, one: pads[0]}, 1)
  expect gpuUnpack(padSum, "Pads.pads", bytes) == pads && pads[1].k == 0 && pads[1].m[1] == vec3f(9, 5, 6)
  var f = {light: gpuPack(dotVs, "Field.light", {color: vec4f(1), gain: 2}), motes: gpuPack(dotVs, "Field.motes", [{at: vec2f(0.5, 0.5), size: 1, hits: 0}]), total: u32s(1)}
  settle({x: 0, y: 0, z: 0, local: 0}, f)
  expect gpuUnpack(dotVs, "Field.motes", f.motes) == [{at: vec2f(0.5, -1), size: 2, hits: 1}] && f.total[0] == 1
  expect err(fn() { padSum({pads: bytes, one: f32s(3)}, 0) }).has("Pads.one is 12 bytes: a Pad is 96")
  expect err(fn() { padSum(g, 2) }).has("index 2 of a storage list of 2")
  expect err(fn() { padSum({pads: f64s(20), one: one}, 0) }).has(".pads must be list<Pad> | f32s | u32s | i32s | u8s, got a f64s")
  expect err(fn() { gpuPack(padSum, "Pads.nope", 1) }).has("padSum takes no Pads.nope (it takes Pads.pads, Pads.one)")
  expect err(fn() { gpuPack(padSum, "Pads.pads", pads[0]) }).has("Pads.pads is a list of Pad, got map")
  expect err(fn() { gpuPack(padSum, "Pads.one", {b: 1}) }).has("Pad, which has a field a")
}

// Atomics: a storage buffer's atomic<u32> and atomic<i32> (alone, a struct's fields, a list's elements), read and set
// by their methods, each at once. On the CPU a number, and invocations run one after another.
type Marks = {hits: atomic<u32>, low: atomic<i32>}
type Bins = {c: storage<Marks>, bins: storage<list<atomic<u32>>>, vals: storage<list<f32>>}
gpu fn bumpBin(t: Bins, b: u32): u32 { return t.bins[b].add(1) }
gpu compute(64) fn binOf(id: ComputeIn, t: Bins) {
  if id.x >= t.vals.len() { return }
  var b: u32 = t.vals[id.x] * 4
  var before = bumpBin(t, b)
  t.c.hits.add(1)
  var k: i32 = t.vals[id.x] * 10
  t.c.low.min(k - 5)
  var r = t.c.hits.compareExchange(3, 100)
  if r.exchanged && r.old == 3 { t.bins[0].or(256) }
  if t.c.hits.load() > 1000 { t.c.hits.store(before) }
}

test "atomics: a storage buffer's, read and set at once by their methods" {
  var t = {c: {hits: 0, low: 0}, bins: [0, 0, 0, 0], vals: [0.1, 0.3, 0.6, 0.9, 0.95]}
  for i in 0..8 { binOf({x: i, y: 0, z: 0, local: i}, t) }
  expect t == {c: {hits: 102, low: -4}, bins: [257, 1, 1, 2], vals: [0.1, 0.3, 0.6, 0.9, 0.95]}
  var packed = {c: gpuPack(binOf, "Bins.c", {hits: 0, low: 0}), bins: u32s(4), vals: t.vals}
  for i in 0..5 { binOf({x: i, y: 0, z: 0, local: i}, packed) }
  expect gpuUnpack(binOf, "Bins.c", packed.c) == {hits: 102, low: -4} && packed.bins[0] == 257 && packed.bins[3] == 2
  var batch = {c: gpuPack(binOf, "Bins.c", {hits: 0, low: 0}), bins: u32s(4), vals: f32s([0.3])}
  gpuDispatch(binOf, {workgroups: 1, groups: {Bins: batch}})
  expect gpuUnpack(binOf, "Bins.c", batch.c) == {hits: 1, low: -2} && batch.bins == u32s([0, 1, 0, 0])
  var w = wgsl(binOf)
  expect w.wgsl.has("var<storage, read_write> Bins_c: Marks;") && w.wgsl.has("var<storage, read_write> Bins_bins: array<atomic<u32>>;")
  expect w.wgsl.has("struct Marks \{\n  hits: atomic<u32>,\n  low: atomic<i32>,\n}") && w.wgsl.has("return atomicAdd(&Bins_bins[l_b], 1u);")
  expect w.wgsl.has("atomicMin(&Bins_c.low, (l_k - 5i));") && w.wgsl.has("let x_l_r = atomicCompareExchangeWeak(&Bins_c.hits, 3u, 100u);\n  var l_r: CompareExchangeU32 = CompareExchangeU32(x_l_r.old_value, x_l_r.exchanged);")
  expect w.wgsl.has("if ((atomicLoad(&Bins_c.hits) > 1000u)) \{\n    atomicStore(&Bins_c.hits, l_before);")
  expect w.groups[0].resources == [{name: "c", type: "storage"}, {name: "bins", type: "storage"}, {name: "vals", type: "read-only-storage"}]
  var bad = fn(src) { return compileErr("type C = \{n: atomic<u32>}\ntype T = \{c: storage<C>, l: storage<list<atomic<i32>>>}\n" + src) }
  expect bad("gpu fn f(t: T): u32 \{ return t.c.n }").has("n is an atomic<u32>: read and set it with its methods (load(), store(v), add(v)")
  expect bad("gpu fn f(t: T) \{ t.c.n = 1 }").has("n is an atomic<u32>: read and set it with its methods")
  expect bad("gpu fn f(t: T) \{ var c = t.c }").has("c is a C, which holds atomics: read its fields")
  expect bad("gpu fn f(t: T) \{ t.c.n.inc() }").has("an atomic's methods are load(), store(v), add(v)")
  expect bad("gpu fn f(t: T): bool \{ return t.l[0].compareExchange(1, 2).exchanged }").has("compareExchange() is a var's value: var r = a.compareExchange(cmp, v)")
  expect bad("gpu fn f(t: T) \{ var x: atomic<u32> = 0 }").has("atomic<u32> holds atomics, which are a storage buffer's or workgroup memory's, never a local's")
  expect bad("gpu fn f(c: C) \{ }").has("C holds atomics, which are a storage buffer's or workgroup memory's, never a parameter (pass its group)")
  expect bad("type U = \{u: uniform<C>}\ngpu fn f(u: U) \{ }").has("u: a uniform holds no atomics (the GPU only reads it): make it storage<T>")
  expect bad("type D = \{position: vec4f}\ngpu vertex fn v(i: VertexIn, t: T): D \{ t.l[0].add(1) return \{position: vec4f(0)} }").has("a gpu vertex fn doesn't use atomics")
  expect bad("type A = \{n: storage<atomic<f32>>}\ngpu fn f(a: A) \{ }").has("an atomic holds a u32, an i32, a u64 or an i64 (atomic<u32>), not f32")
}

// f16: a half, and vec2h vec3h vec4h, each operation rounded to an f16 on the CPU (WGSL's enable f16)
type Half = {h: f16, v: vec3h, n: f32}
type HalfBuf = {xs: storage<list<f16>>, h: storage<Half>}
gpu fn halfOf(x: f16): f16 { return x * 3 + 0.1 }
fn halfOnHost(x: f16): f16 { return x * 3 + 0.1 }
gpu fn halfMix(p: Half): vec3h { return p.v * p.h + vec3h(vec3f(p.n)) }
gpu fn halfWide(x: f16, y: f32): f32 { return x + y }
gpu fn halfBig(x: f16): f16 { return x * 2 }
gpu fn halfStore(b: HalfBuf, i: u32) { b.xs[i] = b.xs[i] * 3 + b.h.h }

test "f16: halves and their vectors, each operation rounded to an f16" {
  expect halfOf(0.1) == 0.39990234375 && f16(0.1) == 0.0999755859375 && f16(65519) == 65504
  expect halfOf(139.375) == 418  // 418.125 rounds to even, and 418.1 to 418: each step its own rounding
  for x in [0.1, 139.375, -0.1, 40000] { expect halfOnHost(x) == halfOf(x) }
  var adapted = f16(0.1) == 0.1
  expect adapted && f16(0.1) + f32(0.1) == halfWide(0.1, 0.1)
  expect halfMix({h: 0.5, v: vec3h(1, 2, 3), n: 0.1}) == vec3f(0.60009765625, 1.099609375, 1.599609375)
  expect typeOf(halfMix({h: 0.5, v: vec3h(1, 2, 3), n: 0.1})) == "vec3h"
  expect typeOf(freeze(vec3h(1)).yz) == "vec2h"
  var h = vec2h(1.0009765625, 3)
  var kept = h
  h.yx += vec2h(0.0001, 0.0001)
  expect h == kept
  h.xy = vec2h(2, 3)
  expect h == vec2h(2, 3) && kept == vec2h(1.0009765625, 3)
  expect halfWide(0.1, 0.1) == f32s([0.0999755859375 + 0.1])[0]  // the f16 widened, then an f32's sum
  expect halfBig(40000) == 1 / 0
  expect vec2h(0.1, 1.0001) == vec2f(0.0999755859375, 1)
  var b = {xs: gpuPack(halfStore, "HalfBuf.xs", [1, 2.5, 1000.7]), h: {h: 0.25, v: vec3h(0), n: 0}}
  expect b.xs.len() == 6
  halfStore(b, 2)
  expect gpuUnpack(halfStore, "HalfBuf.xs", b.xs) == [1, 2.5, 3002]  // 1000.5 * 3 rounds to 3002 (an f16 steps by 2 there)
  expect gpuPack(halfStore, "HalfBuf.h", {h: 1, v: vec3h(1, 2, 3), n: 2}).len() == 24  // h at 0, v at 8 (6 bytes), n at 16
  var w = wgsl(halfMix)
  expect w.enables == "enable f16;\n" && w.wgsl.has("struct Half \{\n  h: f16,\n  v: vec3h,\n  n: f32,\n}")
  expect w.wgsl.has("return ((l_p.v * l_p.h) + vec3h(vec3f(l_p.n)));") && wgsl(halfOf).wgsl.has("return ((l_x * 3.0h) + 0.0999755859h);")
  expect wgsl(halfWide).wgsl.has("return (f32(l_x) + l_y);") && wgsl(halfStore).wgsl.has("var<storage, read_write> HalfBuf_xs: array<f16>;")
  var bad = fn(src) { return compileErr(src) }
  expect bad("gpu fn f(x: f16): f16 \{ return x * 70000 }").has("70000.0 is past an f16's range (65504 at most)")
  expect bad("gpu fn f(a: vec2h, b: vec2f): vec2f \{ return a + b }").has("+ on a vec2h and a vec2f: convert one")
  expect bad("gpu fn f(m: mat2x2f, v: vec2h): vec2f \{ return m * v }").has("a matrix is f32s")
  expect bad("gpu fn f(v: vec2h): f16 \{ return f16(v) }").has("f16() takes a number, got vec2h (vec2h(v) converts a vector)")
  expect bad("import \"std/math\" as math\ntype D = \{position: vec4f}\ngpu fragment fn f(d: D): vec4f \{ var h: f16 = 1\n return vec4f(math.dpdx(h)) }").has("takes f32s (WGSL has no f16 derivatives)")
}

// Workgroup memory, barriers and subgroups: a compute fn's workgroup runs together on the CPU (gpuDispatch), meeting
// where the GPU's invocations meet
type Scratch = {vals: workgroup<list<f32>, 8>, count: workgroup<atomic<u32>>}
type Spans = {ins: storage<list<f32>>, outs: storage<list<f32>>, ids: storage<list<u32>>}
gpu fn neighbour(w: Scratch, i: u32): f32 {  // a helper reads workgroup memory, after its caller's barrier
  return w.vals[(i + 1) % 8]
}
gpu compute(8) fn rotate(c: ComputeIn, s: SubgroupIn, w: Scratch, io: Spans) {
  w.vals[c.local] = io.ins[c.x]
  w.count.add(1)
  workgroupBarrier()
  var total = subgroupAdd(io.ins[c.x])
  io.outs[c.x] = neighbour(w, c.local) + total * 100
  io.ids[c.x] = s.id * 1000 + s.size * 10 + w.count.load()
}
gpu compute(4) fn split(c: ComputeIn, io: Spans) {
  if c.local < 2 { io.outs[c.x] = 1 }
}

test "workgroup memory, barriers and subgroups: a workgroup's invocations run together on the CPU" {
  var io = {ins: [1, 2, 3, 4, 5, 6, 7, 8, 10, 20, 30, 40, 50, 60, 70, 80], outs: f32s(16), ids: u32s(16)}
  gpuDispatch(rotate, {workgroups: 2, groups: {Spans: io}, subgroupSize: 4})
  expect io.outs.slice(0, 4) == f32s([1002, 1003, 1004, 1005]) && io.outs[7] == 2601 && io.outs[8] == 10020 && io.outs[15] == 26010
  expect io.ids[0] == 48 && io.ids[5] == 1048 && io.ids[11] == 3048
  var alone = {ins: [5, 6, 7, 8, 9, 10, 11, 12], outs: f32s(8), ids: u32s(8)}
  rotate({x: 2, y: 0, z: 0, local: 2}, {id: 0, size: 1}, {vals: f32s(8), count: 0}, alone)  // alone: a workgroup and a subgroup of one
  expect alone.outs[2] == 700 && alone.ids[2] == 11
  // a barrier only some of a workgroup's invocations reach: a compile error (WGSL's uniformity, which the CPU's gangs share)
  var some = compileErr("gpu compute(4) fn f(c: ComputeIn) \{\n  if c.local < 2 \{ workgroupBarrier() }\n}")
  expect some.has("workgroupBarrier(), which runs only in uniform control flow") && some.has("(it comes from c.local) [gpu-uniformity]") && some.has(":2:")
  expect err(fn() { gpuDispatch(neighbour, {workgroups: 1}) }).has("f is a gpu compute fn, got neighbour")
  expect err(fn() { gpuDispatch(rotate, {workgroups: 1, groups: {Spans: io}, subgroupSize: 3}) }).has("subgroupSize is a power of 2")
  var w = wgsl(rotate)
  expect w.enables == "enable subgroups;\n" && !w.wgsl.has("enable")
  expect w.wgsl.has("var<workgroup> Scratch_vals: array<f32, 8>;\nvar<workgroup> Scratch_count: atomic<u32>;")
  expect w.wgsl.has("workgroupBarrier();") && w.wgsl.has("fut_sg_add_f32(Spans_ins[l_c.x])")
  expect w.wgsl.has("fn fut_sg_add_f32(x: f32) -> f32 \{ return subgroupAdd(x); }\n")
  // without the device's subgroups: in workgroup memory, subgroups of 32, each line where it was
  var e = w.emulated
  expect e.has("fn fut_sg_add_f32(x: f32) -> f32 \{ let me = fut_sg_lid % 32u;") && e.has("var acc: f32 = f32(0); for (var i = 0u; i < 32u; i++)")
  expect e.has("  fut_sg_lid = li; fut_sg_n = 8u; ") && e.has("SubgroupIn(li % 32u, 32u)") && !e.has("subgroup_size") && !e.has("subgroupAdd")
  expect e.has("var<workgroup> fut_sg: array<u32, 8>;\n") && e.split("\n").len() == w.wgsl.split("\n").len() + 3
  expect w.wgsl.has("@builtin(subgroup_invocation_id) sid: u32, @builtin(subgroup_size) ssz: u32")
  expect w.groups.len() == 1 && wgsl(split).enables == ""
  var bad = fn(src) { return compileErr("type W = \{t: workgroup<list<num>, 4>}\n" + src) }
  expect bad("type D = \{position: vec4f}\ngpu vertex fn v(i: VertexIn, w: W): D \{ return \{position: vec4f(0)} }").has("doesn't take workgroup memory (w: W)")
  expect bad("type D = \{position: vec4f}\ngpu fragment fn f(d: D): vec4f \{ workgroupBarrier() return vec4f(0) }").has("workgroupBarrier() is a compute fn's")
  expect bad("type D = \{position: vec4f}\ngpu fragment fn f(d: D): vec4f \{ return vec4f(subgroupAdd(1)) }").has("subgroupAdd() is a compute fn's here")
  expect bad("type M = \{t: workgroup<f32>, u: uniform<f32>}\ngpu fn f(m: M) \{ }").has("a group of workgroup memory holds only workgroup<T>s")
  expect bad("type M = \{t: workgroup<list<f32>>}\ngpu fn f(m: M) \{ }").has("workgroup memory's list has a size, written out")
  expect bad("gpu fn f(): u32 \{ return subgroupShuffle(1) }").has("subgroupShuffle")
  expect bad("gpu fn f(): u32 \{ return subgroupAnd(1.5) }").has("subgroupAnd() takes a u32 or an i32")
}

// Const parameters: const<T> (a bool, u32, i32 or num) is fixed when the shader is made. On the CPU it is a plain
// parameter; wgslFor(f, {name: value}) makes f's WGSL for those values: a copy of each fn for each set it is given,
// what they rule out (an if's branch, a ?:'s side, a match's other arms) dropped, and with it the resources only that used.
type Shade = {tint: uniform<vec4f>}
type Cache = {parts: storage<list<vec4f>>}
gpu fn tone(c: vec4f, mode: const<u32>, gain: const<f32>): vec4f {
  var r = vec4f(1)
  match mode {
    0 { r = c * gain }
    1 { r = c.zyxw }
    else { r = c + gain }
  }
  return r
}
type Fx = {position: vec4f, k: f32}
gpu vertex fn fxVs(v: VertexIn, ca: Cache, cached: const<bool>): Fx {
  var p = vec4f(0)
  if cached { p = ca.parts[v.index] } else if v.index > 2 { p = vec4f(1) }
  return {position: p, k: cached ? 1 : 0}
}
gpu fragment fn fxFs(o: Fx, s: Shade, lit: const<bool>, mode: const<u32>): vec4f {
  var c = vec4f(o.k)
  if lit && mode < 2 { c = s.tint.x * tone(c, mode, 2) }
  return tone(c, mode + 1, 0.5)
}
gpu fn twice(x: f32): f32 { return tone(vec4f(x), 0, 2).x }

test "const parameters: plain ones on the CPU, each set of values its own WGSL" {
  var shade = {tint: vec4f(3)}
  expect fxFs({position: vec4f(0), k: 1}, shade, true, 0) == vec4f(6) * 1 && fxFs({position: vec4f(0), k: 1}, shade, false, 1) == vec4f(1.5)
  expect fxVs({index: 0, instance: 0}, {parts: [vec4f(7)]}, true) == {position: vec4f(7), k: 1} && twice(3) == 6
  var on = wgslFor(fxFs, {lit: true, mode: 0})
  expect on.main == "gpu_fns_fxFs__t_0_main" && on.groups == [{name: "Shade", resources: [{name: "tint", type: "uniform"}]}]
  expect on.wgsl.has("fn gpu_fns_tone__0_x40000000(p_c: vec4f) -> vec4f \{\n  var l_c = p_c;\n  var l_mode: u32 = 0u;\n  var l_gain: f32 = 2.0;\n  var l_r: vec4f = vec4f(1.0);\n  \{\n    l_r = (l_c * l_gain);\n  }\n  return l_r;\n}")
  expect on.wgsl.has("fn gpu_fns_tone__1_x3f000000(") && on.wgsl.has("  if (true) \{") == false
  expect on.wgsl.has("  \{\n    l_c = (Shade_tint.x * gpu_fns_tone__0_x40000000(l_c));\n  }\n  return gpu_fns_tone__1_x3f000000(l_c);")
  var off = wgslFor([fxVs, fxFs], {lit: false, mode: 2, cached: false})
  expect off.groups == [] && !off.wgsl.has("Shade_tint") && !off.wgsl.has("Cache_parts") && off.wgsl.has("if ((l_v.index > 2u)) \{")
  expect off.wgsl.has("fn gpu_fns_fxVs__f_main(") && off.wgsl.has("return Fx(l_p, 0.0);")
  var cached = wgslFor(fxVs, {cached: true})
  expect cached.groups == [{name: "Cache", resources: [{name: "parts", type: "read-only-storage"}]}] && cached.wgsl.has("  \{\n    l_p = Cache_parts[l_v.index];\n  }\n")
  expect wgslFor(fxFs, {mode: 0, lit: true}).wgsl == on.wgsl && wgsl(twice).wgsl.has("fn gpu_fns_twice(p_x: f32) -> f32 \{\n  var l_x = p_x;\n  return gpu_fns_tone__0_x40000000(vec4f(l_x)).x;")
  expect wgsl(tone).wgsl.has("fn gpu_fns_tone(p_c: vec4f, p_mode: u32, p_gain: f32) -> vec4f")
  expect err(fn() { wgsl(fxFs) }).has("fxFs takes const lit, mode: wgslFor(fxFs, \{lit: ...}) makes its WGSL for their values")
  expect err(fn() { wgslFor(fxFs, {lit: true}) }).has("fxFs takes const mode: give its value (mode: ...)")
  expect err(fn() { wgslFor(fxFs, {lit: true, mode: -1}) }).has("fxFs's mode is a u32, a whole number from 0 to 2^32 - 1, got -1")
  expect err(fn() { wgslFor(fxFs, {lit: 1, mode: 0}) }).has("fxFs's lit is a bool, got number")
  expect err(fn() { wgslFor(fxFs, {lit: true, mode: 0, more: 1}) }).has("none of these gpu fns takes const more")
  var bad = fn(src) { return compileErr(src) }
  expect bad("gpu fn f(k: const<vec2f>): f32 \{ return 1 }").has("a const parameter is a bool, u32, i32 or f32, not vec2f")
  expect bad("gpu fn f(k: const<u32>): u32 \{ k = 2 return k }").has("k is const: its value is fixed when the shader is made")
  expect bad("gpu fn f(k: const<u32>): u32 \{ return k }\ngpu fn g(x: u32): u32 \{ return f(x) }").has("f's k is const: pass a value known when the shader is made")
  expect bad("gpu fn f(k: const<f32>): f32 \{ return k }\ngpu fn g(x: const<f32>): f32 \{ return f(x / 2) }").has("f's k is const")
}

// Immediates: immediate<T>, an entry point's parameter each draw sets (std/gpu's p.immediates), read by every stage of
// its pipeline. In WGSL a var<immediate>; on the CPU a plain T.
type Push = {offset: vec2f, tint: vec4f, id: u32}
type Pushed = {position: vec4f, c: vec4f}
gpu vertex fn pushVs(v: VertexIn, p: immediate<Push>): Pushed {
  return {position: vec4f(p.offset + vec2f(v.index, 0), 0, 1), c: p.tint}
}
gpu fragment fn pushFs(o: Pushed, p: immediate<Push>): vec4f { return o.c + vec4f(0, 0, 0, p.id) }
gpu compute(4) fn pushRun(c: ComputeIn, s: Cache, k: immediate<f32>) { s.parts[c.x] = vec4f(k) }

test "immediates: a var<immediate> in WGSL, a plain value on the CPU" {
  var push = {offset: vec2f(1, 2), tint: vec4f(0.5), id: 3}
  expect pushVs({index: 1, instance: 0}, push) == {position: vec4f(2, 2, 0, 1), c: vec4f(0.5)}
  expect pushFs({position: vec4f(0), c: vec4f(1)}, push) == vec4f(1, 1, 1, 4)
  var w = wgsl([pushVs, pushFs])
  expect w.wgsl.has("var<immediate> fut_immediate: Push;\n") && w.wgsl.split("var<immediate>").len() == 2
  expect w.wgsl.has("let r = gpu_fns_pushVs(VertexIn(vi, ii), fut_immediate);") && w.wgsl.has("return gpu_fns_pushFs(Pushed(io.position, io.c), fut_immediate);")
  expect w.fns[0].immediate == "Push" && w.fns[0].immediateSize == 48 && w.fns[1].immediate == "Push"
  expect wgsl(pushRun).immediate == "f32" && wgsl(pushRun).immediateSize == 4 && wgsl(pushRun).wgsl.has("gpu_fns_pushRun(ComputeIn(gid.x, gid.y, gid.z, li), fut_immediate);")
  expect wgsl(twice).immediate == nil
  expect gpuPack(pushVs, "immediate", push).bytes() == 48 && gpuUnpack(pushFs, "immediate", gpuPack(pushVs, "immediate", push)) == push
  var bad = fn(src) { return compileErr(src) }
  expect bad("gpu fn f(k: immediate<f32>): f32 \{ return k }").has("immediate<T> is an entry point's parameter (a gpu vertex, fragment or compute fn's): a gpu fn it calls takes a T")
  expect bad("gpu compute(1) fn f(c: ComputeIn, a: immediate<f32>, b: immediate<f32>) \{}").has("a gpu fn takes one immediate<T>: put its values in one struct")
  expect bad("gpu compute(1) fn f(c: ComputeIn, a: immediate<bool>) \{}").has("an immediate<T> is a number, vector or matrix, or a struct of them, not bool")
}

// Tables: a group's table<texture2d, n> holds n textures, read by index (bindless); on the CPU a list of images, an
// index past them an opaque black 1 x 1. Its WGSL calls fut_table_<method>(index, ...), which std/gpu makes for the
// device (wgsl's tableOps: which), a sample's sampler in the helper's name.
type Shelf = {books: table<texture2d, 8>, nearest: sampler}
type Spine = {position: vec4f, uv: vec2f, k: u32}
gpu fragment fn shelfFs(o: Spine, s: Shelf): vec4f {
  return s.books[o.k].sample(s.nearest, o.uv) + s.books[o.k + 1].load(0, 0, 0) * s.books[o.k].width(0)
}
gpu fn spineLevels(s: Shelf, k: u32): u32 { return s.books[k].levels() + s.books[k].height(0) }

test "tables: textures by index, a list of images on the CPU, std/gpu's helpers in WGSL" {
  var red = {width: 2, height: 1, format: "rgba8unorm", levels: [u8s([255, 0, 0, 255, 255, 0, 0, 255]), u8s([255, 0, 0, 255])]}
  var shelf = {books: [red], nearest: {filter: "nearest"}}
  expect shelfFs({position: vec4f(0), uv: vec2f(0.5), k: 0}, shelf) == vec4f(1, 0, 0, 3)  // red, and the blank (opaque black) past it times its width, 2
  expect shelfFs({position: vec4f(0), uv: vec2f(0.5), k: 1}, shelf) == vec4f(0, 0, 0, 2)
  expect spineLevels(shelf, 0) == 3 && spineLevels(shelf, 5) == 2
  var w = wgsl(shelfFs)
  expect w.wgsl.has("return (fut_table_sample__Shelf_nearest(l_o.k, l_o.uv) + (fut_table_load((l_o.k + 1u), 0u, 0u, 0u) * f32(fut_table_width(l_o.k, 0u))));")
  expect w.tableOps == ["load", "sample Shelf_nearest", "width"] && w.groups == [{name: "Shelf", resources: [{name: "books", type: "table-float", size: 8}, {name: "nearest", type: "sampler-filtering"}]}]
  expect w.wgsl.has("@group(0) @binding(0) var Shelf_nearest: sampler;")  // (the table takes no binding)
  expect wgsl(spineLevels).tableOps == ["height", "levels"]
  expect err(fn() { shelfFs({position: vec4f(0), uv: vec2f(0.5), k: 0}, {books: red, nearest: {}}) }).has(".books must be list, got a map")
  var bad = fn(src) { return compileErr(src) }
  expect bad("type T = \{t: table<sampler, 4>}\ngpu fn f(g: T): f32 \{ return 1 }").has("a table holds textures: table<texture2d, n> or table<texture2d<unfilterable>, n>")
  expect bad("type T = \{t: table<texture2d>}\ngpu fn f(g: T): f32 \{ return 1 }").has("a table has a size, the most textures it holds, from 1 to 1024")
  expect bad("type T = \{t: table<texture2d, 2>, u: table<texture2d, 2>}\ngpu fn f(g: T): f32 \{ return 1 }").has("a group has one table of textures")
  expect bad("type T = \{t: table<texture2d, 2>}\ngpu fn f(g: T): vec4f \{ var x = g.t return vec4f(0) }").has("t is a table of textures: a gpu fn reads one by its index")
  expect bad("type T = \{t: table<texture2d, 2>}\ngpu fn f(g: T): u32 \{ var x = g.t[0] return 0 }").has("a table's texture is read with its methods")
}

gpu fn quot(a: u32, b: u32): u32 { return a / b }
gpu fn row(v: u32): u32 { var k: u32 = v / 36 return k }
gpu fn squot(a: i32, b: i32): i32 { return a / b }
gpu fn ratio(v: u32): f32 { return f32(v) / 36 }
gpu fn wholeRatio(v: u32): f32 { return v / 36 }

test "a quotient of whole numbers wanted whole is their whole division, as u32(a / b) is in fut" {
  expect quot(4294967295, 3) == 1431655765 && quot(5, 0) == 5 && row(71) == 1 && row(72) == 2
  expect squot(-7, 2) == -3 && squot(7, -2) == -3 && squot(-2147483648, -1) == -2147483648 && squot(3, 0) == 3
  expect ratio(71) == 1.9722222089767456 && wholeRatio(71) == 1  // a u32's / is whole; num(v) / 36 for the fraction
  expect wgsl(row).wgsl.has("var l_k: u32 = (l_v / 36u);") && wgsl(ratio).wgsl.has("(f32(l_v) / 36.0)") && wgsl(wholeRatio).wgsl.has("f32((l_v / 36u))") && wgsl(squot).wgsl.has("return (l_a / l_b);")
}

// v[i] = e sets a local vector's component by index (on the CPU, v becomes a copy with it changed).
gpu fn corner(face: u32, k: u32): vec3f {
  var axis = face >> 1
  var q = vec3f(0)
  q[axis] = face % 2
  q[(axis + 1) % 3] = k == 1 || k == 2 ? 1 : 0
  q[(axis + 2) % 3] += k >= 2 ? 1 : 0
  return q - 0.5
}
gpu fn glowOf(sun: glow.Light): f32 { return glow.lit(sun, vec3f(0, 1, 0)) + corner(0, 0).x }

test "v[i] = e: a component by index, the same on the CPU as in WGSL" {
  expect corner(0, 0) == vec3f(-0.5, -0.5, -0.5)
  expect corner(3, 2) == vec3f(0.5, 0.5, 0.5)
  expect corner(5, 1) == vec3f(0.5, -0.5, 0.5)
  var w = wgsl(corner).wgsl
  expect w.has("l_q[l_axis] = f32((l_face % 2u));") && w.has("l_q[((l_axis + 1u) % 3u)] = select(0.0, 1.0, ((l_k == 1u) || (l_k == 2u)));")
  expect w.has("l_q[((l_axis + 2u) % 3u)] = (l_q[((l_axis + 2u) % 3u)] + select(0.0, 1.0, (l_k >= 2u)));")
}

test "wgsl([f, g]): several gpu fns in one shader, what they share declared once" {
  var w = wgsl([glowOf, bright, corner])
  expect w.entries == ["gpu_fns_glowOf", "gpu_fns_bright", "gpu_fns_corner"]
  expect len(w.wgsl.split("struct Light")) == 2 && len(w.wgsl.split("fn glow_lit(")) == 2
  expect len(w.wgsl.split("fn gpu_fns_corner(")) == 2 && w.wgsl.has("const glow_LEVELS: u32 = 4u;")
  expect w.wgsl.find("struct Light") < w.wgsl.find("fn ")  // structs and consts first
  expect err(fn() { wgsl([glowOf, 3]) }).has("expects a gpu fn, or a list of them")
}

// Derivatives: how a fragment's value changes to the next pixel, from the quad of 4 pixels the GPU runs it on
// (gpuQuad(f, lanes) on the CPU: (x, y), (x+1, y), (x, y+1), (x+1, y+1)). A pixel that discards still runs, as a helper,
// for its neighbours' derivatives.
type Ramp = {position: vec4f, t: f32}
gpu fragment fn rampFs(r: Ramp, f: FragmentIn): vec4f {
  var v = f.coord.x * f.coord.y
  if r.t > 1 { discard }
  return vec4f(math.dpdxFine(v), math.dpdyFine(v), math.fwidthCoarse(v), math.dpdx(r.t))
}
gpu fragment fn splitFs(r: Ramp): vec4f {
  var d = math.dpdy(r.t)  // (before the branch: a derivative needs the quad's 4 pixels together)
  if r.t > 0.5 { return vec4f(d) }
  return vec4f(0)
}
gpu fn slope(x: f32): f32 { return math.fwidth(x * x) }

test "derivatives: a fragment's, from its quad of pixels; elsewhere 0" {
  var lane = fn(x, y, t) { return [{position: vec4f(0), t: t}, {coord: vec4f(x + 0.5, y + 0.5, 0, 1), front: true}] }
  var q = gpuQuad(rampFs, [lane(4, 2, 0), lane(5, 2, 0.25), lane(4, 3, 2), lane(5, 3, 0.5)])
  expect q[0] == vec4f(2.5, 4.5, 7, 0.25) && q[1] == vec4f(2.5, 5.5, 7, 0.25) && q[3] == vec4f(3.5, 5.5, 7, -1.5)
  expect q[2] == nil  // discarded: a helper, whose t still counts for q[3]'s dpdx
  expect rampFs({position: vec4f(0), t: 0}, {coord: vec4f(4.5, 2.5, 0, 1), front: true}) == vec4f(0)  // a pixel alone
  expect slope(3) == 0 && math.dpdx(vec2f(1, 2)) == vec2f(0) && math.fwidth(5) == 0
  var at = fn(t) { return [{position: vec4f(0), t: t}] }
  var even = gpuQuad(splitFs, [at(1), at(1), at(3), at(3)])
  expect even[0] == vec4f(2) && even[3] == vec4f(2)
  var mixed = gpuQuad(splitFs, [at(0), at(1), at(4), at(1)])
  expect mixed[0] == vec4f(0) && mixed[1] == vec4f(0) && mixed[2] == vec4f(4)
  var inIf = compileErr("import \"std/math\" as math\ntype R = \{position: vec4f, t: f32}\ngpu fragment fn f(r: R): vec4f \{\n  if r.t > 0.5 \{ return vec4f(math.dpdy(r.t)) }\n  return vec4f(0)\n}")
  expect inIf.has("dpdy(), which takes derivatives from a quad of 4 invocations") && inIf.has("under the if at line 4") && inIf.has("[gpu-uniformity]")
  expect err(fn() { gpuQuad(splitFs, [at(0)]) }).has("lanes is a list of 4 pixels' arguments")
  expect err(fn() { gpuQuad(splitFs, [at(0), at(0), at(0), lane(0, 0, 0)]) }).has("each lane is a list of splitFs's 1 arguments")
  var w = wgsl(rampFs).wgsl
  expect w.has("dpdxFine(") && w.has("fwidthCoarse(") && w.has("dpdx(")
  expect compileErr("import \"std/math\" as math\ngpu compute(64) fn f(c: ComputeIn) \{ var k = math.fwidth(f32(c.x) * 1.5) }").has("math.fwidth() is a fragment's (it compares neighbouring pixels): this is a gpu compute fn")
}

// Textures and samplers: on the CPU a texture is an image ({width, height, format, levels: [each level's bytes]}) and a
// sampler a map of its fields, read and filtered as WebGPU says.
type Tex = {albedo: texture2d, smooth: sampler}
gpu fn texAt(m: Tex, uv: vec2f, level: f32): vec4f { return m.albedo.sampleLevel(m.smooth, uv, level) }
gpu fn texGrad(m: Tex, uv: vec2f, d: f32): vec4f { return m.albedo.sampleGrad(m.smooth, uv, vec2f(d, 0), vec2f(0, d)) }
gpu fn texel(m: Tex, x: u32, y: u32, level: u32): vec4f { return m.albedo.load(x, y, level) }
gpu fn texSize(m: Tex, level: u32): u32 { return m.albedo.width(level) * 100 + m.albedo.height(level) * 10 + m.albedo.levels() }
gpu fn texelPair(m: Tex): vec4f {
  var first = m.albedo.load(1, 0, 0)
  return first + m.albedo.load(1, 1, 0)
}
gpu fragment fn texFs(m: Tex, f: FragmentIn): vec4f { return m.albedo.sampleBias(m.smooth, f.coord.xy / 4, -1) }

test "textures: load, sample, filter and address as WebGPU does, on the CPU" {
  var px = u8s(16)
  for i in 0..4 { px[i * 4] = i * 80 px[i * 4 + 3] = 255 }  // a 2x2 of reds 0, 80, 160, 240
  var img = {width: 2, height: 2, format: "rgba8unorm", levels: [px, u8s([30, 60, 90, 255])]}
  var at = fn(s, uv, level) { return texAt({albedo: img, smooth: s}, uv, level) }
  var red = fn(n) { return vec4f(n / 255, 0, 0, 1) }
  expect texel({albedo: img, smooth: {}}, 1, 1, 0) == red(240) && texel({albedo: img, smooth: {}}, 0, 0, 1) == vec4f(30 / 255, 60 / 255, 90 / 255, 1)
  expect texSize({albedo: img, smooth: {}}, 0) == 222 && texSize({albedo: img, smooth: {}}, 1) == 112
  expect texelPair({albedo: img, smooth: {}}) == red(80) + red(240)
  expect at({}, vec2f(0.75, 0.25), 0) == red(80) && at({}, vec2f(1.25, 0.25), 0) == red(80)  // nearest, clamped
  expect at({address: "repeat"}, vec2f(1.25, 0.25), 0) == red(0) && at({address: "mirror"}, vec2f(1.25, 0.25), 0) == red(80)
  expect math.abs(at({filter: "linear"}, vec2f(0.5, 0.5), 0).x - 120 / 255) < 1e-6  // the 4 texels' mean
  expect math.abs(at({filter: "linear"}, vec2f(0.5, 0.5), 0.5).x - (120 / 255 + 30 / 255) / 2) > 0.1  // mipmap nearest: 0.5 rounds down
  expect math.abs(at({filter: "linear", mipmap: "linear"}, vec2f(0.5, 0.5), 0.5).x - (120 + 30) / 2 / 255) < 1e-6
  expect at({filter: "linear", lodMax: 0}, vec2f(0.5, 0.5), 1) == at({filter: "linear"}, vec2f(0.5, 0.5), 0)
  expect texGrad({albedo: img, smooth: {}}, vec2f(0.25), 1) == vec4f(30 / 255, 60 / 255, 90 / 255, 1)  // 2 texels a step: level 1
  var srgb = {width: 1, height: 1, format: "rgba8unorm-srgb", levels: [u8s([255, 128, 0, 128])]}
  var c = texel({albedo: srgb, smooth: {}}, 0, 0, 0)
  expect c.x == 1 && math.abs(c.y - 0.2158605) < 1e-6 && c.z == 0 && math.abs(c.w - 128 / 255) < 1e-7  // alpha stays linear
  var halfs = {width: 1, height: 1, format: "r16float", levels: [u8s([0x00, 0x3e])]}  // 1.5
  expect texel({albedo: halfs, smooth: {}}, 0, 0, 0) == vec4f(1.5, 0, 0, 1)
  var q = []
  for i in 0..4 { q.push([{albedo: img, smooth: {}}, {coord: vec4f(i % 2 + 0.5, floor(i / 2) + 0.5, 0, 1), front: true}]) }
  expect gpuQuad(texFs, q)[0] == red(0)  // 1/2 texel a pixel, biased -1: level 0
  expect texFs({albedo: img, smooth: {}}, {coord: vec4f(0.5, 0.5, 0, 1), front: true}) == red(0)  // a pixel alone: level 0
  var w = wgsl([texAt, texel, texSize, texFs]).wgsl
  expect w.has("var Tex_albedo: texture_2d<f32>;") && w.has("var Tex_smooth: sampler;")
  expect w.has("textureSampleLevel(") && w.has("textureLoad(") && w.has("textureNumLevels(") && w.has("textureSampleBias(")
  expect err(fn() { texel({albedo: {width: 2, height: 2, format: "rgba8unorm", levels: [u8s(8)]}, smooth: {}}, 0, 0, 0) }).has("level 0 of a 2x2 rgba8unorm image is 16 bytes")
  expect err(fn() { texel({albedo: {width: 2, height: 2, format: "rgb8", levels: [px]}, smooth: {}}, 0, 0, 0) }).has("an image's format is rgba8unorm")
  expect err(fn() { texel({albedo: img, smooth: {}}, 0, 0, 2) }).has("level 2 of a texture of 2")
  expect err(fn() { at({filter: "cubic"}, vec2f(0), 0) }).has("is \"nearest\" or \"linear\", not \"cubic\"")
  var T = "type T = \{t: texture2d, s: sampler}\ntype P = \{position: vec4f}\n"
  expect compileErr(T + "gpu vertex fn f(m: T, v: VertexIn): P \{ return \{position: m.t.sample(m.s, vec2f(0))} }").has("sample() picks its level from neighbouring pixels, which only a fragment has: use sampleLevel(s, uv, 0)")
  expect compileErr(T + "gpu fn f(m: T): vec4f \{ var t = m.t\n return vec4f(0) }").has("t is a texture: a gpu fn reads it with its methods")
  expect compileErr(T + "gpu fn f(m: T): vec4f \{ return m.t.sample(vec2f(0), vec2f(0)) }").has("sample() takes a sampler first")
  expect compileErr(T + "gpu fn f(m: T): vec4f \{ return m.t.blur(1) }").has("a texture's methods are sample(s, uv)")
}

// A fragment fn's colors, a pass's target each (g.pass({targets: [...]})), and its depth
type Gbuf = {albedo: vec4f, normal: vec4f, depth: f32}
gpu fragment fn gbufFs(f: FragmentIn): Gbuf { return {albedo: vec4f(1), normal: vec4f(0, 0, 1, 0), depth: f.coord.z} }
gpu fragment fn plainFs(f: FragmentIn): vec4f { return f.coord }

test "fragment colors: a target each, named in wgsl()'s colors" {
  expect wgsl(gbufFs).colors == ["albedo", "normal"] && wgsl(plainFs).colors == [""]
  var w = wgsl(gbufFs).wgsl
  expect w.has("@location(0) albedo: vec4f") && w.has("@location(1) normal: vec4f") && w.has("@builtin(frag_depth) depth: f32")
  var depth = {width: 1, height: 1, format: "depth32float", levels: [f32s([0.25])]}
  expect readDepth({t: depth}) == 0.25
  expect wgsl(gbufFs).colorTypes == ["vec4f", "vec4f"]
  var ids = wgsl([idFs, idAt]).wgsl
  expect ids.has("@location(0) id: u32") && ids.has("@location(1) shade: vec4f") && ids.has("var IdTex_t: texture_2d<u32>;") && ids.has("textureLoad(IdTex_t, vec2u(") && ids.has(", 0u).x;")
  var img = {width: 2, height: 1, format: "r32uint", levels: [u32s([7, 0xffffffff])]}
  expect idAt({t: img}, 0) == 7 && idAt({t: img}, 1) == 0xffffffff && idFs({coord: vec4f(3.5, 0, 0, 1), front: true}).id == 3
  var U = "type U = \{t: texture2d<u32>, s: sampler}\n"
  expect compileErr(U + "gpu fn f(m: U): vec4f \{ return m.t.sampleLevel(m.s, vec2f(0), 0) }").has("a texture2d<u32> holds whole numbers, which don't filter: read it with load(x, y, level)")
  expect compileErr(U + "gpu fn f(m: U): vec4f \{ return m.t.load(0, 0, 0) }").has("u32")
  expect compileErr("type W = \{t: texture2d<u8>}\ngpu fn f(w: W): u32 \{ return 0 }").has("or texture2d<u32> (whole numbers, read with load())")
  expect compileErr("gpu fragment fn f(c: FragmentIn): i32 \{ return 1 }").has("a vec4f (or a u32, for an r32uint target)")
}
type Ids = {id: u32, shade: vec4f}
gpu fragment fn idFs(f: FragmentIn): Ids { return {id: f.coord.x, shade: vec4f(1)} }
type IdTex = {t: texture2d<u32>}
gpu fn idAt(d: IdTex, x: u32): u32 { return d.t.load(x, 0, 0) }
type DepthTex = {t: texture2d<unfilterable>}
gpu fn readDepth(d: DepthTex): f32 { return d.t.load(0, 0, 0).x }

// gpuDraw: a draw on the CPU. The triangles of a quad cover each pixel once (the top-left rule takes a shared edge's
// pixels for one of them), and its picture is the pixels' fragments, depth-tested and blended.
type Hits = {hits: storage<list<u32>>}
type Spot = {position: vec4f, tint: vec4f}
gpu vertex fn spotVs(v: VertexIn): Spot {
  var corners = [vec2f(-1, -1), vec2f(1, -1), vec2f(1, 1), vec2f(-1, -1), vec2f(1, 1), vec2f(-1, 1)]
  var p = corners[v.index % 6] * (0.5 + f32(v.instance) * 0.25)
  return {position: vec4f(p, 0.5 - f32(v.instance) * 0.25, 1), tint: vec4f(v.instance, 0.5, 1 - f32(v.instance), 0.5)}
}
gpu fragment fn countFs(s: Spot, h: Hits, f: FragmentIn): vec4f {
  var x: u32 = f.coord.x
  var y: u32 = f.coord.y
  h.hits[y * 8 + x] += 1
  return s.tint
}

test "gpuDraw: each pixel of a quad once; depth, blending and what it says is wrong" {
  var hits = []
  for i in 0..64 { hits.push(0) }
  var pic = gpuDraw({vertex: spotVs, fragment: countFs, count: 6, width: 8, height: 8, groups: [{hits: hits}], clear: 0x000000})
  var inside = 0
  for i in 0..64 { expect hits[i] <= 1 inside += hits[i] }
  expect inside == 16  // the middle 4 x 4
  var px = pic.colors[0].levels[0]
  expect px[(3 * 8 + 3) * 4 + 1] == 128 && px[(3 * 8 + 3) * 4 + 2] == 255 && px[(3 * 8 + 3) * 4 + 3] == 128
  var over = gpuDraw({vertex: spotVs, fragment: countFs, count: 6, width: 8, height: 8, groups: [{hits: hits}], blend: true})
  var o = over.colors[0].levels[0]
  expect o[(3 * 8 + 3) * 4] == 0 && o[(3 * 8 + 3) * 4 + 1] == 64 && o[(3 * 8 + 3) * 4 + 2] == 128 && o[(3 * 8 + 3) * 4 + 3] == 255  // half over black
  expect px[0] == 0 && px[3] == 255 && pic.depth[3 * 8 + 3] == 1  // no depth test: the depth stays as it was
  // two instances, the second bigger and nearer: with depth it covers the first
  for i in 0..64 { hits[i] = 0 }
  var two = gpuDraw({vertex: spotVs, fragment: countFs, count: 6, instances: 2, width: 8, height: 8, groups: {Hits: {hits: hits}}, depth: true})
  expect two.depth[3 * 8 + 3] == 0.25 && two.depth[0] == 1 && two.colors[0].levels[0][(3 * 8 + 3) * 4] == 255
  expect gpuDraw({width: 2, height: 2, clear: 0xff8000}).colors[0].levels[0] == u8s([255, 128, 0, 255, 255, 128, 0, 255, 255, 128, 0, 255, 255, 128, 0, 255])
  expect err(fn() { gpuDraw({vertex: spotVs, fragment: countFs, count: 6, width: 8, height: 8}) }).has("groups is a list of 1 groups")
  expect err(fn() { gpuDraw({vertex: spotVs, fragment: countFs, width: 8, height: 8, groups: [{hits: hits}]}) }).has("count is how many vertices it draws")
  expect err(fn() { gpuDraw({vertex: spotVs, fragment: countFs, count: 3, groups: [{hits: hits}]}) }).has("width and height are the picture's size")
  expect err(fn() { gpuDraw({vertex: spotVs, fragment: countFs, count: 3, width: 2, height: 2, targets: ["depth32float"], groups: [{hits: hits}]}) }).has("a target's format is rgba8unorm")
}

gpu fragment fn shadeSpot(s: Spot, f: FragmentIn, tint: Shade): Ids {
  var shade = s.tint
  for i in 1..4 { shade = shade * 0.875 + vec4f(f.coord.x * 0.0078125) }
  return {id: u32(f.coord.y) * 8 + u32(f.coord.x), shade: shade * tint.tint}
}
test "gpuDraw keeps pixel, depth and integer attachments identical in compiled batches" {
  var draw = fn(lanes) {
    return gpuDraw({vertex: spotVs, fragment: shadeSpot, count: 6, instances: 2, width: 8, height: 8,
      targets: ["r32uint", "rgba8unorm"], groups: {Shade: {tint: vec4f(0.5, 1, 0.75, 1)}}, depth: true, lanes: lanes})
  }
  var a = draw(1)
  expect a.depth[27] == 0.25 && a.colors[0].levels[0].as(u32s)[27] == 27
  for lanes in [7, 64] {
    var b = draw(lanes)
    expect a.depth == b.depth
    for i in 0..2 { expect a.colors[i].levels[0] == b.colors[i].levels[0] }
  }
}

type Ink = {values: storage<list<f32>>}
gpu vertex fn inkVs(v: VertexIn, s: Shade): Spot {
  var corners = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  return {position: vec4f(corners[v.index], v.instance == 0 ? 0.5 : 0.25, 1), tint: s.tint}
}
gpu fragment fn inkFs(s: Spot, ink: Ink): vec4f {
  ink.values[0] = 0
  return s.tint
}
test "CPU vertex uniforms can observe aliased fragment storage between instances" {
  var data = f32s([1, 0.5, 0.25, 1])
  var draw = gpuDraw({vertex: inkVs, fragment: inkFs, count: 3, instances: 2, width: 2, height: 2,
    groups: {Shade: {tint: data}, Ink: {values: data}}, depth: true})
  var pixels = draw.colors[0].levels[0]
  expect pixels[0] == 0 && pixels[1] == 128 && draw.depth[0] == 0.25
}

type CpuCorners = {points: storage<list<vec3f>>, offset: storage<vec3f>}
gpu fn storedPoint(source: CpuCorners, at: u32): vec3f { return source.points[at] + source.offset }
gpu vertex fn storedVs(v: VertexIn, source: CpuCorners): Spot {
  return {position: vec4f(storedPoint(source, v.index), 1), tint: vec4f(0.25, 0.5, 0.75, 1)}
}
gpu fragment fn storedFs(s: Spot): vec4f { return s.tint }
test "CPU shader calls and vertex batches read packed storage and ordinary values" {
  var points = [vec3f(-1, -1, 0.5), vec3f(3, -1, 0.5), vec3f(-1, 3, 0.5)]
  var source = {points: gpuPack(storedVs, "CpuCorners.points", points), offset: gpuPack(storedVs, "CpuCorners.offset", vec3f(0))}
  expect storedVs({index: 2, instance: 0}, source).position == vec4f(-1, 3, 0.5, 1)
  expect err(fn() { storedVs({index: 3, instance: 0}, source) }).has("index 3")
  var draw = fn(lanes) {
    return gpuDraw({vertex: storedVs, fragment: storedFs, count: 3, width: 2, height: 2, groups: {CpuCorners: source}, lanes: lanes})
  }
  var a = draw(7).colors[0].levels[0]
  expect a == draw(1).colors[0].levels[0] && a[0] == 64 && a[1] == 128 && a[2] == 191
  source = {points: points, offset: vec3f(0)}
  expect storedPoint(source, 2) == vec3f(-1, 3, 0.5) && draw(7).colors[0].levels[0] == a
  expect err(fn() { storedPoint({points: [17], offset: vec3f(0)}, 0) }).has("vec3f")
}

// A word's bits: an f32's as a u32 and back (WGSL's bitcast), and a u32's bits counted
type Bits = {bits: u32, back: f32, ones: u32, zeros: u32}
gpu fn bitsOf(x: f32, u: u32): Bits { return {bits: f32Bits(x), back: f32FromBits(u), ones: countOneBits(u), zeros: countLeadingZeros(u)} }
gpu fn sameBits(u: u32): u32 { return f32Bits(f32FromBits(u)) }

test "bits: an f32's as a u32 and back, and a u32's counted, in plain code as in a gpu fn" {
  expect f32Bits(1.5) == 0x3fc00000 && f32FromBits(0x3fc00000) == 1.5 && f32FromBits(f32Bits(0.1)) == f32s([0.1])[0] && f32Bits(-0.0) == 0x80000000
  expect countOneBits(0xff00ff) == 16 && countLeadingZeros(1) == 31 && countLeadingZeros(0) == 32 && countOneBits(0) == 0
  expect bitsOf(1.5, 0x80000001) == {bits: 0x3fc00000, back: f32FromBits(0x80000001), ones: 2, zeros: 0}
  expect bitsOf(0.1, 255) == {bits: f32Bits(0.1), back: f32FromBits(255), ones: 8, zeros: 24}
  for bits in [0, 0x80000000, 1, 0x7f800000, 0x7fa12345, 0xffc12345] { expect sameBits(bits) == bits }
  expect bitsOf(f32FromBits(0x7fc12345), 0).bits == 0x7fc12345
  var w = wgsl(bitsOf).wgsl
  expect w.has("bitcast<u32>(l_x)") && w.has("bitcast<f32>(l_u)") && w.has("countOneBits(l_u)") && w.has("countLeadingZeros(l_u)")
  expect err(fn() { countOneBits(1.5) }).has("countOneBits() takes a u32")
  expect compileErr("gpu fn f(x: f32): u32 \{ return countOneBits(x) }").has("countOneBits() takes a u32")
}

// Gangs: gpuDispatch runs up to 64 invocations at once (lanes: n; 1: one after another), each node for the lanes
// that reach it, so divergent ifs, loops that break and continue at different times, early returns, switches and
// lists read and set at each lane's own index give the bits one at a time gives
type Mixed = {p: vec3f, k: u32, tag: i32}
type GangIo = {xs: storage<list<f32>>, ms: storage<list<Mixed>>, out: storage<list<f32>>, words: storage<list<u32>>, count: storage<list<atomic<u32>>>, h: storage<list<f16>>}
gpu var STEPS: list<list<u32>> = [[1, 2, 3], [5, 8, 13], [21, 34, 55]]
gpu fn firstOver(x: f32, limit: f32): f32 {
  var s = 0.0
  for i in 0..32 {
    s += x*i
    if s > limit { return i }
  }
  return -1
}
gpu fn wobble(v: vec3f, k: u32): vec3f {
  var w = v
  match k % 4 { 0 { w.x = -w.x } 1 { w = w.zyx } 2 { w[k % 3] = 7 } else { w = w.cross(vec3f(0, 1, 0)) } }
  return w
}
gpu compute(16) fn gangs(c: ComputeIn, io: GangIo) {
  var i = c.x
  var x = io.xs[i]
  var m = io.ms[i % 7]
  var stack = u32s(8)
  var top: u32 = 0
  var n: u32 = i
  while n > 0 {
    if n % 3 == 0 { n = n/3 continue }
    if top >= 8 { break }
    stack[top] = n
    top += 1
    n = n - 1
  }
  var acc = 0.0
  for j in 0..8 {
    if j >= f32(top) { break }
    acc += f32(stack[j])*0.5
  }
  var w = wobble(m.p*x, m.k + i)
  var ii: i32 = i
  var t = m.tag*(ii - 20) % 7
  var sel = x > 0.5 && (i & 1) == 1 ? w.length() : (x < 0.2 || m.k == 3 ? w.normalize().x : math.smoothstep(0.1, 0.9, x))
  var mat = mat3x3f(w, w.zxy, vec3f(1, 2, 3))*vec3f(x, 1, 2)
  io.out[i] = acc + firstOver(x + 0.01, 3) + sel + f32(t) + mat.dot(vec3f(0.25)) + f32(STEPS[i % 3][(i/3) % 3]) + math.sin(x*9) + math.pow(x, 1.5)
  var whole: u32 = acc
  io.words[i] = (i << 4) ^ (top*2654435761) + whole % 5 + countOneBits(i)
  if acc > 3 { io.count[0].add(1) }
  io.h[i] = f16(x)*f16(3.1) + f16(i)
  io.ms[i % 7].p.y += 0  // (setting a field where it is, read back unchanged)
}

test "gangs: invocations run at once, divergent, as one at a time does" {
  var n = 16*12 + 0
  var xs = f32s(n)
  for i in 0..n { xs[i] = math.fract(i*0.618034) }
  var each = []
  for lanes in [1, 64, 5, 16] {
    var ms = []
    for i in 0..7 { ms.push({p: vec3f(i, 1 - i*0.5, 0.25*i), k: i*3, tag: i - 3}) }
    var io = {xs: xs, ms: ms, out: f32s(n), words: u32s(n), count: [0], h: [0]}
    io.h = []
    for i in 0..n { io.h.push(0) }
    gpuDispatch(gangs, {workgroups: n/16, groups: {GangIo: io}, lanes: lanes})
    each.push(io)
  }
  for k in 1..4 {
    var differ = 0
    for i in 0..n {
      if f32Bits(each[k].out[i]) != f32Bits(each[0].out[i]) || each[k].words[i] != each[0].words[i] || f32Bits(each[k].h[i]) != f32Bits(each[0].h[i]) { differ += 1 }
    }
    expect differ == 0 && each[k].count[0] == each[0].count[0]
  }
  expect each[0].count[0] > 0 && each[0].count[0] < n
  expect err(fn() { gpuDispatch(gangs, {workgroups: 1, groups: {GangIo: each[0]}, lanes: 65}) }).has("lanes is a whole number from 1 to 64")
}

// a draw's vertices and fragments in gangs: three overlapping triangles, a fragment fn that loops, breaks and
// discards by pixel, the same picture (and depth) whatever the gang's size
type Wavy = {position: vec4f, uv: vec2f, shade: f32}
gpu vertex fn wavyVs(v: VertexIn): Wavy {
  var t = v.index / 3
  var k = v.index % 3
  var a = f32(t) * 2.1 + f32(k) * 2.0944
  var r = 0.9 - f32(t) * 0.2
  return {position: vec4f(math.cos(a) * r, math.sin(a) * r, 0.2 + f32(t) * 0.25, 1), uv: vec2f(k == 1 ? 1 : 0, k == 2 ? 1 : 0), shade: f32(t) * 0.3}
}
gpu fragment fn wavyFs(w: Wavy, f: FragmentIn): vec4f {
  var s = 0.0
  var i = 0
  while i < 12 {
    s += math.sin(w.uv.x * 7 + i) * w.uv.y
    if s > 1.5 { break }
    i += 1
  }
  var x: u32 = f.coord.x
  var y: u32 = f.coord.y
  if (x * 7 + y * 3) % 5 == 0 { discard }
  return vec4f(math.fract(s), w.shade + i * 0.05, w.uv.x, 1)
}

test "gangs: a draw's vertices and fragments, divergent and discarding, as one at a time draws them" {
  var pics = []
  for lanes in [1, 64, 7] {
    pics.push(gpuDraw({vertex: wavyVs, fragment: wavyFs, count: 9, width: 24, height: 20, depth: true, lanes: lanes}))
  }
  var px = pics[0].colors[0].levels[0]
  var drawn = 0
  for i in 0..24*20 { if px[4 * i + 3] == 255 { drawn += 1 } }
  expect drawn > 100
  for k in 1..3 {
    var differ = 0
    var p = pics[k].colors[0].levels[0]
    for i in 0..px.len() { if p[i] != px[i] { differ += 1 } }
    for i in 0..24*20 { if f32Bits(pics[k].depth[i]) != f32Bits(pics[0].depth[i]) { differ += 1 } }
    expect differ == 0
  }
  expect err(fn() { gpuDraw({vertex: wavyVs, fragment: wavyFs, count: 3, width: 2, height: 2, lanes: 0}) }).has("lanes is a whole number from 1 to 64")
}

// a workgroup a gang where its invocations meet: barriers, workgroup memory and subgroups' operations, the same bits
// as one invocation at a time meeting there
type Tree = {part: workgroup<list<f32>, 32>}
type TreeIo = {xs: storage<list<f32>>, sums: storage<list<f32>>, scans: storage<list<f32>>, ids: storage<list<u32>>}
gpu compute(32) fn treeSum(c: ComputeIn, s: SubgroupIn, t: Tree, io: TreeIo) {
  var x = io.xs[c.x]
  t.part[c.local] = x
  workgroupBarrier()
  var step: u32 = 16
  while step > 0 {
    if c.local < step { t.part[c.local] = t.part[c.local] + t.part[c.local + step] }
    workgroupBarrier()
    step = step / 2
  }
  io.sums[c.x] = t.part[0] + subgroupAdd(x * 0.5)
  io.scans[c.x] = subgroupExclusiveAdd(x) - subgroupShuffleDown(x, 1) + subgroupBroadcastFirst(x)
  io.ids[c.x] = s.id * 100 + (subgroupAll(x > -2) ? 1 : 0) + (subgroupElect() ? 10 : 0)
}

test "gangs: a workgroup's invocations meeting at barriers and subgroups' operations, as one at a time meets there" {
  var n = 96
  var xs = f32s(n)
  for i in 0..n { xs[i] = math.sin(i * 2.3) + 0.001 * i }
  for sg in [8, 32] {
    var each = []
    for lanes in [1, 64] {
      var io = {xs: xs, sums: f32s(n), scans: f32s(n), ids: u32s(n)}
      gpuDispatch(treeSum, {workgroups: 3, groups: {TreeIo: io}, subgroupSize: sg, lanes: lanes})
      each.push(io)
    }
    for k in 1..2 {
      var differ = 0
      for i in 0..n {
        if f32Bits(each[k].sums[i]) != f32Bits(each[0].sums[i]) || f32Bits(each[k].scans[i]) != f32Bits(each[0].scans[i]) || each[k].ids[i] != each[0].ids[i] { differ += 1 }
      }
      expect differ == 0
    }
    expect each[0].ids[sg + 1] == 101 && each[0].ids[sg] == 11
  }
}

// 64-bit whole numbers: u64 and i64, two words each on the CPU (low, high) and a vec2u in WGSL, their arithmetic done in
// u32s; + - * wrapping, / and % whole (an i64's / toward zero, its % floored), shifts by 0 to 63
type Wide = {xs: storage<list<u64>>, ys: storage<list<i64>>, out: storage<list<u64>>, iout: storage<list<i64>>}
gpu compute(8) fn wideOps(c: ComputeIn, w: Wide) {
  var i = c.x
  var a = w.xs[2 * i]
  var b = w.xs[2 * i + 1]
  var k: u32 = (i * 23) % 64
  var at = 9 * i
  w.out[at] = a + b
  w.out[at + 1] = a - b
  w.out[at + 2] = a * b
  w.out[at + 3] = a / b
  w.out[at + 4] = a % b
  w.out[at + 5] = a << k
  w.out[at + 6] = a >> k
  w.out[at + 7] = -a
  var f: u32 = 0
  if a < b { f = f | 1 }
  if a <= b { f = f | 2 }
  if a > b { f = f | 4 }
  if a >= b { f = f | 8 }
  if a == b { f = f | 16 }
  if a != b { f = f | 32 }
  w.out[at + 8] = f
  var s = w.ys[2 * i]
  var t = w.ys[2 * i + 1]
  var j = 6 * i
  w.iout[j] = s / t
  w.iout[j + 1] = s % t
  w.iout[j + 2] = s >> k
  w.iout[j + 3] = s * t
  w.iout[j + 4] = -s
  var g: i32 = 0
  if s < t { g = g | 1 }
  if s <= t { g = g | 2 }
  if s > t { g = g | 4 }
  if s >= t { g = g | 8 }
  w.iout[j + 5] = g
}
type WideTally = {total: storage<atomic<u64>>, mask: storage<atomic<u64>>}
gpu compute(64) fn wideTally(c: ComputeIn, t: WideTally) {
  var v: u64 = c.x
  t.total.add((v << 32) + 4294967295)  // (each low half's carries into the high half)
  t.mask.or(v << c.x)
}
type Counted = {n: u32, sum: atomic<u64>, last: u64}
type Counts = {c: storage<Counted>}
gpu compute(4) fn counted(c: ComputeIn, k: Counts) {
  k.c.sum.add(k.c.last)
  k.c.n = 7
}
type CounterRows = {rows: storage<list<Counted>>}
gpu compute(4) fn countRows(c: ComputeIn, k: CounterRows) {
  var row = c.x % 2
  k.rows[row].sum.add(k.rows[row].last)
  workgroupBarrier()
  k.rows[row].n = 7
}
test "compiled atomic fields retain shared maps in ordinary GPU storage" {
  var first = {n: 1, sum: u64(9007199254740993), last: u64(2)}
  var second = {n: 3, sum: u64(18446744073709551615), last: u64(1)}
  var rows = [first, second]
  gpuDispatch(countRows, {workgroups: 1, groups: {CounterRows: {rows: rows}}})
  expect first.n == 7 && first.sum == u64(9007199254740997) && first.last == 2
  expect second.n == 7 && second.sum == 1 && second.last == 1
  var single = {n: 2, sum: u64(4294967295), last: u64(3)}
  counted({x: 0, y: 0, z: 0, local: 0}, {c: single})
  expect single.n == 7 && single.sum == u64(4294967298) && single.last == 3
}
gpu fn twice64(x: u64): u64 { return x * 2 }
gpu fn negated(x: i64): i64 { return -x }
gpu fn wideFloat(x: u64): f32 { return x }
gpu fn fromFloat(f: f32): i64 { return f }
gpu fn unsignedOf(f: f32): u64 { return f }
gpu fn halves(x: u64): u32 {
  var lo: u32 = x
  var hi: u32 = x >> 32
  return hi * 1000 + lo
}
gpu fn joined(hi: u32, lo: u32): u64 {
  var h: u64 = hi
  return (h << 32) | lo
}

test "u64 and i64: 64-bit whole numbers, as WGSL's u32s make them" {
  var io = {xs: u32s([4294967295, 4294967295, 1, 0, 3, 1, 5, 1, 0, 2147483648, 3, 0, 2788225870, 28744523, 987654321, 0, 5, 0, 0, 0, 3405691582, 3735928559, 2309737967, 19088743, 7, 0, 0, 256, 0, 2097152, 4294967295, 2097151]), ys: u32s([4294967289, 4294967295, 2, 0, 7, 0, 4294967294, 4294967295, 4294967289, 4294967295, 4294967294, 4294967295, 0, 2147483648, 4294967295, 4294967295, 0, 2147483648, 3, 0, 2249056121, 28744, 4294966296, 4294967295, 4294967291, 4294967295, 0, 0, 4294967295, 4294967295, 0, 256]), out: u32s(144), iout: u32s(96)}
  gpuDispatch(wideOps, {workgroups: 1, groups: {Wide: io}})
  var want = [0, 0, 4294967294, 4294967295, 4294967295, 4294967295, 4294967295, 4294967295, 0, 0, 4294967295, 4294967295, 4294967295, 4294967295, 1, 0, 44, 0, 8, 2, 4294967294, 4294967295, 15, 8, 0, 0, 3, 1, 25165824, 8388608, 512, 0, 4294967293, 4294967294, 35, 0, 3, 2147483648, 4294967293, 2147483647, 0, 2147483648, 2863311530, 715827882, 2, 0, 0, 0, 131072, 0, 0, 2147483648, 44, 0, 3775880191, 28744523, 1800571549, 28744523, 1951656174, 765022308, 124999998, 0, 862654320, 0, 3323881920, 919824756, 1563527066, 898266, 1506741426, 4266222772, 44, 0, 5, 0, 5, 0, 0, 0, 5, 0, 0, 0, 1342177280, 0, 0, 0, 4294967291, 4294967295, 44, 0, 1420462253, 3755017303, 1095953615, 3716839816, 3930357090, 2125892084, 195, 0, 3978354097, 13623569, 0, 3589275648, 7125, 0, 889275714, 559038736, 44, 0, 7, 256, 7, 4294967040, 0, 1792, 0, 0, 7, 0, 7168, 0, 0, 0, 4294967289, 4294967295, 35, 0, 4294967295, 4194303, 1, 0, 0, 4292870144, 1, 0, 1, 0, 0, 0, 1048576, 0, 0, 4292870144, 44, 0]
  var iwant = [4294967293, 4294967295, 1, 0, 4294967289, 4294967295, 4294967282, 4294967295, 7, 0, 3, 0, 4294967293, 4294967295, 4294967295, 4294967295, 0, 0, 4294967282, 4294967295, 4294967289, 4294967295, 12, 0, 3, 0, 4294967295, 4294967295, 4294967295, 4294967295, 14, 0, 7, 0, 3, 0, 0, 2147483648, 0, 0, 0, 4227858432, 0, 2147483648, 0, 2147483648, 3, 0, 1431655766, 3579139413, 1, 0, 0, 4294967288, 0, 2147483648, 0, 2147483648, 3, 0, 1097262572, 4294967267, 4294966641, 4294967295, 0, 0, 1506742104, 4266222772, 2045911175, 4294938551, 12, 0, 4294967291, 4294967295, 0, 0, 4294967295, 4294967295, 0, 0, 5, 0, 3, 0, 0, 0, 4294967295, 255, 4294967295, 4294967295, 0, 4294967040, 1, 0, 3, 0]
  var differ = 0
  for i in 0..144 { if io.out[i] != want[i] { differ += 1 } }
  for i in 0..96 { if io.iout[i] != iwant[i] { differ += 1 } }
  expect differ == 0
  var tl = {total: u32s(2), mask: u32s(2)}
  gpuDispatch(wideTally, {workgroups: 1, groups: {WideTally: tl}})
  expect tl.total[0] == 4294967232 && tl.total[1] == 2079 && tl.mask[0] == 4294966266 && tl.mask[1] == 4294967295
  // in plain code a u64 or i64: exact, compared with a number by value
  expect typeOf(twice64(1)) == "u64" && typeOf(negated(1)) == "i64" && twice64(u64(9007199254740993)) == u64(18014398509481986)
  expect twice64(2 ** 52) == 2 ** 53 && twice64(2 ** 63) == 0 && negated(-5) == 5 && negated(2 ** 40) == -(2 ** 40)
  expect wideFloat(2 ** 40 + 1) == 2 ** 40 && wideFloat(12345) == 12345
  expect fromFloat(-3.7) == -3 && fromFloat(1e30) == i64(9223372036854775807) && fromFloat(-1e30) == -(2 ** 63) && unsignedOf(-5) == 0
  expect halves(2 ** 33 + 7) == 2007 && joined(3, 9) == 3 * 2 ** 32 + 9
  var neg = -1  // (untyped: twice64(-1) itself is a compile error)
  expect err(fn() { twice64(neg) }).has("must be u64, got the number -1")
  // a struct's 64-bit atomic is two atomic<u32>s aligned as a u64: at byte 8 here, as the CPU lays it out
  expect wgsl(counted).wgsl.has("  @align(8) sum: array<atomic<u32>, 2>,\n  last: vec2u,")
  var cb = gpuPack(counted, "Counts.c", {n: 1, sum: 2 ** 40, last: 3})
  expect cb.len() == 24 && cb[8 + 5] == 1 && cb[16] == 3
  var cc = {c: cb}
  gpuDispatch(counted, {workgroups: 1, groups: {Counts: cc}})
  expect gpuUnpack(counted, "Counts.c", cb).sum == 2 ** 40 + 12 && cb[0] == 7
  var w = wgsl(wideOps).wgsl
  expect w.has("var<storage, read_write> Wide_out: array<vec2u>;") && w.has("fut_add64(l_a, l_b)") && w.has("fut_i64_mod(l_s, l_t)")
  expect w.has("fut_u64_lt(l_a, l_b)") && w.has("fn fut_u64_divmod(") && !wgsl(twice64).wgsl.has("fut_imod")
  var tw = wgsl(wideTally).wgsl
  expect tw.has("WideTally_total: array<atomic<u32>, 2>") && tw.has("let lo = atomicAdd(&WideTally_total[0], v.x);")
  expect compileErr("gpu fn f(a: u64, b: i32): u64 \{ return a + b }").has("a u64 and a i32 don't mix")
  expect compileErr("gpu fn f(a: u64, b: f32): u64 \{ return a * b }").has("a u64 and a f32 don't mix")
  expect compileErr("gpu fn f(a: u64): u64 \{ return a << 64 }").has("a u64 shifts by 0 to 63")
  expect compileErr("gpu fn f(a: u64): f32 \{ return sqrt(a) }").has("sqrt() takes floats (or i32s), not a u64")
  expect compileErr("type T = \{n: storage<atomic<u64>>}\ngpu compute(1) fn f(c: ComputeIn, t: T) \{ t.n.max(1) }").has("for the most of 64-bit values")
}

// Threads: gpuDispatch spreads the workgroups across the cores (threads: n; 1, one thread), each thread a range of them
// with workgroup memory of its own; the same bits as one thread, atomics but in the order they come
type Spread = {xs: storage<list<f32>>, out: storage<list<f32>>, words: storage<list<u32>>, hits: storage<list<atomic<u32>>>, next: storage<list<atomic<u32>>>, order: storage<list<u32>>, wide: storage<atomic<u64>>}
type SpreadTile = {part: workgroup<list<f32>, 64>}
gpu compute(64) fn spreadWork(c: ComputeIn, t: SpreadTile, io: Spread) {
  var x = io.xs[c.x]
  t.part[c.local] = x
  workgroupBarrier()
  var step: u32 = 32
  while step > 0 {
    if c.local < step { t.part[c.local] = t.part[c.local] + t.part[c.local + step] }
    workgroupBarrier()
    step = step / 2
  }
  io.out[c.x] = t.part[0] + subgroupAdd(x) + math.sin(x * 7)
  var k: u32 = x * 1000
  io.words[c.x] = (c.x * 2654435761) ^ k
  io.hits[c.x % 16].add(1)
  io.order[io.next[0].add(1)] = c.x
  var v: u64 = c.x
  io.wide.add((v << 32) + 4294967295)
}
gpu compute(64) fn spreadFail(c: ComputeIn, io: Spread) { io.out[c.x] = io.xs[c.x * 2] }

test "threads: workgroups spread across the cores, the same bits as one thread" {
  var n = 64 * 200
  var xs = f32s(n)
  for i in 0..n { xs[i] = math.fract(i * 0.618034) }
  var each = []
  for o in [{threads: 1}, {threads: 4}, {}, {lanes: 8, threads: 1}, {lanes: 8, threads: 3}] {
    var io = {xs: xs, out: f32s(n), words: u32s(n), hits: u32s(16), next: u32s(1), order: u32s(n), wide: u32s(2)}
    o.workgroups = 200
    o.groups = {Spread: io}
    gpuDispatch(spreadWork, o)
    each.push(io)
  }
  for k in 0..5 {
    var differ = 0
    var seen = u32s(n)
    for i in 0..n {
      if f32Bits(each[k].out[i]) != f32Bits(each[0].out[i]) || each[k].words[i] != each[0].words[i] { differ += 1 }
      seen[each[k].order[i]] += 1
    }
    var once = 0
    for i in 0..n { if seen[i] == 1 { once += 1 } }
    var hit = 0
    for h in 0..16 { if each[k].hits[h] == n / 16 { hit += 1 } }
    expect differ == 0 && once == n && hit == 16 && each[k].next[0] == n
    expect each[k].wide[0] == each[0].wide[0] && each[k].wide[1] == each[0].wide[1] && each[0].wide[1] > 0
  }
  // a storage resource that's a fut value (a list, not bytes): one thread, which alone may make values
  var listed = {xs: [], out: f32s(n), words: u32s(n), hits: u32s(16), next: u32s(1), order: u32s(n), wide: u32s(2)}
  for i in 0..n { listed.xs.push(xs[i]) }
  gpuDispatch(spreadWork, {workgroups: 200, groups: {Spread: listed}, threads: 4})
  var same = 0
  for i in 0..n { if f32Bits(listed.out[i]) == f32Bits(each[0].out[i]) { same += 1 } }
  expect same == n
  // an error on a thread: raised as one thread raises it, from the first range to fail
  var bad = {xs: xs, out: f32s(n), words: u32s(n), hits: u32s(16), next: u32s(1), order: u32s(n), wide: u32s(2)}
  var one = err(fn() { gpuDispatch(spreadFail, {workgroups: 200, groups: {Spread: bad}, threads: 1}) })
  var four = err(fn() { gpuDispatch(spreadFail, {workgroups: 200, groups: {Spread: bad}, threads: 4}) })
  expect one.has("index 12800 of a storage list of 12800") && four == one
  expect err(fn() { gpuDispatch(spreadWork, {workgroups: 1, groups: {Spread: bad}, threads: 0}) }).has("threads is a whole number from 1 to 256")
}

// Uniform and varying: a value is uniform when every invocation of a dispatch or draw has the same one (literals, gpu
// vars, consts, immediates, uniforms, read-only storage at a uniform place, and what is worked out from those), and
// varies when it comes from a stage's inputs, from what invocations set, or from control flow that varies. Barriers,
// subgroup operations and derivatives need uniform control flow; uniform<T> says a value is uniform, and the compiler
// checks it. A gang works a uniform value out once for all its lanes, the same bits as each lane working it out.
type UniIo = {xs: storage<list<f32>>, ks: storage<list<f32>>, out: storage<list<f32>>}
type UniPar = {scale: uniform<f32>, n: uniform<u32>}
gpu fn waves(x: f32, k: uniform<f32>, n: uniform<u32>): f32 {
  var acc = 0.0
  for i in 0..n { acc += math.sin(k * f32(i)) * x }  // (n uniform: every invocation loops as often)
  return acc
}
gpu compute(16) fn uniWork(c: ComputeIn, io: UniIo, p: UniPar) {
  var k: uniform<f32> = p.scale * 1.25 + io.ks[2]  // read-only storage at a uniform place
  var m = math.cos(k) * sqrt(k * k + 1.0)
  var x = io.xs[c.x]
  if x > 0.5 { x = x * m } else { x = waves(x, k, p.n) + m }
  io.out[c.x] = x + waves(m, k * 2, p.n + 1)
}

test "uniform and varying: what a gang works out once, the same bits; uniform<T> checked" {
  var n = 16 * 5
  var each = []
  for lanes in [1, 64, 5, 16] {
    var io = {xs: f32s(n), ks: [0.5, 1.5, 2.5, 3.5], out: f32s(n)}
    for i in 0..n { io.xs[i] = math.fract(i * 0.618034) }
    gpuDispatch(uniWork, {workgroups: 5, groups: {UniIo: io, UniPar: {scale: 0.75, n: 6}}, lanes: lanes})
    each.push(io.out)
  }
  for k in 1..4 {
    var differ = 0
    for i in 0..n { if f32Bits(each[k][i]) != f32Bits(each[0][i]) { differ += 1 } }
    expect differ == 0
  }
  expect each[0][3] != 0 && math.abs(waves(2, 0.5, 3) - 2 * (math.sin(0.5) + math.sin(1))) < 1e-5  // on the CPU, a plain parameter
  var bad = fn(src) { return compileErr("import \"std/math\" as math\n" + src) }
  // a uniform<T> parameter given a varying value; a uniform var set from one, or under control flow that varies
  var e = bad("gpu fn g(x: f32, k: uniform<f32>): f32 \{ return x * k }\ngpu compute(64) fn f(c: ComputeIn) \{ var y = g(1, c.x) }")
  expect e.has("g's k is uniform<f32>, the same for every invocation, but c.x varies across invocations: it comes from c.x [gpu-uniformity]") && e.has(":3:")
  expect bad("gpu compute(64) fn f(c: ComputeIn) \{ var k: uniform<u32> = c.local * 2 }").has("k is uniform<u32>, the same for every invocation, but c.local * 2 varies")
  expect bad("gpu compute(64) fn f(c: ComputeIn) \{ var k: uniform<u32> = 0\n  if c.x > 2 \{ k = 1 } }").has("k is uniform<u32>, the same for every invocation, but it's under the if at line 3")
  expect bad("gpu compute(64) fn f(c: ComputeIn) \{ var k: uniform<list<f32>> = [1] }").has("uniform<T> holds a number")
  expect bad("gpu compute(64) fn f(c: uniform<ComputeIn>) \{ }").has("uniform<T> is a gpu fn's parameter, which its callers give")
  expect bad("type G = \{a: uniform<f32>}\ngpu fn f(g: uniform<G>) \{ }").has("a group is a parameter as it is")
  // barriers and subgroup operations where control flow varies, here or in a fn called there; a varying loop's break
  expect bad("gpu fn meet() \{ workgroupBarrier() }\ngpu compute(64) fn f(c: ComputeIn) \{\n  if c.local == 0 \{ meet() } }").has("this call of meet() reaches workgroupBarrier(), which runs only in uniform control flow")
  expect bad("gpu compute(64) fn f(c: ComputeIn) \{\n  for i in 0..4 \{ if c.x > i \{ break }\n    workgroupBarrier() } }").has("workgroupBarrier(), which runs only in uniform control flow")
  expect bad("gpu compute(64) fn f(c: ComputeIn) \{\n  if c.x > 3 \{ return }\n  var s = subgroupAdd(1) }").has("subgroupAdd(), which runs only in uniform control flow")
  expect bad("type W = \{t: workgroup<u32>}\ngpu compute(64) fn f(c: ComputeIn, w: W) \{\n  if w.t > 3 \{ workgroupBarrier() } }").has("it reads w.t, which invocations set")
  // uniform: no error
  expect bad("type U = \{n: uniform<u32>}\ngpu compute(64) fn f(c: ComputeIn, u: U) \{\n  if u.n > 3 \{ workgroupBarrier() }\n  for i in 0..u.n \{ workgroupBarrier() } }\nprint(1)") == ""
}

// Compiled compute: divergent control flow, calls, swizzles and storage reads and writes give the same bits
// and bounds errors as executing one invocation at a time.
type VecIo = {xs: storage<list<f32>>, ps: storage<list<vec4f>>, out: storage<list<f32>>, words: storage<list<u32>>, back: storage<list<vec4f>>}
type VecPar = {scale: uniform<f32>, n: uniform<u32>}
gpu fn bump(x: f32, k: u32): f32 {
  var s = 0.0
  for j in 0..16 {
    if j % 3 == 2 { continue }
    s += x * j
    if s > f32(k) { return j }
  }
  return -s
}
gpu fn bits(n: u32): u32 {
  var h: u32 = n
  var steps: u32 = 0
  while h != 1 && steps < 100 {
    h = (h & 1) == 0 ? h >> 1 : 3 * h + 1
    steps += 1
  }
  return steps
}
gpu fn guarded(io: VecIo, k: u32): f32 {
  if k >= 100 { return -1 }
  return io.xs[k]
}
gpu compute(16) fn vecWork(c: ComputeIn, io: VecIo, p: VecPar) {
  var i = c.x
  if i >= p.n { return }
  var x = io.xs[i]
  var q = io.ps[i % 5]
  var v = q.xyz * x
  v[i % 3] = v.y + 1
  v.z = -v.z
  var ii: i32 = i
  var t = (ii - 20) * 3 % 7
  var u: u32 = x * 1000
  var w = (u << 3) ^ (u >> 2) | countOneBits(u)
  var r = 0.0
  match i % 4 { 0 { r = v.x } 1 { r = math.sin(x * 9) } 2 { r = math.pow(x, 1.5) + math.min(v.y, v.z) } else { r = math.smoothstep(0.1, 0.9, x) } }
  var nb = i + 1 < p.n && io.xs[i + 1] > 0.5 ? io.xs[i + 1] : (x < 0.3 || i % 7 == 0 ? q.w : io.xs[i / 2])
  var e = 0.0
  if x > 0.7 { e = bump(x, 5) } else if x > 0.3 { e = bump(x * 2, 3) + p.scale } else { e = sqrt(x) / 3 }
  e += guarded(io, i * 2) * 3 + guarded(io, i + 1)
  io.out[i] = r + nb + e + f32(t) + v.x * p.scale + floor(x * 7) + f32(u) / 7
  var tt: u32 = t + 10
  io.words[i] = w + bits(i + 1) * 65536 + tt
  io.back[i] = vec4f(v, r)
}
gpu compute(16) fn vecFail(c: ComputeIn, io: VecIo) {
  var i = c.x
  var y = io.xs[i] > 0.5 ? io.xs[i * 3] : 0.0
  io.out[i] = y
}
test "compiled compute agrees with single invocations across lane and thread counts" {
  var n = 16 * 9 + 0
  var each = []
  for lanes in [1, 64, 5, 16, 63] {  // (63: on 4 threads)
    var io = {xs: f32s(n), ps: [], out: f32s(n), words: u32s(n), back: []}
    for i in 0..n { io.xs[i] = math.fract(i * 0.618034) io.back.push(vec4f(0)) }
    for i in 0..5 { io.ps.push(vec4f(i, 1 - i * 0.5, 0.25 * i, i * i)) }
    gpuDispatch(vecWork, {workgroups: 9, groups: {VecIo: io, VecPar: {scale: 0.75, n: n - 3}}, lanes: lanes, threads: lanes == 63 ? 4 : 1})
    each.push(io)
  }
  for k in 1..5 {
    var differ = 0
    for i in 0..n {
      if f32Bits(each[k].out[i]) != f32Bits(each[0].out[i]) || each[k].words[i] != each[0].words[i] { differ += 1 }
      for j in 0..4 { if f32Bits(each[k].back[i][j]) != f32Bits(each[0].back[i][j]) { differ += 1 } }
    }
    expect differ == 0
  }
  var one = err(fn() { gpuDispatch(vecFail, {workgroups: 9, groups: {VecIo: each[0]}, lanes: 1}) })
  var gang = err(fn() { gpuDispatch(vecFail, {workgroups: 9, groups: {VecIo: each[0]}, lanes: 64}) })
  expect one == gang && one.has("index")
}

// What may cost: wgsl(f).notes (fut check's warnings and notes, and the language server's), each {line, code, message, severity}
type CostIo = {xs: storage<list<f32>>, out: storage<list<f32>>, hits: storage<list<atomic<u32>>>, big: storage<list<u64>>}
gpu var COSTS = [0.5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5, 10.5, 11.5, 12.5, 13.5, 14.5, 15.5, 16.5, 17.5, 18.5, 19.5, 20.5, 21.5, 22.5, 23.5, 24.5, 25.5, 26.5, 27.5, 28.5, 29.5, 30.5, 31.5]
gpu var CORNERS = [1.0, 2.0, 3.0, 4.0]  // (a few values: no gather to speak of)
gpu fn lumpy(x: f32): f32 {
  var a = x
  for i in 0..4 { a = math.sin(a) * 1.5 + math.cos(a * 2.0) - sqrt(math.abs(a) + 1.0) }
  return a
}
gpu compute(64) fn costly(c: ComputeIn, io: CostIo) {
  var t = COSTS[c.x % 32]
  var r = 0.0
  if io.xs[c.x] > 0.5 { r = lumpy(t) + lumpy(t + 1) } else { r = lumpy(t * 2) - lumpy(t - 1) }
  var n: u32 = 0
  while n < c.x % 7 { n += 1 }
  io.out[c.x] = r + f32(n)
  io.hits[0].add(1)
  io.big[c.x] = io.big[c.x] / 3
}
gpu compute(128) fn together(c: ComputeIn, io: CostIo) {
  workgroupBarrier()
  io.out[c.x] = subgroupAdd(io.xs[c.x])
}
gpu compute(64) fn elected(c: ComputeIn, io: CostIo) {
  var r = 0.0
  if c.x < 1000 { r = lumpy(1) + lumpy(2) } else { r = lumpy(3) - lumpy(4) }  // both sides heavy: a warning
  if subgroupElect() { io.hits[0].add(1) }  // once a subgroup: no contention
  for i in 0..4 { r += COSTS[i] + CORNERS[c.x % 4] }  // a uniform index, a small table: no gather
  io.out[c.x] = r
}

test "what may cost: gathers, divergence, contention, 64-bit division, serial workgroups, emulated subgroups" {
  var said = fn(f) {
    var s = []
    for n in wgsl(f).notes { s.push("{n.code} {n.severity}") }
    return s
  }
  expect "{said(costly)}" == "{["gpu-gather warning", "gpu-divergence warning", "gpu-divergence warning", "gpu-contention warning", "gpu-wide warning"]}"
  var notes = wgsl(costly).notes
  var lines = []
  for n in notes { lines.push(n.line - notes[0].line) }
  expect "{lines}" == "[0, 2, 4, 6, 7]" && notes[0].file.has("gpu_fns.fut")
  expect notes[0].message.has("reading COSTS[c.x % 32] is a gather: the index varies across invocations (it comes from c.x)")
  expect notes[1].message.has("the if's condition varies across invocations") && notes[2].message.has("this loop runs a different number of times in each invocation")
  expect notes[3].message.has("every invocation sets io.hits[0], one place") && notes[3].message.has("io.hits[0].add() under subgroupElect()")
  expect notes[4].message.has("a u64 / is a loop of 64 steps")
  expect "{said(together)}" == "{["gpu-serial note", "gpu-emulated note"]}" && "{said(elected)}" == "{["gpu-divergence warning", "gpu-emulated note"]}"
  expect wgsl(uniWork).notes.len() == 0 && wgsl(rotate).notes.len() == 1
}

gpu fn orderedDot(a: vec3f, b: vec3f): f32 { return a.dot(b) }
test "vector products round in the same order on the CPU and in GPU functions" {
  var a = vec3f(16777216, 1, -16777216)
  var b = vec3f(1)
  expect f32Bits(a.dot(b)) == f32Bits(orderedDot(a, b))
  expect a.dot(b) == 0
}

gpu fn discardRight(x: f32) { if x > 1.5 { discard } }
gpu fn standaloneCut(x: f32): vec2f { discardRight(x) return vec2f(x) }
gpu fragment fn cutFs(f: FragmentIn): vec4f {
  discardRight(f.coord.x)
  return f.coord
}
gpu fragment fn tintFs(f: FragmentIn, s: Shade): vec4f { return f.coord * s.tint }
gpu fragment fn effectFs(f: FragmentIn, hits: Hits): vec4f {
  var dx = math.dpdx(f.coord.x)
  var index = u32(f.coord.x) + 8 * u32(f.coord.y)
  hits.hits[index] += 1
  if f.coord.x > 1 { discard }
  hits.hits[64] += 1
  return vec4f(dx, 0, 0, 1)
}
test "compiled fragment stores run once and mute helper pixels after discard" {
  var coords = [{coord: vec4f(0.5, 0.5, 0, 1), front: true}, {coord: vec4f(1.5, 0.5, 0, 1), front: true},
                {coord: vec4f(0.5, 1.5, 0, 1), front: true}, {coord: vec4f(1.5, 1.5, 0, 1), front: true}]
  var side = {hits: u32s(65)}
  var results = gpuQuad(effectFs, [[coords[0], side], [coords[1], side], [coords[2], side], [coords[3], side]])
  expect results == [vec4f(1, 0, 0, 1), nil, vec4f(1, 0, 0, 1), nil]
  expect side.hits[0] == 1 && side.hits[1] == 1 && side.hits[8] == 1 && side.hits[9] == 1 && side.hits[64] == 2
  var draws = fn(lanes, values) {
    return gpuDraw({vertex: spotVs, fragment: effectFs, count: 6, width: 8, height: 8, groups: {Hits: {hits: values}}, lanes: lanes})
  }
  var a = u32s(65)
  var b = u32s(65)
  expect draws(16, a).colors[0].levels[0] == draws(1, b).colors[0].levels[0] && a == b
  var total = 0
  for h in a { total += h }
  expect total == 16 && a[64] == 0
}

test "a pure fragment quad keeps its four input and result records in order" {
  var a = {coord: vec4f(1, 2, 0, 1), front: true}
  var b = {coord: vec4f(2, 2, 0, 1), front: true}
  var c = {coord: vec4f(1, 3, 0, 1), front: true}
  var d = {coord: vec4f(2, 3, 0, 1), front: true}
  var r = gpuQuad(twoFs, [[a], [b], [c], [d]])
  expect r[0].color == a.coord && r[1].color == b.coord && r[2].color == c.coord && r[3].color == d.coord
  expect r[3].glow == vec4f(1) && r[3].depth == 0.5
  expect gpuQuad(cutFs, [[a], [b], [c], [d]]) == [a.coord, nil, c.coord, nil]
  expect cutFs(a) == a.coord && cutFs(b) == nil
  expect standaloneCut(1) == vec2f(1)
  expect err(fn() { standaloneCut(2) }).has("result of standaloneCut() must be vec2f, got nil")
  var aTint = {tint: vec4f(2)}
  var bTint = {tint: gpuPack(tintFs, "Shade.tint", vec4f(3))}
  expect tintFs(a, aTint) == a.coord * 2
  expect gpuQuad(tintFs, [[a, aTint], [b, bTint], [c, bTint], [d, aTint]]) == [a.coord * 2, b.coord * 3, c.coord * 3, d.coord * 2]
}

type CpuBuffers = {input: storage<list<f32>>, output: storage<list<f32>>, weight: uniform<f32>}
gpu compute(8) fn cpuScale(id: ComputeIn, io: CpuBuffers) {
  if id.x < io.output.len() { io.output[id.x] = io.input[id.x] * io.weight + 0.125 }
}

test "CPU buffer dispatch agrees with scalar dispatch and handles a padded workgroup" {
  var src = f32s(24)
  for i in 0..24 { src[i] = i / 8 }
  var a = f32s(24)
  var b = f32s(24)
  gpuDispatch(cpuScale, {workgroups: 3, groups: {CpuBuffers: {input: src, output: a, weight: 1.25}}, threads: 1})
  gpuDispatch(cpuScale, {workgroups: 3, groups: {CpuBuffers: {input: src, output: b, weight: 1.25}}, threads: 1, lanes: 1})
  expect a == b && a[23] == 3.71875
  var parallel = f32s(24)
  gpuDispatch(cpuScale, {workgroups: 3, groups: {CpuBuffers: {input: src, output: parallel, weight: 1.25}}, threads: 3})
  expect parallel == a
  var tail = f32s(13)
  gpuDispatch(cpuScale, {workgroups: 3, groups: {CpuBuffers: {input: src, output: tail, weight: f32s([1.25])}}, threads: 3})
  expect tail == a.slice(0, 13)
  var packedOut = u8s(13 * 4)
  var packedWeight = gpuPack(cpuScale, "CpuBuffers.weight", 1.25)
  gpuDispatch(cpuScale, {workgroups: 2, groups: {CpuBuffers: {input: src.as(u8s), output: packedOut, weight: packedWeight}}, threads: 2})
  expect packedOut.as(f32s) == tail
  var shared = f32s([0, 1, 2, 3, 4, 5, 6, 7, 8])
  var aliasIn = shared.as(f32s, 0, 8)
  var aliasOut = shared.as(f32s, 4, 8)
  gpuDispatch(cpuScale, {workgroups: 1, groups: {CpuBuffers: {input: aliasIn, output: aliasOut, weight: 1.25}}, threads: 1})
  expect aliasOut[0] == 0.125 && aliasOut[7] == 8.875
  shared = f32s([0, 1, 2, 3, 4, 5, 6, 7, 8])
  aliasIn = shared.as(f32s, 0, 8)
  aliasOut = shared.as(f32s, 4, 8)
  gpuDispatch(cpuScale, {workgroups: 1, groups: {CpuBuffers: {input: aliasIn, output: aliasOut, weight: 1.25}}, threads: 1, lanes: 4})
  expect aliasOut[3] == 3.875 && aliasOut[4] == 4.96875 && aliasOut[7] == 8.875
}

type CpuInPlace = {a: storage<list<u32>>, b: storage<list<u32>>}
gpu compute(4) fn cpuInPlace(id: ComputeIn, io: CpuInPlace) {
  io.a[id.x] = io.a[id.x] + 10
  io.b[id.x] = io.b[id.x] * 2
}
test "compiled workers can use aliased views of the same elements" {
  var a = u32s([0, 1, 2, 3, 4, 5, 6, 7])
  var b = a.as(u8s)
  gpuDispatch(cpuInPlace, {workgroups: 2, groups: {CpuInPlace: {a: a, b: b}}, threads: 2})
  expect a == u32s([20, 22, 24, 26, 28, 30, 32, 34])
}

type IntegerBuffers = {unsigned: storage<list<u32>>, signed: storage<list<i32>>}
gpu compute(8) fn cpuWrap(id: ComputeIn, io: IntegerBuffers) {
  if id.x < io.unsigned.len() {
    io.unsigned[id.x] = io.unsigned[id.x] + 1 + id.local
    io.signed[id.x] = io.signed[id.x] - 1
  }
}
test "CPU dispatch stores wrapping integers in their own buffer formats" {
  var a = {unsigned: u32s([4294967295, 42, 0]), signed: i32s([-2147483648, -1, 0])}
  gpuDispatch(cpuWrap, {workgroups: 1, groups: {IntegerBuffers: a}, threads: 1})
  expect a.unsigned == u32s([0, 44, 3])
  expect a.signed == i32s([2147483647, -2, -1])
  var b = {unsigned: u32s(22), signed: i32s(22)}
  gpuDispatch(cpuWrap, {workgroups: 3, groups: {IntegerBuffers: b}, threads: 3})
  for i in 0..22 { expect b.unsigned[i] == 1 + i % 8 && b.signed[i] == -1 }
}

type CpuAggregates = {vectors: storage<list<vec3f>>, matrices: storage<list<mat3x3f>>}
gpu compute(8) fn cpuAggregates(id: ComputeIn, io: CpuAggregates) {
  if id.x < io.vectors.len() {
    io.vectors[id.x] = io.vectors[id.x].zyx + vec3f(10)
    io.matrices[id.x] = io.matrices[id.x] * 2
  }
}
test "CPU dispatch keeps WGSL padding in vector and matrix storage" {
  var values = f32s([1, 2, 3, 99, 4, 5, 6, 98, 7, 8, 9, 97, 96, 95])
  var matrices = f32s(48)
  for i in 0..48 { matrices[i] = i + 1 }
  var a = {vectors: values, matrices: matrices}
  var b = {vectors: values.slice(0, 14), matrices: matrices.slice(0, 48)}
  gpuDispatch(cpuAggregates, {workgroups: 3, groups: {CpuAggregates: a}, threads: 3})
  gpuDispatch(cpuAggregates, {workgroups: 3, groups: {CpuAggregates: b}, threads: 1, lanes: 1})
  expect a.vectors == b.vectors && a.matrices == b.matrices
  expect a.vectors == f32s([13, 12, 11, 99, 16, 15, 14, 98, 19, 18, 17, 97, 96, 95])
  for i in 0..48 { expect a.matrices[i] == (i + 1) * (i < 36 && i % 4 != 3 ? 2 : 1) }
}

type CpuLanes = {output: storage<list<u32>>, bias: uniform<u32>}
gpu compute(10) fn cpuLanes(id: ComputeIn, lane: SubgroupIn, io: CpuLanes) {
  var first = subgroupElect()
  var bias = subgroupBroadcastFirst(io.bias)
  workgroupBarrier()
  io.output[id.x] = lane.id + lane.size * 32 + bias + (first ? 1024 : 0)
  storageBarrier()
}
test "independent CPU lanes retain workgroup and subgroup boundaries" {
  var a = u32s(20)
  var b = u32s(20)
  gpuDispatch(cpuLanes, {workgroups: 2, groups: {CpuLanes: {output: a, bias: 32}}, subgroupSize: 4, threads: 2})
  gpuDispatch(cpuLanes, {workgroups: 2, groups: {CpuLanes: {output: b, bias: 32}}, subgroupSize: 4, threads: 1, lanes: 1})
  expect a == b && a[0] == 1184 && a[1] == 161 && a[9] == 161 && a[10] == 1184
}

type CpuMeetings = {values: storage<list<u32>>, output: storage<list<u32>>}
gpu fn cpuSoloSubgroup(x: vec2f, delta: u32): vec2f {
  workgroupBarrier()
  var first = subgroupElect()
  var all = subgroupAll(x.x == 4)
  var shuffled = subgroupShuffleDown(x, delta)
  var exclusive = subgroupExclusiveMul(x)
  return first && all ? shuffled + exclusive : vec2f(0)
}
gpu compute(6) fn cpuMeetings(id: ComputeIn, io: CpuMeetings) {
  var initial = io.values[id.x] + 1
  io.values[id.x] = initial
  var sum = subgroupAdd(initial)
  io.values[id.x] = io.values[id.x] + sum
  storageBarrier()
  var next = io.values[id.x]
  var scan = subgroupExclusiveAdd(next)
  var fromNext = subgroupShuffleDown(next, 1)
  var any = subgroupAny(next > 10)
  io.output[id.x] = scan + fromNext + (any ? 100 : 0)
}
test "compiled subgroup meetings replay reads and apply each write once" {
  expect cpuSoloSubgroup(vec2f(4, 5), 0) == vec2f(5, 6)
  expect cpuSoloSubgroup(vec2f(4, 5), 1) == vec2f(1, 1)
  var input = [1, 2, 3, 4, 0, 1, 1, 2, 3, 4, 0, 1]
  var a = {values: u32s(input), output: u32s(12)}
  var b = {values: u32s(input), output: u32s(12)}
  gpuDispatch(cpuMeetings, {workgroups: 2, groups: {CpuMeetings: a}, subgroupSize: 4})
  gpuDispatch(cpuMeetings, {workgroups: 2, groups: {CpuMeetings: b}, subgroupSize: 4, lanes: 1, threads: 1})
  expect a.values == b.values && a.output == b.output
  expect a.values == u32s([16, 17, 18, 19, 4, 5, 16, 17, 18, 19, 4, 5])
  expect a.output == u32s([117, 134, 152, 151, 5, 4, 117, 134, 152, 151, 5, 4])
  var c = {values: u32s(input), output: u32s(12)}
  gpuDispatch(cpuMeetings, {workgroups: 2, groups: {CpuMeetings: c}, subgroupSize: 4, threads: 2})
  expect c.values == b.values && c.output == b.output
  c = {values: input, output: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]}
  gpuDispatch(cpuMeetings, {workgroups: 2, groups: {CpuMeetings: c}, subgroupSize: 4})
  expect c.values == [16, 17, 18, 19, 4, 5, 16, 17, 18, 19, 4, 5]
  expect c.output == [117, 134, 152, 151, 5, 4, 117, 134, 152, 151, 5, 4]
}

type CpuTile = {values: workgroup<list<u32>, 4>, total: workgroup<atomic<u32>>}
type CpuTileOutput = {values: storage<list<u32>>}
gpu compute(4) fn cpuTile(id: ComputeIn, tile: CpuTile, out: CpuTileOutput) {
  tile.values[id.local] = id.x + 1
  tile.total.add(id.x + 1)
  workgroupBarrier()
  out.values[id.x] = tile.values[(id.local + 1) % 4] + tile.total.load()
}
gpu compute(4) fn cpuTileBounds(id: ComputeIn, tile: CpuTile, out: CpuTileOutput) {
  if id.x < 5 {
    out.values[id.x] = 7
    tile.values[id.x] = 9
  }
}
test "compiled workgroup memory resets shared lists and atomics for each workgroup" {
  var a = {values: u32s(12)}
  var b = {values: u32s(12)}
  gpuDispatch(cpuTile, {workgroups: 3, groups: {CpuTileOutput: a}, threads: 2})
  gpuDispatch(cpuTile, {workgroups: 3, groups: {CpuTileOutput: b}, threads: 1, lanes: 1})
  expect a.values == b.values && a.values == u32s([12, 13, 14, 11, 32, 33, 34, 31, 52, 53, 54, 51])
  a.values = u32s(12)
  expect err(fn() {
    gpuDispatch(cpuTileBounds, {workgroups: 3, groups: {CpuTileOutput: a}, threads: 1})
  }).has("index 4 of a storage list of 4")
  expect a.values == u32s([7, 7, 7, 7, 7, 0, 0, 0, 0, 0, 0, 0])
}

type CpuAtomics = {unsigned: storage<list<atomic<u32>>>, signed: storage<list<atomic<i32>>>, old: storage<list<u32>>}
gpu compute(4) fn cpuAtomics(id: ComputeIn, io: CpuAtomics) {
  var before = io.unsigned[id.x].add(1)
  var result = io.unsigned[id.x].compareExchange(42, 99)
  io.old[id.x] = result.exchanged ? result.old : before
  io.signed[id.x].min(-7)
  io.signed[id.x].max(-9)
}
test "compiled CPU atomics retain wrapping, signed comparison and exchange results" {
  var resources = fn() {
    return {unsigned: u32s([4294967295, 41, 4, 6, 1, 2, 3, 4]), signed: i32s([-2147483648, -8, 0, 1, 2, 3, 4, 5]), old: u32s(8)}
  }
  var a = resources()
  var b = resources()
  gpuDispatch(cpuAtomics, {workgroups: 2, groups: {CpuAtomics: a}, threads: 2})
  gpuDispatch(cpuAtomics, {workgroups: 2, groups: {CpuAtomics: b}, threads: 1, lanes: 1})
  expect a.unsigned == b.unsigned && a.signed == b.signed && a.old == b.old
  expect a.unsigned == u32s([0, 99, 5, 7, 2, 3, 4, 5])
  expect a.signed == i32s([-9, -8, -7, -7, -7, -7, -7, -7])
  expect a.old == u32s([4294967295, 42, 4, 6, 1, 2, 3, 4])
}

type CpuIndexed = {at: storage<list<u32>>, counts: storage<list<atomic<u32>>>, total: storage<atomic<i32>>, out: storage<list<u32>>}
gpu fn cpuIncrement(io: CpuIndexed, index: u32): u32 {
  var old = io.counts[index].add(1)
  io.total.sub(1)
  return old
}
gpu compute(4) fn cpuIndexed(id: ComputeIn, io: CpuIndexed) {
  var index = io.at[id.x]
  var old = io.counts[index].add(1)
  io.total.sub(1)
  io.out[id.x] = old
}
test "compiled serial dispatch checks scattered atomic indices in source order" {
  var args = fn(indices) { return {at: u32s(indices), counts: u32s(2), total: i32s([0]), out: u32s(8)} }
  var a = args([1, 0, 1, 0, 0, 1, 1, 0])
  var b = args([1, 0, 1, 0, 0, 1, 1, 0])
  gpuDispatch(cpuIndexed, {workgroups: 2, groups: {CpuIndexed: a}, threads: 1})
  gpuDispatch(cpuIndexed, {workgroups: 2, groups: {CpuIndexed: b}, threads: 1, lanes: 1})
  expect a.out == b.out && a.counts == b.counts && a.total == b.total
  expect a.out == u32s([0, 0, 1, 1, 2, 2, 3, 3]) && a.counts == u32s([4, 4]) && a.total[0] == -8
  a = args([1, 0, 1, 0, 2, 0, 0, 0])
  expect err(fn() {
    gpuDispatch(cpuIndexed, {workgroups: 2, groups: {CpuIndexed: a}, lanes: 4})
  }).has("index 2 of a storage list of 2")
  expect a.counts == u32s([2, 2]) && a.total[0] == -4
  a = args([1, 0, 1, 0, 0, 1, 1, 0])
  a.at = [1, 0, 1, 0, 0, 1, 1, 0]
  gpuDispatch(cpuIndexed, {workgroups: 2, groups: {CpuIndexed: a}})
  expect a.out == b.out && a.counts == b.counts && a.total == b.total
  a = args([1, 0, 1, 0, 0, 1, 1, 0])
  a.at = [1, 0, 1, 0, "bad", 1, 1, 0]
  expect err(fn() {
    gpuDispatch(cpuIndexed, {workgroups: 2, groups: {CpuIndexed: a}, lanes: 4})
  }).has("CpuIndexed.at[i] is a u32")
  expect a.counts == u32s([2, 2]) && a.total[0] == -4
  a = {at: [1, 0, 1, 0, 0, 1, 1, 0], counts: [0, 0], total: 0, out: [0, 0, 0, 0, 0, 0, 0, 0]}
  gpuDispatch(cpuIndexed, {workgroups: 2, groups: {CpuIndexed: a}})
  expect a.counts == [4, 4] && a.total == -8 && a.out == [0, 0, 1, 1, 2, 2, 3, 3]
  expect cpuIncrement(a, 1) == 4 && a.counts == [4, 5] && a.total == -9
  expect err(fn() { cpuIncrement(a, 2) }).has("index 2 of a storage list of 2")
  expect a.counts == [4, 5] && a.total == -9
}

type CpuGridInput = {bias: u32, base: u32}
gpu compute(2, 2, 2) fn cpuGrid(id: ComputeIn, io: CpuTileOutput, scale: const<u32>, add: immediate<CpuGridInput>) {
  var index = id.x + 4 * id.y + 16 * id.z
  io.values[index] = scale * index + id.local * add.bias + add.base
}
test "compiled dispatch derives 3D invocation IDs and takes consts and immediates" {
  var a = {values: u32s(64)}
  var b = {values: u32s(64)}
  gpuDispatch(cpuGrid, {workgroups: [2, 2, 2], groups: {CpuTileOutput: a}, consts: {scale: 10}, immediates: {bias: 2, base: 1}})
  gpuDispatch(cpuGrid, {workgroups: [2, 2, 2], groups: {CpuTileOutput: b}, consts: {scale: 10}, immediates: {bias: 2, base: 1}, lanes: 1})
  expect a.values == b.values
  expect a.values[0] == 1 && a.values[2] == 21 && a.values[16] == 169 && a.values[63] == 645
}

type CpuImageResults = {ids: storage<list<u32>>, colors: storage<list<vec4f>>}
gpu compute(4) fn cpuTextureDispatch(id: ComputeIn, image: IdTex, shelf: Shelf, result: CpuImageResults) {
  result.ids[id.x] = result.ids[id.x] + image.t.load(id.x, 0, 0)
  result.colors[id.x] = shelf.books[id.x].sampleLevel(shelf.nearest, vec2f(0.5), 0)
}
test "compiled texture dispatch shares image codecs and source-located bounds errors" {
  var image = {t: {width: 4, height: 1, format: "r32uint", levels: [u32s([7, 8, 9, 4294967295])]}}
  var shelf = {books: [{width: 1, height: 1, format: "rgba8unorm", levels: [u8s([255, 0, 0, 255])]}], nearest: {}}
  var a = {ids: u32s(4), colors: f32s(16)}
  var b = {ids: u32s(4), colors: f32s(16)}
  gpuDispatch(cpuTextureDispatch, {workgroups: 1, groups: {IdTex: image, Shelf: shelf, CpuImageResults: a}})
  gpuDispatch(cpuTextureDispatch, {workgroups: 1, groups: {IdTex: image, Shelf: shelf, CpuImageResults: b}, lanes: 1})
  expect a.ids == b.ids && a.colors == b.colors && a.ids[3] == 4294967295
  expect a.colors == f32s([1, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1])
  image.t.width = 2
  a.ids = u32s(4)
  expect err(fn() {
    gpuDispatch(cpuTextureDispatch, {workgroups: 1, groups: {IdTex: image, Shelf: shelf, CpuImageResults: a}, lanes: 2})
  }).has("texel (2, 0) of a texture whose level is smaller")
  expect a.ids == u32s([7, 8, 0, 0])
}

gpu compute(4) fn cpuTextureOverlap(id: ComputeIn, image: IdTex, output: CpuTileOutput) {
  output.values[id.x] = image.t.load(id.x, 0, 0) + 10
}
type CpuChanged = {value: storage<u32>}
type CpuObserved = {value: uniform<u32>}
gpu fn cpuObserveWrite(changed: CpuChanged, observed: CpuObserved): u32 {
  changed.value = changed.value + 1
  return observed.value
}
gpu fn cpuObservePixel(image: IdTex, output: CpuTileOutput): u32 {
  output.values[0] = 42
  return image.t.load(0, 0, 0)
}
test "direct shader calls read uniforms and textures after aliased writes" {
  var direct = {value: 10}
  expect cpuObserveWrite(direct, direct) == 11 && direct.value == 11
  var packed = u32s([20])
  expect cpuObserveWrite({value: packed}, {value: packed.as(u8s)}) == 21 && packed[0] == 21
  var image = {t: {width: 1, height: 1, format: "r32uint", levels: [packed]}}
  expect cpuObservePixel(image, {values: packed}) == 42 && packed[0] == 42
}
test "a texture alias reads each batch before overlapping writes" {
  var pixels = u32s([1, 2, 3, 4, 5])
  var image = {t: {width: 4, height: 1, format: "r32uint", levels: [pixels.as(u8s, 0, 16)]}}
  var output = {values: pixels.as(u32s, 4, 4)}
  gpuDispatch(cpuTextureOverlap, {workgroups: 1, groups: {IdTex: image, CpuTileOutput: output}})
  expect pixels == u32s([1, 11, 12, 13, 14])
}

gpu var CpuLookup = [
  [0.25, 1.25, 2.25, 3.25, 4.25, 5.25, 6.25, 7.25, 8.25],
  [10.25, 11.25, 12.25, 13.25, 14.25, 15.25, 16.25, 17.25, 18.25],
  [20.25, 21.25, 22.25, 23.25, 24.25, 25.25, 26.25, 27.25, 28.25],
  [30.25, 31.25, 32.25, 33.25, 34.25, 35.25, 36.25, 37.25, 38.25]
]
gpu fn cpuLookup(row: u32, column: u32): f32 { return CpuLookup[row][column] }
gpu compute(4) fn cpuLookupDispatch(id: ComputeIn, output: CpuTileOutput) {
  output.values[id.x] = u32(cpuLookup(id.x, 8))
}
test "compiled constant tables keep their dimensions and literal precision" {
  expect cpuLookup(0, 5) == 5.25 && cpuLookup(3, 8) == 38.25
  expect err(fn() { cpuLookup(3, 9) }).has("index 9 of a list of 9")
  var output = {values: u32s(4)}
  gpuDispatch(cpuLookupDispatch, {workgroups: 1, groups: {CpuTileOutput: output}})
  expect output.values == u32s([8, 18, 28, 38])
}

type CpuBitBuffers = {from: storage<list<f32>>, to: storage<list<f32>>, bits: storage<list<u32>>}
gpu compute(4) fn cpuCopyBits(id: ComputeIn, buffers: CpuBitBuffers) {
  buffers.bits[id.x] = f32Bits(buffers.from[id.x])
  buffers.to[id.x] = f32FromBits(buffers.bits[id.x])
}
test "compiled dispatch bitcasts packed f32 values without changing NaN payloads" {
  var from = u32s([0x7fa12345, 0xffc12345, 0x80000000, 0x40000000])
  var a = {from: from.as(f32s), to: f32s(4), bits: u32s(4)}
  var b = {from: from.as(f32s), to: f32s(4), bits: u32s(4)}
  gpuDispatch(cpuCopyBits, {workgroups: 1, groups: {CpuBitBuffers: a}})
  gpuDispatch(cpuCopyBits, {workgroups: 1, groups: {CpuBitBuffers: b}, lanes: 1})
  expect a.bits == b.bits && a.bits == from
  expect a.to.as(u32s) == b.to.as(u32s) && a.to.as(u32s) == from
}

gpu compute(4) fn cpuSelectBits(id: ComputeIn, buffers: CpuBitBuffers) {
  buffers.bits[id.x] = f32Bits(id.x < 2 ? -buffers.from[id.x] : buffers.from[id.x])
  buffers.to[id.x] = id.x < 2 ? f32FromBits(buffers.bits[id.x]) : -buffers.from[id.x]
}
test "compiled selection and negation retain signaling NaN payloads" {
  var words = u32s([0x7fa12345, 0xffc12345, 0x80000000, 0x40000000])
  var compiled = {from: words.as(f32s), to: f32s(4), bits: u32s(4)}
  var scalar = {from: words.as(f32s), to: f32s(4), bits: u32s(4)}
  gpuDispatch(cpuSelectBits, {workgroups: 1, groups: {CpuBitBuffers: compiled}})
  gpuDispatch(cpuSelectBits, {workgroups: 1, groups: {CpuBitBuffers: scalar}, lanes: 1})
  expect compiled.bits == scalar.bits && compiled.bits == u32s([0xffa12345, 0x7fc12345, 0x80000000, 0x40000000])
  expect compiled.to.as(u32s) == scalar.to.as(u32s) && compiled.to.as(u32s) == u32s([0xffa12345, 0x7fc12345, 0, 0xc0000000])
}

gpu compute(4) fn cpuGatherBits(id: ComputeIn, buffers: CpuBitBuffers) {
  buffers.bits[id.x] = f32Bits(buffers.from[3 - id.x])
  buffers.to[id.x] = f32FromBits(buffers.bits[id.x])
}
gpu fn cpuReadBits(buffers: CpuBitBuffers, index: u32): u32 {
  return f32Bits(buffers.to[index])
}
test "serial gathers and direct calls bitcast packed and ordinary f32 storage" {
  var from = u32s([0x7fa12345, 0xffc12345, 0x80000000, 0x40000000]).as(f32s)
  var packed = {from: from, to: f32s(4), bits: u32s(4)}
  gpuDispatch(cpuGatherBits, {workgroups: 1, groups: {CpuBitBuffers: packed}})
  var wanted = u32s([0x40000000, 0x80000000, 0xffc12345, 0x7fa12345])
  expect packed.bits == wanted && packed.to.as(u32s) == wanted
  expect cpuReadBits(packed, 3) == 0x7fa12345

  var boxed = {from: [2, -0.0, 1.25, 3], to: [0, 0, 0, 0], bits: u32s(4)}
  gpuDispatch(cpuGatherBits, {workgroups: 1, groups: {CpuBitBuffers: boxed}})
  expect boxed.bits == u32s([0x40400000, 0x3fa00000, 0x80000000, 0x40000000])
  expect cpuReadBits(boxed, 2) == 0x80000000
}

type BitSample = {tag: u32, value: f32}
type BitRow = {sample: BitSample}
type BitRows = {from: storage<list<BitRow>>, to: storage<list<BitRow>>}
gpu compute(4) fn cpuCopySample(id: ComputeIn, rows: BitRows) {
  rows.to[id.x].sample.value = f32FromBits(f32Bits(rows.from[id.x].sample.value))
}
test "compiled bitcasts preserve raw float fields without replacing the record" {
  var from = u32s([10, 0x7fa12345, 20, 0xffc12345, 30, 0x80000000, 40, 0x3fa00000])
  var to = u32s([1, 0, 2, 0, 3, 0, 4, 0])
  gpuDispatch(cpuCopySample, {workgroups: 1, groups: {BitRows: {from: from, to: to}}})
  expect to == u32s([1, 0x7fa12345, 2, 0xffc12345, 3, 0x80000000, 4, 0x3fa00000])
  var boxed = {sample: {tag: 10, value: 2.5}}
  var target = {sample: {tag: 11, value: 0}}
  var sample = target.sample
  cpuCopySample({x: 0, y: 0, z: 0, local: 0}, {from: [boxed], to: [target]})
  expect sample.value == 2.5 && sample.tag == 11
}

type CpuWideBuffers = {counts: storage<list<atomic<u64>>>, prior: storage<list<u64>>}
gpu compute(4) fn cpuWideStorage(id: ComputeIn, state: CpuWideBuffers) {
  state.prior[id.x] = state.counts[id.x].load()
  state.counts[id.x].add(u64(1))
}
test "compiled wide CPU storage preserves both words and wraps atomics" {
  var before = [4294967295, 4294967295, 4294967295, 0, 1, 2097152, 42, 2147483648]
  var a = {counts: u32s(before), prior: u32s(8)}
  var b = {counts: u32s(before), prior: u32s(8)}
  gpuDispatch(cpuWideStorage, {workgroups: 1, groups: {CpuWideBuffers: a}})
  gpuDispatch(cpuWideStorage, {workgroups: 1, groups: {CpuWideBuffers: b}, lanes: 1})
  expect a.prior == u32s(before) && a.prior == b.prior
  expect a.counts == u32s([0, 0, 0, 1, 2, 2097152, 43, 2147483648]) && a.counts == b.counts
}

type CpuRecord = {count: u32, point: vec3f, tag: i64}
type CpuRecords = {records: storage<list<CpuRecord>>}
gpu compute(4) fn cpuRecords(id: ComputeIn, state: CpuRecords) {
  var record = state.records[id.x]
  state.records[id.x] = {count: record.count + 1, point: record.point.zyx + vec3f(3), tag: record.tag - i64(4294967296)}
}
test "compiled storage records share the packed field offsets and retain padding" {
  var record = {count: 4294967295, point: vec3f(1, -2, 3), tag: i64(9007199254740993)}
  var records = [record, record, record, record]
  var a = gpuPack(cpuRecords, "CpuRecords.records", records)
  var b = gpuPack(cpuRecords, "CpuRecords.records", records)
  var aWords = a.as(u32s)
  var bWords = b.as(u32s)
  expect aWords.len() == 48
  for i in [1, 2, 3, 7, 10, 11] { aWords[i] = 1234; bWords[i] = 1234 }
  gpuDispatch(cpuRecords, {workgroups: 1, groups: {CpuRecords: {records: a}}})
  gpuDispatch(cpuRecords, {workgroups: 1, groups: {CpuRecords: {records: b}}, lanes: 1})
  expect a == b
  for i in [1, 2, 3, 7, 10, 11] { expect aWords[i] == 1234 }
  for r in gpuUnpack(cpuRecords, "CpuRecords.records", a) {
    expect r == {count: 0, point: vec3f(6, 1, 4), tag: i64(9007194959773697)}
  }
  var fresh = fn() { return {count: record.count, point: record.point, tag: record.tag} }
  var distinct = [record, fresh(), fresh(), fresh()]
  var copies = [fresh(), fresh(), fresh(), fresh()]
  gpuDispatch(cpuRecords, {workgroups: 1, groups: {CpuRecords: {records: distinct}}})
  gpuDispatch(cpuRecords, {workgroups: 1, groups: {CpuRecords: {records: copies}}, lanes: 1})
  expect distinct == copies && record.count == 0
}

type CpuHalfStorage = {samples: storage<list<f16>>, records: storage<list<Half>>}
gpu compute(3) fn cpuHalfStorage(id: ComputeIn, io: CpuHalfStorage) {
  var x = io.samples[id.x]
  var sum = subgroupAdd(x)
  var record = io.records[id.x]
  io.records[id.x] = {h: sum + 0.00048828125, v: record.v * x, n: record.n + f32(x)}
  io.samples[id.x] = x * 3
}
test "compiled packed halves share layout and round subgroup results" {
  var make = fn() {
    var r = {h: 0.25, v: vec3h(1, 2, 3), n: 7}
    return {samples: gpuPack(cpuHalfStorage, "CpuHalfStorage.samples", [1, 0.00048828125, -0.5]),
            records: gpuPack(cpuHalfStorage, "CpuHalfStorage.records", [r, r, r])}
  }
  var a = make()
  var b = make()
  a.records[3] = 77
  b.records[3] = 77
  gpuDispatch(cpuHalfStorage, {workgroups: 1, groups: {CpuHalfStorage: a}, subgroupSize: 2})
  gpuDispatch(cpuHalfStorage, {workgroups: 1, groups: {CpuHalfStorage: b}, subgroupSize: 2, lanes: 1})
  expect a.samples == b.samples && a.records == b.records && a.records[3] == 77
  var out = gpuUnpack(cpuHalfStorage, "CpuHalfStorage.records", a.records)
  expect out[0] == {h: 1, v: vec3h(1, 2, 3), n: 8}
  expect gpuUnpack(cpuHalfStorage, "CpuHalfStorage.samples", a.samples) == [3, 0.00146484375, -1.5]
}

type CpuGather = {table: storage<list<f32>>, output: storage<list<f32>>}
gpu compute(8) fn cpuGather(id: ComputeIn, io: CpuGather) {
  if id.x < io.output.len() {
    var add = id.x < io.table.len() ? io.table[1] : 0
    io.output[id.x] = io.table[id.x % 3] + add
  }
}
test "compiled CPU gathers check a read-only prefix before writing" {
  var table = f32s([1, 2, 4])
  var a = f32s(19)
  var b = f32s(19)
  gpuDispatch(cpuGather, {workgroups: 3, groups: {CpuGather: {table: table, output: a}}, threads: 3})
  gpuDispatch(cpuGather, {workgroups: 3, groups: {CpuGather: {table: table, output: b}}, threads: 1, lanes: 1})
  expect a == b && a[0] == 3 && a[2] == 6 && a[3] == 1 && a[18] == 1
  expect err(fn() {
    gpuDispatch(cpuGather, {workgroups: 1, groups: {CpuGather: {table: f32s([1, 2]), output: a}}, threads: 1})
  }).has("index 2")
}

type CpuTransform = {scale: vec3f, transform: mat3x3f, bias: i32}
type CpuParameters = {params: uniform<CpuTransform>, output: storage<list<vec3f>>}
gpu compute(8) fn cpuUniforms(id: ComputeIn, io: CpuParameters) {
  if id.x < io.output.len() {
    io.output[id.x] = io.params.transform * io.params.scale + vec3f(f32(io.params.bias))
  }
}
test "compiled CPU dispatch reads aggregate uniforms from values and packed bytes" {
  var transform = mat3x3f(vec3f(2, 0, 0), vec3f(0, 3, 0), vec3f(0, 0, 4))
  var params = {scale: vec3f(1, 2, 3), transform: transform, bias: -1}
  var packed = gpuPack(cpuUniforms, "CpuParameters.params", params)
  var a = f32s(13 * 4)
  var b = f32s(13 * 4)
  gpuDispatch(cpuUniforms, {workgroups: 2, groups: {CpuParameters: {params: params, output: a}}, threads: 2})
  gpuDispatch(cpuUniforms, {workgroups: 2, groups: {CpuParameters: {params: packed, output: b}}, threads: 1})
  expect a == b
  for i in 0..13 { expect a.slice(4*i, 4*i + 4) == f32s([1, 5, 11, 0]) }
  gpuDispatch(cpuUniforms, {workgroups: 1, groups: {CpuParameters: {params: {}, output: f32s(0)}}})
}

// wgsl(f) and wgsl([f, g]) are frozen and made once for the fns as compiled: asking each frame costs a lookup
test "wgsl: made once, frozen" {
  var a = wgsl(wave)
  expect isFrozen(a) && isFrozen(wgsl([wave, shade]))
  var same = 0
  for i in 0..3 { if wgsl(wave).wgsl == a.wgsl && wgsl([wave, shade]).entries.len() == 2 { same += 1 } }
  expect same == 3
  expect err(fn() { a.wgsl = "" }).len() > 0
}
