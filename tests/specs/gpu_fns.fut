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
  expect a + b == vec2f(4, 7)  // (a top-level == compares contents; inside && it asks: the same object?)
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
  expect err(fn() { a.z }).has(".z of an f32s of 2")
  expect err(fn() { a + c }).has("f32s of different lengths: 2 and 4")
  expect err(fn() { a.q }).has("has no field 'q'")
}

test "vec2f, vec3f and vec4f are types: an f32s of that length" {
  var f = fn(v: vec3f): vec3f { return v * 2 }
  expect f(vec3f(1, 2, 3)) == vec3f(2, 4, 6)
  expect err(fn() { f(vec2f(1, 2)) }).has("must be vec3f")
  expect err(fn() { f(f32s(3)) }) == ""
}

gpu fn wave(x: num, t: num): num {
  var y = math.sin(x * 2 + t) ** 2
  for i in 0..3 { y += i % 2 }
  return x > 0 ? y : -y
}
gpu fn shade(uv: vec2f, t: num): vec4f {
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
  expect compileErr("gpu fn f(x): num \{ return x }").has("give each parameter of a gpu fn a type: x: num [gpu]")
  expect compileErr("var K = 2\ngpu fn f(x: num): num \{ return x * K }").has("pass K in as a parameter")
  expect compileErr("gpu fn f(x: num): num \{ print(x) return x }").has("print is not a gpu fn of this file")
  expect compileErr("gpu fn f(x: num): num \{ return f(x) }").has("can't call itself")
  expect compileErr("gpu fn f(v: vec2f): vec2f \{ v.x = v return v }").has("a component is a number, not vec2f")
  expect compileErr("gpu fn f(x: num): str \{ return \"\" }").has("not str")
  expect compileErr("fn h(x) \{ return x }\ngpu fn f(x: num): num \{ return h(x) }").has("h is not a gpu fn of this file")
  expect compileErr("import \"std/math\" as math\ngpu fn f(x: num): num \{ return math.hypot(x, x) }").has("not math.hypot")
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
gpu fn inkShade(row: u32, i: u32): num {
  var k = ink(row, i)            // a u32 local
  var w = WEIGHTS[i % 2]         // an f32 from a table
  return k == 15 ? 1 : k * w     // u32 * f32 is f32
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
  expect w.wgsl.has("(gpu_fns_INKS[l_row][(l_i >> 3u)] >> u32(((7.0 - f32((l_i & 7u))) * 4.0)))")  // - leaves u32s for f32, as fut's numbers
  expect w.wgsl.has("var l_k: u32 = gpu_fns_ink(l_row, l_i);") && w.wgsl.has("var l_w: f32 = gpu_fns_WEIGHTS[(l_i % 2u)];")
  expect w.wgsl.has("select((f32(l_k) * l_w), 1.0, (l_k == 15u))")
  expect wgsl(ink).wgsl.has("fn gpu_fns_ink(p_row: u32, p_i: u32) -> u32 \{")
}

test "u32s and gpu vars: what doesn't mean the same on both is a compile error" {
  expect compileErr("gpu var T = [1, 2]\nfn f() \{ T = [3] }").has("T is a gpu var: it never changes")
  expect compileErr("gpu var T = [1, 2]\ngpu fn f(i: u32): num \{ T = 1 return 0 }").has("T is a gpu var: it never changes")
  expect compileErr("gpu var T = [[1, 2], [3]]\ngpu fn f(i: u32): num \{ return T[i][0] }").has("lists at one depth are one length")
  expect compileErr("gpu var T = [[1, 2], 3]\ngpu fn f(i: u32): num \{ return T[i][0] }").has("numbers or lists, the same at every depth")
  expect compileErr("gpu var T: list<u32> = [1, 0.5]\ngpu fn f(i: u32): u32 \{ return T[i] }").has("0.5 is not a u32")
  expect compileErr("gpu var T: list<u32> = [1, 2]\ngpu fn f(i: u32): u32 \{ return T }").has("T is a table: index it (T[i])")
  expect compileErr("gpu var T = [1, 2]\ngpu fn f(i: u32): num \{ return T[i][0] }").has("indexes its gpu vars, lists, vectors and matrices, not f32")
  expect compileErr("gpu var T = len([1])\ngpu fn f(): num \{ return T }").has("written out")
  expect compileErr("gpu fn f(i: u32): u32 \{ var k = i  k = 0.5  return k }").has("k holds a u32")
  expect compileErr("gpu fn f(i: u32): u32 \{ return -1 }").has("-1.0 is not a u32")
  expect compileErr("gpu fn f(x: num): num \{ if x \{ return 1 } return 0 }").has("conditions are bools")
  expect compileErr("gpu fn f(a: vec2f, b: vec2f): bool \{ return a == b }").has("compare their fields")
  expect compileErr("gpu fn f(x: num): num \{ return x.y }").has("f32 has no .y")
}

// Structs, matrices and setting one component, as a posed box needs them
type Box = {center: vec3f, size: vec3f, lit: bool}
gpu fn turn(a: num): mat3x3f {
  var c = math.cos(a); var s = math.sin(a)    // ; between statements, as on the CPU
  return mat3x3f(vec3f(c, 0, -s), vec3f(0, 1, 0), vec3f(s, 0, c))
}
gpu fn pose(b: Box, a: num, lift: num): Box {
  var p = b.center
  p.y += lift                       // a new vector on the CPU: b.center doesn't change
  var m = turn(a) * turn(0)         // m * m
  var size = b.size
  if b.lit { size.x = size.x * 2 }
  return {center: m * p, size: size, lit: b.lit}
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
  expect err(fn() { var v = vec2f(1, 2)  v.x = 3 }).has("cannot set field 'x' on f32s")  // only in a gpu fn
}

test "structs and matrices: what doesn't mean the same on both is a compile error" {
  var box = "type B = \{c: vec3f}\n"
  expect compileErr(box + "gpu fn f(b: B): B \{ b.c = vec3f(0, 0, 0) return b }").has("structs don't change in place")
  expect compileErr(box + "gpu fn f(b: B): B \{ return \{c: vec3f(0, 0, 0), d: 1} }").has("B has no field d")
  expect compileErr(box + "gpu fn f(b: B): B \{ return \{} }").has("c is missing")
  expect compileErr(box + "gpu fn f(b: B): num \{ return b.d }").has("'d' is not a field of B")
  expect compileErr("type B = \{c: str}\ngpu fn f(b: B): num \{ return 1 }").has("not str")
  expect compileErr("type B = \{c: B}\ngpu fn f(b: B): num \{ return 1 }").has("can't hold itself")
  expect compileErr("gpu fn f(m: mat2x2f): mat2x2f \{ return m + m }").has("doesn't + them")
  expect compileErr("gpu fn f(m: mat2x2f, v: vec3f): vec3f \{ return m * v }").has("a vector of 2")
  expect compileErr("gpu fn f(m: mat2x2f): num \{ return m.x }").has("index a matrix's columns")
  expect compileErr("gpu fn f(m: mat2x2f): mat2x2f \{ m[0] = vec2f(1, 1) return m }").has("sets by index only a vector's components, and m is mat2x2f: make a new matrix")
  expect compileErr("gpu fn f(v: vec2f): num \{ return v.z }").has("vec2f has no .z")
  expect compileErr("gpu fn f(x: num): num \{ return x > 0 ? mat2x2f(vec2f(1, 0), vec2f(0, 1)) : x }").has("use if for mat2x2f")
}

test "u32, mat and a struct of a file are types on the CPU too" {
  var f = fn(m: mat2x2f): mat2x2f { return m }
  expect f(mat2x2f(vec2f(1, 0), vec2f(0, 1)))[1] == vec2f(0, 1)
  expect err(fn() { f([vec2f(1, 0)]) }).has("must be mat2x2f")
  expect err(fn() { mat2x2f(vec2f(1, 0), vec3f(0, 1, 0)) }).has("each a vector of 2")
  expect err(fn() { pose({center: vec3f(0, 0, 0)}, 0, 0) }).has("must be Box")
}

gpu fn tint(part: u32, packed: u32, t: num): vec3f {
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
  expect compileErr("gpu fn f(x: num): num \{ match x \{ 1 \{ return 1 } } return 0 }").has("matches a u32 or an i32 (WGSL's switch), not f32: declare it u32")
  expect compileErr("gpu fn f(k: u32): num \{ match k \{ 1.5 \{ return 1 } } return 0 }").has("matches whole numbers from 0 to 4294967295")
  expect compileErr("gpu fn f(k: u32): num \{ match k \{ 0..1000 \{ return 1 } } return 0 }").has("at most 256 numbers")
  expect compileErr("gpu fn f(k: u32): num \{ while true \{ match k \{ 1 \{ break } } } return 0 }").has("match arm doesn't break its loop")
  expect compileErr("gpu fn f(x: num): vec3f \{ return vec3f(x, x) }").has("vec3f() takes one number for every component")
  expect compileErr(m + "gpu fn f(a: vec2f, b: vec3f): vec2f \{ return math.mix(a, b, 0.5) }").has("mix() blends values of one type")
  expect compileErr(m + "gpu fn f(a: vec2f): num \{ return math.smoothstep(0, 1, a) }").has("smoothstep() takes numbers")
}

// A gpu fn calls an imported file's gpu fns (x.name), reads its gpu vars and uses its types (x.Name). Their WGSL
// comes along, named by that file's stem; a struct keeps its name.
gpu fn bright(n: vec3f, k: u32): num {
  var sun: glow.Light = {dir: vec3f(0, 1, 0), power: 2}
  return glow.lit(sun, n) * (k % glow.LEVELS)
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

gpu fn ripple(p: vec2f, center: vec2f): num { return math.fract(p.distance(center) * 2) }
gpu fn cellOf(p: vec3f): vec3f { return math.fract(floor(p * 4) * 0.37) }

test "math.fract, floor of a vector and v.distance(w): the same on the CPU as in WGSL" {
  expect floor(vec2f(1.5, -0.5)) == vec2f(1, -1)
  expect sqrt(vec2f(4, 9)) == vec2f(2, 3)
  expect math.fract(vec2f(1.25, -0.25)) == vec2f(0.25, 0.75)
  expect cellOf(vec3f(0.3, 0.6, -0.1)) == math.fract(vec3f(1, 2, -1) * 0.37)
  expect wgsl(cellOf).wgsl.has("return fract((floor((l_p * 4.0)) * 0.37));")
  expect vec2f(3, 4).distance(vec2f(0, 0)) == 5 && vec3f(1, 2, 3).distance(vec3f(1, 2, 3)) == 0
  expect err(fn() { vec2f(0, 0).distance(vec3f(0, 0, 0)) }).has("different lengths")
  expect ripple(vec2f(3, 4), vec2f(0, 0.5)) == 0.2195444107055664  // in f32, as the GPU has it (in doubles, 0.2195444572...)
  expect wgsl(ripple).wgsl.has("return fract((distance(l_p, l_center) * 2.0));")
}

// On the CPU a gpu fn runs as the GPU would: in f32, with u32 + and * that wrap and u32(x) that drops x's fraction.
gpu fn third(x: num): num { return x / 3 }
gpu fn wrapped(a: u32, b: u32, x: num): u32 {
  var k: u32 = x  // u32(x): the fraction dropped
  return a * b + k
}
gpu fn spare(x: num): num { return (x + 100000000) - 100000000 }

gpu fn swap(v: vec2f): vec2f {
  var p = v
  p = vec2f(p.y, p.x)  // the whole value, then the assignment, as in WGSL
  return p
}
gpu fn exact(): num { return (16777216 + 1) - 16777216 }  // literals alone: computed in double, as WGSL's abstract floats
gpu fn exactBy(x: num): num { return (x + 1) - x }
gpu fn square(x: num, y: num): num { return x ** 2 + x ** y }

test "gpu fns on the CPU: f32 arithmetic and u32s that wrap" {
  expect third(1) == 0.3333333432674408 && third(1) != 1 / 3
  expect spare(1) == 0 && spare(8) == 8  // 100000001 rounds to 100000000 in f32
  expect wrapped(5, 1, 2.75) == 7 && wrapped(65536, 65536, 3.5) == 3 && wrapped(65535, 65537, 1) == 0  // 2^32 wraps to 0
  expect wgsl(wrapped).wgsl.has("var l_k: u32 = u32(l_x);")
  expect swap(vec2f(1, 2)) == vec2f(2, 1)
  expect exact() == 1 && exactBy(16777216) == 0
  expect square(3, 1) == 12 && square(-3, 2) != square(-3, 2)  // x ** 2 is x * x; x ** y of a negative x is NaN, as GPUs give
  expect wgsl(square).wgsl.has("return ((l_x * l_x) + pow(l_x, l_y));")
  expect compileErr("gpu fn f(x: num): num \{ if x > 0 \{ return 1 } }").has("can reach its end without returning")
  expect compileErr("gpu fn f(x: num): num \{ while true \{ return 1 } }").has("can reach its end without returning")
  expect compileErr("gpu fn f(k: u32): u32 \{ return k << 32 }").has("shifts by 0 to 31, not 32")
}

// i32: whole numbers from -2^31 to 2^31 - 1, wrapping through + - * and unary -, as WGSL's i32
gpu fn steps(a: i32, b: i32): i32 { return a - b * 3 }
gpu fn half(x: num): i32 {
  var k: i32 = x  // i32(x): toward zero
  return -k >> 1  // >> keeps the sign
}
gpu fn spread(k: i32): num { return math.abs(k) + math.min(k, 2) + math.clamp(k, -1, 1) }
gpu fn rings(k: i32): num {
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
  expect wgsl(half).wgsl.has("var l_k: i32 = i32(l_x);")
  expect wgsl(rings).wgsl.has("case -1i:")
  expect compileErr("gpu fn f(a: i32, b: u32): i32 \{ return a + b }").has("an i32 and a u32 don't mix")
  expect compileErr("gpu fn f(): i32 \{ var k: i32 = 3000000000; return k }").has("3000000000 is not an i32")
}

// f32s(n), u32s(n) and i32s(n): a local list of n zeros; [a, b, c]: one of those values (WGSL's array<T, n>)
gpu fn histogram(x: num): num {
  var counts = u32s(4)
  for i in 0..10 {
    var j: u32 = i * x
    counts[j % 4] += 1
  }
  var weights = [0.5, 1, 2, 4]
  var s = 0
  for i in 0..counts.len() { s += counts[i] * weights[i] }
  return s
}
gpu fn pick(i: u32): num {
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
  expect compileErr("gpu fn f(): num \{ var a = [1, 2]; var b = a; return b[0] }").has("a is a list: a gpu fn reads its elements (a[i]) and its len(), and doesn't copy, pass or return it")
  expect compileErr("gpu fn f(): num \{ var a = f32s(0); return a[0] }").has("f32s() in a gpu fn takes how many, a whole number from 1 to 65536")
  expect compileErr("gpu fn f(): u32 \{ var a: list<u32> = f32s(2); return a[0] }").has("this var is a list<u32>, and f32s() makes f32s")
  expect compileErr("gpu fn f(): num \{ var a = [vec2f(0)]; a[0].x = 1; return a[0].y }").has("sets a vector's component or a list's whole element")
  expect pick(2) == 3 && err(fn() { pick(3) }).has("index 3 of a list of 3 (") && err(fn() { pick(3) }).has("gpu_fns.fut:341, in gpu fn pick)")
}

// Entry points: gpu vertex fn, gpu fragment fn and gpu compute(x, y, z) fn take the GPU's built-ins (VertexIn,
// FragmentIn, ComputeIn) and, between vertex and fragment, a struct with position: vec4f. Each runs on the CPU too.
type Sky = {position: vec4f, h: num, tag: u32}
type Two = {color: vec4f, glow: vec4f, depth: num}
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
  expect bad("gpu fragment fn f(o: V): num \{ return 1 }").has("returns its pixel's color, a vec4f")
  expect bad("gpu compute(64) fn f(c: ComputeIn): num \{ return 1 }").has("returns nothing")
  expect bad("gpu compute fn f(c: ComputeIn) \{ }").has("says its workgroup's size: gpu compute(64) fn")
  expect bad("gpu compute(0) fn f(c: ComputeIn) \{ }").has("each 1 to 1024")
}

// A vertex's values from a vertex buffer: a vertex fn's struct of numbers and vectors. How a value passes between
// stages: linear<T>, flat<T>, centroid<T>, sample<T> and invariant<vec4f> (position's), on the CPU a T.
type Corner = {at: vec2f, shade: vec3f, id: u32}
type Lit = {position: invariant<vec4f>, shade: linear<vec3f>, edge: linear<centroid<num>>, near: sample<num>, id: u32, k: flat<num>}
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
  expect bad("type W = \{position: vec4f, n: flat<sample<num>>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("a flat value isn't sampled")
  expect bad("type W = \{position: vec4f, n: invariant<num>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("invariant is position's")
  expect bad("type W = \{position: linear<vec4f>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("position isn't blended")
  expect bad("type W = \{position: vec4f, n: linear<flat<num>>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("n is linear already")
  expect bad("type W = \{position: vec4f, n: linear<mat2x2f>}\ngpu fragment fn f(w: W): vec4f \{ return vec4f(0) }").has("not mat2x2f")
  expect bad("type A = \{m: mat2x2f}\ngpu vertex fn f(a: A): V \{ return \{position: vec4f(0), h: 0} }").has("takes its vertex's values (from vertex buffers) as a struct of numbers and vectors")
  expect bad("type A = \{x: num}\ngpu vertex fn f(a: A, b: A): V \{ return \{position: vec4f(0), h: 0} }").has("takes one struct of its vertex's values")
}

// Groups: resources an entry point reads and writes, a parameter's type. On the CPU a group is a map of its resources'
// values, a storage list set in place.
type Light = {color: vec4f, gain: num}
type Mote = {at: vec2f, size: num, hits: u32}
type Field = {light: uniform<Light>, motes: storage<list<Mote>>, total: storage<list<u32>>}
type Look = {light: uniform<Light>}
type Dot = {position: vec4f, size: num}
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
  expect tally == {count: 6, mean: vec2f(0, 3)} && mean == vec2f(0, 3)  // set where they are
  expect mote.hits == 10 && k.n == 6  // (a number is set in the group)
  var kw = wgsl(keep).wgsl
  expect kw.has("  gpu_fns_note(0u);\n  gpu_fns_take();\n") && kw.has("var<storage, read_write> Keep_n: u32;")
  var bad = fn(src) { return compileErr("type L = \{c: vec4f}\ntype G = \{u: uniform<L>, s: storage<list<num>>}\n" + src) }
  expect bad("gpu fn i(g: G): u32 \{ return 0 }\ngpu fn f(g: G) \{ g.s[i(g)] = 1 }").has("an assignment's index calls no gpu fn")
  expect bad("gpu fn i(g: G): u32 \{ return 0 }\ngpu fn f(g: G) \{ var v = vec2f(0) v[i(g)] += 1 }").has("put it in a var first")
  expect bad("type In = \{a: num}\ntype U = \{b: num, i: In}\ntype H = \{u: uniform<U>}\ngpu fn f(h: H) \{ }").has("u: a uniform's struct holds numbers, vectors and matrices")
  expect bad("gpu fn f(g: G) \{ g.u }").has("expected '=': a gpu fn's statement g.name sets a storage buffer")
  expect bad("gpu fn f(g: G) \{ 3 }").has("a gpu fn's statements are var, assignment, a call")
  expect bad("gpu fn f(g: G) \{ g.u.c.x = 1 }").has("G.u is a uniform: the GPU only reads it")
  expect bad("type D = \{position: vec4f}\ngpu vertex fn f(v: VertexIn, g: G): D \{ g.s[0] = 1 return \{position: vec4f(0)} }").has("a gpu vertex fn reads storage buffers, and doesn't set them")
  expect bad("gpu fn f(g: G): num \{ var h = g return 1 }").has("G is a group of resources: a gpu fn reads them (g.name) and passes the group on")
  expect bad("gpu fn f(g: G): G \{ return g }").has("G is a group of resources")
  expect bad("gpu fn f(g: G, h: G) \{ }").has("a gpu fn takes a group once")
  expect bad("gpu fn f(g: G): num \{ return g.t[0] }").has("'t' is not a field of G")
  expect bad("gpu fn f(g: G): num \{ var a = g.s return 1 }").has("g.s is a list: a gpu fn reads and sets its elements (g.s[i])")
  expect bad("type M = \{a: num, u: uniform<L>}\ngpu fn f(m: M) \{ }").has("M has both")
  expect bad("type B = \{on: bool}\ntype H = \{u: uniform<B>}\ngpu fn f(h: H) \{ }").has("u: a uniform holds numbers, vectors, matrices and structs of them: B's on is a bool (use a u32)")
  expect bad("gpu fn f(g: G) \{ g.s = 1 }").has("g.s is a list")
}

// A resource's value can be the bytes the GPU reads, laid out as WGSL lays out its type: gpuPack(f, "G.r", value)
// makes them, gpuUnpack(f, "G.r", bytes) reads them back, and a gpu fn reads and sets them where they are.
type Pad = {b: num, a: vec3f, m: mat3x3f, k: u32}
type Pads = {pads: storage<list<Pad>>, one: uniform<Pad>}
gpu fn padSum(p: Pads, i: u32): num { return p.pads[i].a.z + p.pads[i].m[2].y + p.one.b + p.pads.len() }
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
type Bins = {c: storage<Marks>, bins: storage<list<atomic<u32>>>, vals: storage<list<num>>}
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
  expect bad("type A = \{n: storage<atomic<num>>}\ngpu fn f(a: A) \{ }").has("an atomic holds a u32 or an i32 (atomic<u32>), not f32")
}

// f16: a half, and vec2h vec3h vec4h, each operation rounded to an f16 on the CPU (WGSL's enable f16)
type Half = {h: f16, v: vec3h, n: num}
type HalfBuf = {xs: storage<list<f16>>, h: storage<Half>}
gpu fn halfOf(x: f16): f16 { return x * 3 + 0.1 }
gpu fn halfMix(p: Half): vec3h { return p.v * p.h + vec3h(vec3f(p.n)) }
gpu fn halfWide(x: f16, y: num): num { return x + y }
gpu fn halfBig(x: f16): f16 { return x * 2 }
gpu fn halfStore(b: HalfBuf, i: u32) { b.xs[i] = b.xs[i] * 3 + b.h.h }

test "f16: halves and their vectors, each operation rounded to an f16" {
  expect halfOf(0.1) == 0.39990234375 && f16(0.1) == 0.0999755859375 && f16(65519) == 65504
  expect halfOf(139.375) == 418  // 418.125 rounds to even, and 418.1 to 418: each step its own rounding
  expect halfMix({h: 0.5, v: vec3h(1, 2, 3), n: 0.1}) == vec3f(0.60009765625, 1.099609375, 1.599609375)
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
type Scratch = {vals: workgroup<list<num>, 8>, count: workgroup<atomic<u32>>}
type Spans = {ins: storage<list<num>>, outs: storage<list<num>>, ids: storage<list<u32>>}
gpu fn neighbour(w: Scratch, i: u32): num {  // a helper reads workgroup memory, after its caller's barrier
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
  if c.local < 2 { workgroupBarrier() }
}

test "workgroup memory, barriers and subgroups: a workgroup's invocations run together on the CPU" {
  var io = {ins: [1, 2, 3, 4, 5, 6, 7, 8, 10, 20, 30, 40, 50, 60, 70, 80], outs: f32s(16), ids: u32s(16)}
  gpuDispatch(rotate, {workgroups: 2, groups: {Spans: io}, subgroupSize: 4})
  expect io.outs.slice(0, 4) == f32s([1002, 1003, 1004, 1005]) && io.outs[7] == 2601 && io.outs[8] == 10020 && io.outs[15] == 26010
  expect io.ids[0] == 48 && io.ids[5] == 1048 && io.ids[11] == 3048
  var alone = {ins: [5, 6, 7, 8, 9, 10, 11, 12], outs: f32s(8), ids: u32s(8)}
  rotate({x: 2, y: 0, z: 0, local: 2}, {id: 0, size: 1}, {vals: f32s(8), count: 0}, alone)  // alone: a workgroup and a subgroup of one
  expect alone.outs[2] == 700 && alone.ids[2] == 11
  expect err(fn() { gpuDispatch(split, {workgroups: 1, groups: {Spans: io}}) }).has("split: the workgroupBarrier() at ")
  expect err(fn() { gpuDispatch(split, {workgroups: 1, groups: {Spans: io}}) }).has("runs in some of a workgroup's invocations and not others")
  expect err(fn() { gpuDispatch(neighbour, {workgroups: 1}) }).has("f is a gpu compute fn, got neighbour")
  expect err(fn() { gpuDispatch(rotate, {workgroups: 1, groups: {Spans: io}, subgroupSize: 3}) }).has("subgroupSize is a power of 2")
  var w = wgsl(rotate)
  expect w.enables == "enable subgroups;\n" && !w.wgsl.has("enable")
  expect w.wgsl.has("var<workgroup> Scratch_vals: array<f32, 8>;\nvar<workgroup> Scratch_count: atomic<u32>;")
  expect w.wgsl.has("workgroupBarrier();") && w.wgsl.has("subgroupAdd(Spans_ins[l_c.x])")
  expect w.wgsl.has("@builtin(subgroup_invocation_id) sid: u32, @builtin(subgroup_size) ssz: u32")
  expect w.groups.len() == 1 && wgsl(split).enables == ""
  var bad = fn(src) { return compileErr("type W = \{t: workgroup<list<num>, 4>}\n" + src) }
  expect bad("type D = \{position: vec4f}\ngpu vertex fn v(i: VertexIn, w: W): D \{ return \{position: vec4f(0)} }").has("doesn't take workgroup memory (w: W)")
  expect bad("type D = \{position: vec4f}\ngpu fragment fn f(d: D): vec4f \{ workgroupBarrier() return vec4f(0) }").has("workgroupBarrier() is a compute fn's")
  expect bad("type D = \{position: vec4f}\ngpu fragment fn f(d: D): vec4f \{ return vec4f(subgroupAdd(1)) }").has("subgroupAdd() is a compute fn's here")
  expect bad("type M = \{t: workgroup<num>, u: uniform<num>}\ngpu fn f(m: M) \{ }").has("a group of workgroup memory holds only workgroup<T>s")
  expect bad("type M = \{t: workgroup<list<num>>}\ngpu fn f(m: M) \{ }").has("workgroup memory's list has a size, written out")
  expect bad("gpu fn f(): u32 \{ return subgroupShuffle(1) }").has("subgroupShuffle")
  expect bad("gpu fn f(): u32 \{ return subgroupAnd(1.5) }").has("subgroupAnd() takes a u32 or an i32")
}

// Const parameters: const<T> (a bool, u32, i32 or num) is fixed when the shader is made. On the CPU it is a plain
// parameter; wgslFor(f, {name: value}) makes f's WGSL for those values: a copy of each fn for each set it is given,
// what they rule out (an if's branch, a ?:'s side, a match's other arms) dropped, and with it the resources only that used.
type Shade = {tint: uniform<vec4f>}
type Cache = {parts: storage<list<vec4f>>}
gpu fn tone(c: vec4f, mode: const<u32>, gain: const<num>): vec4f {
  var r = vec4f(1)
  match mode {
    0 { r = c * gain }
    1 { r = c.zyxw }
    else { r = c + gain }
  }
  return r
}
type Fx = {position: vec4f, k: num}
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
gpu fn twice(x: num): num { return tone(vec4f(x), 0, 2).x }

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
  expect bad("gpu fn f(k: const<vec2f>): num \{ return 1 }").has("a const parameter is a bool, u32, i32 or num, not vec2f")
  expect bad("gpu fn f(k: const<u32>): u32 \{ k = 2 return k }").has("k is const: its value is fixed when the shader is made")
  expect bad("gpu fn f(k: const<u32>): u32 \{ return k }\ngpu fn g(x: u32): u32 \{ return f(x) }").has("f's k is const: pass a value known when the shader is made")
  expect bad("gpu fn f(k: const<num>): num \{ return k }\ngpu fn g(x: const<num>): num \{ return f(x / 2) }").has("f's k is const")
}

// Immediates: immediate<T>, an entry point's parameter each draw sets (std/gpu's p.immediates), read by every stage of
// its pipeline. In WGSL a var<immediate>; on the CPU a plain T.
type Push = {offset: vec2f, tint: vec4f, id: u32}
type Pushed = {position: vec4f, c: vec4f}
gpu vertex fn pushVs(v: VertexIn, p: immediate<Push>): Pushed {
  return {position: vec4f(p.offset + vec2f(v.index, 0), 0, 1), c: p.tint}
}
gpu fragment fn pushFs(o: Pushed, p: immediate<Push>): vec4f { return o.c + vec4f(0, 0, 0, p.id) }
gpu compute(4) fn pushRun(c: ComputeIn, s: Cache, k: immediate<num>) { s.parts[c.x] = vec4f(k) }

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
  expect bad("gpu fn f(k: immediate<num>): num \{ return k }").has("immediate<T> is an entry point's parameter (a gpu vertex, fragment or compute fn's): a gpu fn it calls takes a T")
  expect bad("gpu compute(1) fn f(c: ComputeIn, a: immediate<num>, b: immediate<num>) \{}").has("a gpu fn takes one immediate<T>: put its values in one struct")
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
  expect bad("type T = \{t: table<sampler, 4>}\ngpu fn f(g: T): num \{ return 1 }").has("a table holds textures: table<texture2d, n> or table<texture2d<unfilterable>, n>")
  expect bad("type T = \{t: table<texture2d>}\ngpu fn f(g: T): num \{ return 1 }").has("a table has a size, the most textures it holds, from 1 to 1024")
  expect bad("type T = \{t: table<texture2d, 2>, u: table<texture2d, 2>}\ngpu fn f(g: T): num \{ return 1 }").has("a group has one table of textures")
  expect bad("type T = \{t: table<texture2d, 2>}\ngpu fn f(g: T): vec4f \{ var x = g.t return vec4f(0) }").has("t is a table of textures: a gpu fn reads one by its index")
  expect bad("type T = \{t: table<texture2d, 2>}\ngpu fn f(g: T): u32 \{ var x = g.t[0] return 0 }").has("a table's texture is read with its methods")
}

gpu fn quot(a: u32, b: u32): u32 { return a / b }
gpu fn row(v: u32): u32 { var k: u32 = v / 36 return k }
gpu fn squot(a: i32, b: i32): i32 { return a / b }
gpu fn ratio(v: u32): num { return v / 36 }

test "a quotient of whole numbers wanted whole is their whole division, as u32(a / b) is in fut" {
  expect quot(4294967295, 3) == 1431655765 && quot(5, 0) == 5 && row(71) == 1 && row(72) == 2
  expect squot(-7, 2) == -3 && squot(7, -2) == -3 && squot(-2147483648, -1) == -2147483648 && squot(3, 0) == 3
  expect ratio(71) == 1.9722222089767456  // wanted as a number: in f32
  expect wgsl(row).wgsl.has("var l_k: u32 = (l_v / 36u);") && wgsl(ratio).wgsl.has("(f32(l_v) / 36.0)") && wgsl(squot).wgsl.has("return (l_a / l_b);")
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
gpu fn glowOf(sun: glow.Light): num { return glow.lit(sun, vec3f(0, 1, 0)) + corner(0, 0).x }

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
type Ramp = {position: vec4f, t: num}
gpu fragment fn rampFs(r: Ramp, f: FragmentIn): vec4f {
  var v = f.coord.x * f.coord.y
  if r.t > 1 { discard }
  return vec4f(math.dpdxFine(v), math.dpdyFine(v), math.fwidthCoarse(v), math.dpdx(r.t))
}
gpu fragment fn splitFs(r: Ramp): vec4f {
  if r.t > 0.5 { return vec4f(math.dpdy(r.t)) }
  return vec4f(0)
}
gpu fn slope(x: num): num { return math.fwidth(x * x) }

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
  expect err(fn() { gpuQuad(splitFs, [at(0), at(1), at(0), at(1)]) }).has("the derivative at ") && err(fn() { gpuQuad(splitFs, [at(0), at(1), at(0), at(1)]) }).has("runs in some of a quad's pixels and not others")
  expect err(fn() { gpuQuad(splitFs, [at(0)]) }).has("lanes is a list of 4 pixels' arguments")
  expect err(fn() { gpuQuad(splitFs, [at(0), at(0), at(0), lane(0, 0, 0)]) }).has("each lane is a list of splitFs's 1 arguments")
  var w = wgsl(rampFs).wgsl
  expect w.has("dpdxFine(") && w.has("fwidthCoarse(") && w.has("dpdx(")
  expect compileErr("import \"std/math\" as math\ngpu compute(64) fn f(c: ComputeIn) \{ var k = math.fwidth(c.x * 1.5) }").has("math.fwidth() is a fragment's (it compares neighbouring pixels): this is a gpu compute fn")
}

// Textures and samplers: on the CPU a texture is an image ({width, height, format, levels: [each level's bytes]}) and a
// sampler a map of its fields, read and filtered as WebGPU says.
type Tex = {albedo: texture2d, smooth: sampler}
gpu fn texAt(m: Tex, uv: vec2f, level: num): vec4f { return m.albedo.sampleLevel(m.smooth, uv, level) }
gpu fn texGrad(m: Tex, uv: vec2f, d: num): vec4f { return m.albedo.sampleGrad(m.smooth, uv, vec2f(d, 0), vec2f(0, d)) }
gpu fn texel(m: Tex, x: u32, y: u32, level: u32): vec4f { return m.albedo.load(x, y, level) }
gpu fn texSize(m: Tex, level: u32): u32 { return m.albedo.width(level) * 100 + m.albedo.height(level) * 10 + m.albedo.levels() }
gpu fragment fn texFs(m: Tex, f: FragmentIn): vec4f { return m.albedo.sampleBias(m.smooth, f.coord.xy / 4, -1) }

test "textures: load, sample, filter and address as WebGPU does, on the CPU" {
  var px = u8s(16)
  for i in 0..4 { px[i * 4] = i * 80 px[i * 4 + 3] = 255 }  // a 2x2 of reds 0, 80, 160, 240
  var img = {width: 2, height: 2, format: "rgba8unorm", levels: [px, u8s([30, 60, 90, 255])]}
  var at = fn(s, uv, level) { return texAt({albedo: img, smooth: s}, uv, level) }
  var red = fn(n) { return vec4f(n / 255, 0, 0, 1) }
  expect texel({albedo: img, smooth: {}}, 1, 1, 0) == red(240) && texel({albedo: img, smooth: {}}, 0, 0, 1) == vec4f(30 / 255, 60 / 255, 90 / 255, 1)
  expect texSize({albedo: img, smooth: {}}, 0) == 222 && texSize({albedo: img, smooth: {}}, 1) == 112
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
type Gbuf = {albedo: vec4f, normal: vec4f, depth: num}
gpu fragment fn gbufFs(f: FragmentIn): Gbuf { return {albedo: vec4f(1), normal: vec4f(0, 0, 1, 0), depth: f.coord.z} }
gpu fragment fn plainFs(f: FragmentIn): vec4f { return f.coord }

test "fragment colors: a target each, named in wgsl()'s colors" {
  expect wgsl(gbufFs).colors == ["albedo", "normal"] && wgsl(plainFs).colors == [""]
  var w = wgsl(gbufFs).wgsl
  expect w.has("@location(0) albedo: vec4f") && w.has("@location(1) normal: vec4f") && w.has("@builtin(frag_depth) depth: f32")
  var depth = {width: 1, height: 1, format: "depth32float", levels: [f32s([0.25])]}
  expect readDepth({t: depth}) == 0.25
}
type DepthTex = {t: texture2d<unfilterable>}
gpu fn readDepth(d: DepthTex): num { return d.t.load(0, 0, 0).x }

// gpuDraw: a draw on the CPU. The triangles of a quad cover each pixel once (the top-left rule takes a shared edge's
// pixels for one of them), and its picture is the pixels' fragments, depth-tested and blended.
type Hits = {hits: storage<list<u32>>}
type Spot = {position: vec4f, tint: vec4f}
gpu vertex fn spotVs(v: VertexIn): Spot {
  var corners = [vec2f(-1, -1), vec2f(1, -1), vec2f(1, 1), vec2f(-1, -1), vec2f(1, 1), vec2f(-1, 1)]
  var p = corners[v.index % 6] * (0.5 + v.instance * 0.25)
  return {position: vec4f(p, 0.5 - v.instance * 0.25, 1), tint: vec4f(v.instance, 0.5, 1 - v.instance, 0.5)}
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

// Ray scenes: gpuScene's triangles, meshes placed by instances, traced by a group's rayScene's methods
type World = {scene: rayScene}
gpu fn shoot(w: World, r: Ray): RayHit { return w.scene.trace(r) }
gpu fn shootMasked(w: World, r: Ray, m: u32): RayHit { return w.scene.trace(r, m) }
gpu fn blocked(w: World, r: Ray, m: u32): bool { return w.scene.occluded(r, m) }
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
  var s = gpuScene(tris)
  expect s.geometries == 1 && s.instances == 1 && s.triangles == 400 && s.nodes > 100
  // the same triangles as a geometry built quickly, and as clusters of 100 (a cluster's tri the geometry's own index)
  var cs = []
  for i in 0..4 { cs.push(gpuCluster(tris.slice(i * 100, i * 100 + 100))) }
  var clustered = gpuGeometry({clusters: cs})
  expect clustered.triangles == 400 && clustered.clusters == 4 && cs[0].kind == "cluster"
  var ways = [{scene: s}, {scene: gpuScene({instances: [{geometry: gpuGeometry({triangles: tris, prefer: "build"})}]})}, {scene: gpuScene({instances: [{geometry: clustered}]})}]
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
  var one = {scene: gpuScene([{a: vec3f(0, 0, 0), b: vec3f(4, 0, 0), c: vec3f(0, 4, 0)}])}
  var h = shoot(one, {origin: vec3f(1, 2, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 10})
  expect h.hit && h.t == 5 && h.u == 0.25 && h.v == 0.5 && h.front && h.tri == 0 && h.instance == 0
  expect !shoot(one, {origin: vec3f(1, 2, -5), dir: vec3f(0, 0, 1), tmin: 0, tmax: 10}).front
  expect !shoot(one, {origin: vec3f(1, 2, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 5}).hit
  expect !shoot(one, {origin: vec3f(1, 2, 5), dir: vec3f(0, 0, -1), tmin: 6, tmax: 10}).hit
  expect !shoot(one, {origin: vec3f(3, 3, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 10}).hit
  expect shoot({scene: gpuScene([])}, {origin: vec3f(0), dir: vec3f(0, 0, 1), tmin: 0, tmax: 10}) == {hit: false, t: 10, u: 0, v: 0, front: false, instance: 0, id: 0, tri: 0, normal: vec3f(0)}
  // instances: a mesh twice, the second twice the size 100 along x; masks pick which a ray sees, and a hit gives its id
  var square = [[vec3f(0, 0, 0), vec3f(1, 0, 0), vec3f(1, 1, 0)], [vec3f(0, 0, 0), vec3f(1, 1, 0), vec3f(0, 1, 0)]]
  var m = mat4x4f(vec4f(2, 0, 0, 0), vec4f(0, 2, 0, 0), vec4f(0, 0, 2, 0), vec4f(100, 0, 0, 1))
  var sq = gpuGeometry(square)
  var two = {scene: gpuScene({instances: [{geometry: sq, mask: 1}, {geometry: sq, transform: m, mask: 2, id: 77}]})}
  expect two.scene.geometries == 1 && two.scene.instances == 2
  var far = {origin: vec3f(101.5, 0.5, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100}
  var hf = shoot(two, far)
  expect hf.hit && hf.instance == 1 && hf.id == 77 && hf.tri == 0 && hf.t == 5 && hf.u == 0.5 && hf.v == 0.25
  expect !shootMasked(two, far, 1).hit && shootMasked(two, far, 3).hit
  var near = {origin: vec3f(0.25, 0.5, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100}
  var hn = shoot(two, near)
  expect hn.instance == 0 && hn.id == 0 && hn.tri == 1
  expect blocked(two, near, 1) && !blocked(two, near, 2) && !blocked(two, far, 1) && blocked(two, far, 2)
  // a geometry of positions and indices
  var quad = gpuGeometry({positions: f32s([0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0]), indices: u32s([0, 1, 2, 0, 2, 3])})
  var hq = shoot({scene: gpuScene({instances: [{geometry: quad}, {geometry: sq, transform: m}]})}, {origin: vec3f(0.25, 0.75, 1), dir: vec3f(0, 0, -1), tmin: 0, tmax: 9})
  expect hq.hit && hq.tri == 1 && hq.instance == 0
  // a scene of the same geometries shares their place (key, top): only its instances and top differ
  var moved = gpuScene({instances: [{geometry: sq, mask: 1}, {geometry: sq, transform: m, mask: 2, id: 78}]})
  expect moved.key == two.scene.key && moved.top == two.scene.top && moved.key != gpuScene({instances: [{geometry: quad}]}).key
  expect err(fn() { gpuScene({instances: [{geometry: square}]}) }).has("an instance's geometry is a geometry (gpuGeometry's)")
  expect err(fn() { gpuScene({instances: [{geometry: cs[0]}]}) }).has("gather clusters with gpuGeometry(\{clusters")
  expect err(fn() { gpuScene({instances: [{geometry: sq, mask: 256}]}) }).has("mask is 0..255")
  expect err(fn() { gpuGeometry([[vec3f(0), vec3f(1)]]) }).has("a triangle is [a, b, c] or \{a, b, c}")
  expect err(fn() { gpuCluster(tris) }).has("a cluster holds at most 256 triangles, got 400")
  expect err(fn() { gpuGeometry({triangles: square, structure: "kd"}) }).has("a geometry of triangles is a bvh")
  expect err(fn() { shoot({scene: {words: u32s(8)}}, near) }).has("aren't a scene's")
  expect wgsl(shoot).wgsl.has("return fut_scene_trace__World_scene(l_r, 255u);") && wgsl(shoot).groups[0].resources[0].type == "ray-scene"
  expect compileErr("type W = \{s: rayScene}\ngpu fn f(w: W): num \{ var x = w.s\n return 0 }").has("s is a rayScene")
  expect compileErr("type W = \{s: rayScene}\ngpu fn f(w: W, r: Ray): bool \{ return w.s.hits(r) }").has("a rayScene's methods are trace(ray)")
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
  var g = gpuGeometry({voxels: {size: 16, points: u32s(pts)}})
  expect g.kind == "voxels" && g.structure == "svo" && g.voxels == vox.len()
  var w = {scene: gpuScene({instances: [{geometry: g}]})}
  expect w.scene.kinds == "voxels"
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
  var solid = gpuGeometry({voxels: {size: 8, cells: cells}})
  expect solid.nodes == 1 && solid.voxels == 512
  var hs = shoot({scene: gpuScene({instances: [{geometry: solid}]})}, {origin: vec3f(2.5, 3.25, 20), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100})
  expect hs.hit && hs.t == 12 && hs.tri == 5 && hs.u == 2.5 / 8 && hs.v == 3.25 / 8 && hs.normal == vec3f(0, 0, 1)
  // beside triangles, a scene of both kinds; a voxel's normal turned with its instance
  var turn = mat4x4f(vec4f(0, 0, -1, 0), vec4f(0, 1, 0, 0), vec4f(1, 0, 0, 0), vec4f(0, 0, 0, 1))
  var mixed = {scene: gpuScene({instances: [{geometry: solid, transform: turn, id: 4}, {geometry: gpuGeometry([[vec3f(20, 0, 0), vec3f(24, 0, 0), vec3f(20, 4, 0)]])}]})}
  expect mixed.scene.kinds == "triangles voxels"
  var hm = shoot(mixed, {origin: vec3f(1, 1, -20), dir: vec3f(0, 0, 1), tmin: 0, tmax: 100})
  expect hm.hit && hm.id == 4 && hm.t == 12 && hm.normal == vec3f(0, 0, -1)
  var ht = shoot(mixed, {origin: vec3f(21, 1, 5), dir: vec3f(0, 0, -1), tmin: 0, tmax: 100})
  expect ht.hit && ht.instance == 1 && ht.front && ht.normal == vec3f(0, 0, 1)
  expect err(fn() { gpuGeometry({voxels: {size: 6, cells: u8s(216)}}) }).has("voxels' size is a power of 2")
  expect err(fn() { gpuGeometry({voxels: {size: 4, points: u32s([4, 0, 0, 1])}}) }).has("is outside size 4")
  expect err(fn() { gpuGeometry({voxels: {size: 4, cells: u8s(64)}, structure: "bvh"}) }).has("a geometry of voxels is an svo")
}
