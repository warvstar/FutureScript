// The GPU, through WebGPU: Dawn natively (Metal on macOS). Shaders are WGSL. Data goes to the GPU in packed buffers
// (f32s, u32s, i32s, u8s), which a layout can fill from maps.
//
//   var Vertex = gpu.layout({pos: "vec2f", color: "vec3f"})
//   window(640, 480)
//   var g = gpu.open(nil)
//   var tri = g.render({shader: wgsl, vertex: "vs", fragment: "fs", layout: Vertex})
//   var verts = g.vertices(Vertex.pack([{pos: [0, 0.5], color: [1, 0, 0]}, ...], false))
//   while present() { g.frame(0x101020).draw(tri, verts, 3) }
//
// gpu.open({headless: true, width: w, height: h}) draws into a picture of its own instead, which pixels() reads:
// for tests, and for compute alone.
//
// Or write the shader in fut: a `gpu fn` runs on the CPU like any function, and on the GPU through g.map (each
// element of a buffer) or frame.paint (each pixel of the frame).
//
//   gpu fn sky(uv: vec2f, t: num): vec4f { return vec4f(uv.x, uv.y, 0.5 + 0.5 * math.sin(t), 1) }
//   while present() { g.frame(0).paint(sky, [clock()]) }
//
// Or a pipeline's stages: gpu vertex fn and gpu fragment fn (g.render({vertex: vs, fragment: fs})), gpu compute(64) fn
// (g.compute({entry: f})). What they read and write comes in groups of resources, a parameter's type:
//
//   type Scene = {frame: uniform<Frame>, parts: storage<list<Part>>}
//   gpu compute(64) fn step(id: ComputeIn, s: Scene) { if id.x < s.parts.len() { s.parts[id.x].hp += 1 } }
//   var p = g.compute({entry: step, groups: [g.group({frame: g.uniform(F), parts: g.storage(data)})]})
//
// On the CPU the group is a map of the resources' values ({frame: {...}, parts: [...]}), its storage set in place.
//
// A group can hold textures and samplers too: a texture2d (or texture2d<unfilterable>) is g.texture(image), a sampler
// (or sampler<nonfiltering>) g.sampler({filter: "linear", ...}). On the CPU the texture is the image itself (gpu.image)
// and the sampler its map.
//
//   type Mat = {albedo: texture2d, smooth: sampler}
//   gpu fragment fn shade(m: Mat, f: FragmentIn): vec4f { return m.albedo.sample(m.smooth, f.coord.xy / 64) }
//   var img = gpu.image({width: 64, height: 64, format: "rgba8unorm", data: pixels})
//   var mat = g.group({albedo: g.texture(img), smooth: g.sampler({filter: "linear", address: "repeat"})})

extern gpu fn fg_error(): str
extern gpu fn fg_open(int, int, int): long
extern gpu fn fg_buffer(long, ptr, long, int): long
extern gpu fn fg_write(long, long, ptr, long)
extern gpu fn fg_writeAt(long, long, long, ptr, long)
extern gpu fn fg_copy(long, long, long, long, long, long)
extern gpu fn fg_read(long, long, ptr, long): long
extern gpu fn fg_site(long, long, str)
extern gpu fn fg_label(long, long, str)
extern gpu fn fg_shader(long, str): long
extern gpu fn fg_compute(long, long, str, str): long
extern gpu fn fg_render(long, long, str, str, str, int, str): long
extern gpu fn fg_bind(long, long, long, long, long, long, long): long
extern gpu fn fg_layout(long, str): long
extern gpu fn fg_group(long, long, str): long
extern gpu fn fg_dispatch(long, long, str, int, int, int)
extern gpu fn fg_frame(long, int): int
extern gpu fn fg_frameto(long, str, long, int): int
extern gpu fn fg_draw(long, long, str, long, int)
extern gpu fn fg_drawind(long, long, str, long, long, long)
extern gpu fn fg_present(long)
extern gpu fn fg_pixels(long, ptr): long
extern gpu fn fg_release(long)
extern gpu fn fg_texture(long, int, int, str, int): long
extern gpu fn fg_texwrite(long, long, int, ptr, long)
extern gpu fn fg_texread(long, long, int, ptr, long): long
extern gpu fn fg_sampler(long, str): long
extern gpu fn fg_features(long): str
extern gpu fn fg_immediates(long, ptr, long)
extern gpu fn fg_table(long, int, str): long

fn check(h, what) {
  if h == 0 || h == -1 { throw "{what}: {fg_error()}" }
  return h
}
fn checked(what) {
  var e = fg_error()
  if e != "" { throw "{what}: {e}" }
}

// ---- layouts: the fields of a vertex or a struct, and where each goes ----
var SIZES = {f32: 1, vec2f: 2, vec3f: 3, vec4f: 4, mat4x4f: 16}
var ALIGNS = {f32: 1, vec2f: 2, vec3f: 4, vec4f: 4, mat4x4f: 4}  // WGSL's, in floats, for uniform and storage buffers
var FORMATS = {f32: "float32", vec2f: "float32x2", vec3f: "float32x3", vec4f: "float32x4"}

// {pos: "vec2f", color: "vec3f"}: field names in the shader's order, each an f32, vec2f, vec3f, vec4f or mat4x4f.
// As a vertex the fields are packed tight (stride floats each); as a struct in a uniform or storage buffer they
// follow WGSL's alignment (size floats each, a field at structAt).
pub class Layout {
  var names
  var kinds
  var vertexAt
  var structAt
  var stride = 0
  var size = 0
  var attrs = ""
  fn init(spec: map) {
    self.names = []
    self.kinds = []
    self.vertexAt = []
    self.structAt = []
    var align = 1
    for name in spec {
      var k = spec[name]
      if !SIZES.has(k) { throw "gpu.layout(): field '{name}' is {k}: a field is f32, vec2f, vec3f, vec4f or mat4x4f" }
      var a = ALIGNS[k]
      if a > align { align = a }
      self.size = int((self.size + a - 1) / a) * a
      self.names.push(name)
      self.kinds.push(k)
      self.vertexAt.push(self.stride)
      self.structAt.push(self.size)
      self.stride += SIZES[k]
      self.size += SIZES[k]
      if FORMATS.has(k) { self.attrs += (self.attrs == "" ? "" : " ") + FORMATS[k] }
    }
    self.size = int((self.size + align - 1) / align) * align
  }
  // items (maps) as f32s: packed tight as vertices, or aligned as structs (asStruct) for a uniform or storage buffer
  fn pack(items: list, asStruct: bool): f32s {
    var each = asStruct ? self.size : self.stride
    var out = f32s(items.len() * each)
    for i in 0..items.len() {
      var item = items[i]
      for f in 0..self.names.len() {
        var v = item[self.names[f]]
        var at = i * each + (asStruct ? self.structAt[f] : self.vertexAt[f])
        var n = SIZES[self.kinds[f]]
        if n == 1 {
          try { out[at] = v } catch e { throw "[{i}].{self.names[f]} must be a number ({self.kinds[f]}), got {v}" }
        } else if n == 16 && typeOf(v) == "mat4x4f" {
          for c in 0..4 {
            var col = v[c]
            for r in 0..4 { out[at + 4 * c + r] = col[r] }
          }
        } else {
          var ok = false
          try { ok = v.len() == n } catch e { }
          if !ok { throw "[{i}].{self.names[f]} must be a list of {n} numbers ({self.kinds[f]}), got {v}" }
          for j in 0..n { out[at + j] = v[j] }
        }
      }
    }
    return out
  }
}
pub fn layout(spec: map): Layout { return Layout(spec) }

// ---- images, textures and samplers ----
fn texelBytes(format): num {
  if format == "rgba8unorm" || format == "rgba8unorm-srgb" || format == "bgra8unorm" || format == "bgra8unorm-srgb" { return 4 }
  if format == "r8unorm" { return 1 }
  if format == "rg8unorm" || format == "r16float" { return 2 }
  if format == "rgba16float" || format == "rg32float" { return 8 }
  if format == "rg16float" || format == "r32float" || format == "r32uint" || format == "depth32float" { return 4 }
  if format == "rgba32float" { return 16 }
  throw "gpu: an image's format is rgba8unorm, rgba8unorm-srgb, bgra8unorm, bgra8unorm-srgb, r8unorm, rg8unorm, rgba16float, r16float, rg16float, r32float, rg32float, rgba32float, r32uint or depth32float, not {format}"
}
fn levelSize(n: num, level: num): num {
  var s = n
  for i in 0..level { s = s > 1 ? int(s / 2) : 1 }
  return s
}
// An image: what a gpu fn's texture is on the CPU, and what g.texture uploads and Texture.image() downloads.
// {width, height, format: "rgba8unorm" (the default) | "rgba8unorm-srgb" | "r8unorm" | "rgba16float" | "r32float" | ...,
// data: level 0's texels (u8s, or any packed numbers: rows top first, packed tight), or levels: [each mip level's]}.
// Without data or levels its texels are 0.
pub fn image(o: map): map {
  var w = o.width
  var h = o.height
  if typeOf(w) != "number" || typeOf(h) != "number" || w < 1 || h < 1 || w != int(w) || h != int(h) { throw "gpu.image(): width and height are whole numbers from 1, got {w} by {h}" }
  var format = o.format || "rgba8unorm"
  var texel = texelBytes(format)
  var levels = o.levels
  if levels == nil { levels = [o.data == nil ? u8s(w * h * texel) : o.data] }
  else if o.data != nil { throw "gpu.image(): data is level 0, levels all of them: give one" }
  if typeOf(levels) != "list" || levels.len() == 0 { throw "gpu.image(): levels is a list of each mip level's texels" }
  for l in 0..levels.len() {
    var want = levelSize(w, l) * levelSize(h, l) * texel
    var got = -1
    try { got = levels[l].bytes() } catch e { }
    if got < want { throw "gpu.image(): level {l} of a {w}x{h} {format} image is {want} bytes, got {got < 0 ? typeOf(levels[l]) : "{got}"}" }
  }
  return {width: w, height: h, format: format, levels: levels}
}

// A texture on the GPU, a group's texture2d. Its texels go up with write() and come back with read() or image().
pub class Texture {
  var g
  var h = 0
  var width = 0
  var height = 0
  var format = ""
  var levels = 1
  var texel = 4
  fn init(g, o: map) {
    self.g = g
    var img = o.levels != nil || o.data != nil ? image(o) : nil
    self.width = o.width
    self.height = o.height
    self.format = o.format || "rgba8unorm"
    self.texel = texelBytes(self.format)
    self.levels = img != nil ? img.levels.len() : o.mips || 1
    self.h = check(fg_texture(g.h, self.width, self.height, self.format, self.levels), "gpu texture")
    if img != nil { for l in 0..self.levels { self.write(img.levels[l], l) } }
    if img != nil && g.recording { self.cpu = img }
    if img == nil { self.dirty = true }
  }
  var cpu  // while g records: its image, as the CPU replays it (if it was made from one)
  var dirty = false  // the GPU (or a write while g didn't record) changed it since cpu: a replay reads it back
  fn bytesAt(level: num): num { return levelSize(self.width, level) * levelSize(self.height, level) * self.texel }
  // replace a level's texels (rows top first, packed tight)
  fn write(data, level: num) {
    if level < 0 || level >= self.levels { throw "gpu texture write(): level {level} of a texture of {self.levels}" }
    var bytes = data.bytes()
    if bytes < self.bytesAt(level) { throw "gpu texture write(): level {level} is {self.bytesAt(level)} bytes, got {bytes}" }
    fg_texwrite(self.g.h, self.h, level, data, bytes)
    checked("gpu texture write")
    if !self.g.recording || self.cpu == nil || self.dirty { self.dirty = true return }
    var ls = []
    for l in 0..self.cpu.levels.len() { ls.push(l == level ? data.slice(0, data.len()) : self.cpu.levels[l]) }
    self.cpu = {width: self.width, height: self.height, format: self.format, levels: ls}
    self.g.rec.wrote(self)
  }
  // a level's texels, back from the GPU: into a new u8s, or into `into` (packed numbers of the level's size)
  fn read(level: num, into) {
    if level < 0 || level >= self.levels { throw "gpu texture read(): level {level} of a texture of {self.levels}" }
    var out = into == nil ? u8s(self.bytesAt(level)) : into
    if out.bytes() != self.bytesAt(level) { throw "gpu texture read(): level {level} is {self.bytesAt(level)} bytes, into {out.bytes()}" }
    check(fg_texread(self.g.h, self.h, level, out, out.bytes()), "gpu texture read")
    return out
  }
  // all of it, back from the GPU, as an image
  fn image(): map {
    var levels = []
    for l in 0..self.levels { levels.push(self.read(l, nil)) }
    return {width: self.width, height: self.height, format: self.format, levels: levels}
  }
  fn free() { if self.h != 0 { fg_release(self.h) self.h = 0 } }
}

fn samplerStr(d: map, k: str, dflt: str): str {
  var x = d[k]
  if x == nil { return dflt }
  if typeOf(x) != "string" { throw "gpu sampler: {k} is a string, got {typeOf(x)}" }
  return x
}
fn samplerFilter(d: map, k: str, dflt: str): num {
  var x = samplerStr(d, k, dflt)
  if x != "nearest" && x != "linear" { throw "gpu sampler: {k} is \"nearest\" or \"linear\", not \"{x}\"" }
  return x == "linear" ? 1 : 0
}
fn samplerAddress(d: map, k: str, dflt: str): num {
  var x = samplerStr(d, k, dflt)
  if x == "clamp" || x == "clamp-to-edge" { return 0 }
  if x == "repeat" { return 1 }
  if x == "mirror" || x == "mirror-repeat" { return 2 }
  throw "gpu sampler: {k} is \"clamp\", \"repeat\" or \"mirror\", not \"{x}\""
}
// A sampler on the GPU, a group's sampler: made from the map that is the sampler on the CPU
pub class Sampler {
  var g
  var h = 0
  var desc
  var filtering = false  // whether it filters (any linear filter): a sampler<nonfiltering> can't
  fn init(g, d: map) {
    self.g = g
    self.desc = d
    var all = samplerFilter(d, "filter", "nearest") == 1 ? "linear" : "nearest"
    var mag = samplerFilter(d, "mag", all)
    var min = samplerFilter(d, "min", all)
    var mip = samplerFilter(d, "mipmap", "nearest")
    var a = samplerStr(d, "address", "clamp")
    self.filtering = mag + min + mip > 0
    var lo = d.lodMin == nil ? 0 : d.lodMin
    var hi = d.lodMax == nil ? 32 : d.lodMax
    self.h = check(fg_sampler(g.h, "{mag} {min} {mip} {samplerAddress(d, "addressU", a)} {samplerAddress(d, "addressV", a)} {lo} {hi}"), "gpu sampler")
  }
  fn free() { if self.h != 0 { fg_release(self.h) self.h = 0 } }
}

// ---- buffers, pipelines, frames ----

pub class Buffer {
  var g
  var h = 0
  var bytes = 0
  var cpu  // while g records: what it holds, as the CPU replays it (each write over the ones before)
  var dirty = false  // the GPU (or a write while g didn't record) changed it since cpu: a replay reads it back
  fn init(g, data, usage: num) {  // data: f32s, u32s, i32s or u8s; or a number of bytes, all 0
    self.g = g
    if typeOf(data) == "number" {
      self.bytes = data
      self.h = check(fg_buffer(g.h, nil, data, usage), "gpu buffer")
      self.site()
      if g.recording { self.cpu = u8s(data) }
      return
    }
    self.bytes = data.bytes()
    self.h = check(fg_buffer(g.h, data, self.bytes, usage), "gpu buffer")
    self.site()
    self.keep(data)
  }
  fn site() {  // when profiling: the code that made it, so a profile can say where its data goes
    var s = profileSite()
    if s != nil { fg_site(self.g.h, self.h, s) }
  }
  // replace its contents, from the start (no more than it holds)
  fn write(data: f32s | u32s | i32s | u8s) {
    if data.bytes() > self.bytes { throw "gpu: writing {data.bytes()} bytes into a buffer of {self.bytes}" }
    fg_write(self.g.h, self.h, data, data.bytes())
    checked("gpu write")
    self.keep(data)
  }
  fn keep(data) { self.keepAt(0, data) }
  // what it holds after the CPU wrote data at byte at: while g records, the CPU's copy; else it is out of date
  fn keepAt(at: num, data) {
    if !self.g.recording { self.dirty = true return }
    if at == 0 && (self.cpu == nil || self.dirty || data.bytes() >= self.bytes) && data.bytes() == self.bytes {
      self.cpu = data.slice(0, data.len())
    } else if self.cpu != nil && !self.dirty && typeOf(self.cpu) == typeOf(data) && at % (data.bytes() / data.len()) == 0 {
      var c = self.cpu.slice(0, self.cpu.len())
      var k = at / (data.bytes() / data.len())
      for i in 0..data.len() { c[k + i] = data[i] }
      self.cpu = c
    } else {
      var c = self.cpu != nil && !self.dirty ? self.cpu.slice(0, self.cpu.len()) : self.g.rec.fromGpu(self)
      for i in 0..data.bytes() { setByteAt(c, at + i, byteAt(data, i)) }
      self.cpu = c
    }
    self.dirty = false
    self.g.rec.wrote(self)
  }
  // its contents, back from the GPU: into a new f32s, or into `into` (a buffer no bigger than this one)
  fn read(into) {
    var out = into == nil ? f32s(self.bytes / 4) : into
    check(fg_read(self.g.h, self.h, out, out.bytes()), "gpu read")
    return out
  }
  // bytes of it from `from` into dst at `to` (each a multiple of 4), on the GPU
  fn copyTo(dst: Buffer, from: num, to: num, bytes: num) {
    if from + bytes > self.bytes || to + bytes > dst.bytes { throw "gpu copyTo(): {bytes} bytes from {from} of {self.bytes} into {to} of {dst.bytes}" }
    if self.g.recording { self.g.rec.copy(self, from, dst, to, bytes) }
    fg_copy(self.g.h, self.h, from, dst.h, to, bytes)
    checked("gpu copyTo")
    dst.dirty = true
  }
  fn free() { if self.h != 0 { fg_release(self.h) self.h = 0 } }
}

// a uniform buffer holding one struct of its layout: set({field: value, ...}) writes it
pub class Uniform : Buffer {
  var layout
  fn set(values: map) {
    if self.layout == nil { throw "gpu uniform set(): this one holds bytes (write() replaces them), not a layout's struct" }
    self.write(self.layout.pack([values], true))
  }
}

// A group of resources: buffers by name, as a gpu fn's group type has them (uniform<T>: a uniform buffer, storage<T>: a
// storage one). Its bind groups are made as pipelines need them, one for each layout; it keeps the buffers it was given.
pub class Group {
  var g
  var res
  var binds  // a layout's handle -> its bind group
  fn init(g, res: map) {
    self.g = g
    self.res = {}
    self.binds = {}
    for k in res { self.res[k] = res[k] }
  }
  fn bindFor(l: map): num {
    var key = "{l.h} {l.names.join(" ")}"  // (two groups' layouts may be one, their resources in other orders)
    if !self.binds.has(key) {
      var hs = ""
      for i in 0..l.names.len() {
        var n = l.names[i]
        if !self.res.has(n) { throw "gpu: a group for {l.name} needs {l.names.join(", ")}, and this has no {n}" }
        var r = self.res[n]
        var t = l.types[i]
        if t.slice(0, 7) == "texture" {
          if !isa(r, Texture) { throw "gpu: a group's {n} is a texture (g.texture), got {typeOf(r)}" }
          if t == "texture-float" && r.format.has("32float") { throw "gpu: a group's {n} is a texture2d, which filters, and a {r.format} texture can't: texture2d<unfilterable>" }
          if (t == "texture-uint") != (r.format == "r32uint") {
            throw t == "texture-uint" ? "gpu: a group's {n} is a texture2d<u32>, an r32uint texture, got {r.format}" : "gpu: a group's {n} is a texture2d, and an r32uint texture is a texture2d<u32>"
          }
        } else if t.slice(0, 7) == "sampler" {
          if !isa(r, Sampler) { throw "gpu: a group's {n} is a sampler (g.sampler), got {typeOf(r)}" }
          if t == "sampler-nonfiltering" && r.filtering { throw "gpu: a group's {n} is a sampler<nonfiltering>, and this one has a linear filter" }
        } else if !isa(r, Buffer) && !isa(r, Uniform) { throw "gpu: a group's {n} is a gpu buffer (g.uniform, g.storage), got {typeOf(r)}" }
        hs += (hs == "" ? "" : " ") + "{r.h}"
      }
      if self.res.len() != l.names.len() + (l.table == nil ? 0 : 1) {
        for n in self.res {
          var known = n == l.table
          for m in l.names { if m == n { known = true } }
          if !known { throw "gpu: a group for {l.name} has {l.names.join(", ")}, not {n}" }
        }
      }
      self.binds[key] = check(fg_group(self.g.h, l.h, hs), "gpu group {l.name}")
    }
    return self.binds[key]
  }
  // its table of textures for pipeline p (p.table): a draw's binds' " t<the device's resource table>", or " <a bind
  // group of its textures>" (and the blank texture in each slot past them), group p.groups.len() of p
  fn tableFor(p: Pipeline): str {
    var t = p.table
    var key = t.native ? "table" : "table {t.layout}"
    if !self.binds.has(key) {
      var list = self.res[t.name]
      if typeOf(list) != "list" { throw "gpu: a group's {t.name} is a table of textures: a list of them (g.texture), got {typeOf(list)}" }
      if list.len() > t.size { throw "gpu: a group's {t.name} holds at most {t.size} textures, got {list.len()}" }
      var hs = ""
      for i in 0..list.len() {
        var x = list[i]
        if !isa(x, Texture) { throw "gpu: a group's {t.name}[{i}] is a texture (g.texture), got {typeOf(x)}" }
        if x.format == "r32uint" { throw "gpu: a group's {t.name} holds texture2ds, and {t.name}[{i}] is r32uint (a texture2d<u32>, not in a table)" }
        if t.float && x.format.has("32float") { throw "gpu: a group's {t.name} holds texture2ds, which filter, and {t.name}[{i}] is {x.format}, which can't: table<texture2d<unfilterable>, n>" }
        hs += "{x.h} "
      }
      if t.native { self.binds[key] = check(fg_table(self.g.h, t.size, hs), "gpu table {t.name}") }
      else {
        for i in list.len()..t.size + 1 { hs += "{self.g.blank().h} " }
        self.binds[key] = check(fg_group(self.g.h, t.layout, hs), "gpu table {t.name}")
      }
    }
    return t.native ? " t{self.binds[key]}" : " {self.binds[key]}"
  }
  fn free() {
    for k in self.binds { fg_release(self.binds[k]) }
    self.binds = {}
  }
  // its resources' values on the CPU, as g recorded them: a buffer's numbers, a texture's image, a sampler's map, a
  // table's images
  fn cpu(): map {
    var out = {}
    for n in self.res {
      var r = self.res[n]
      if typeOf(r) == "list" {
        out[n] = []
        for x in r {
          if x.cpu == nil { throw "gpu replay: the group's {n} holds a texture made before g.record(true), so the CPU hasn't its image" }
          out[n].push(x.cpu)
        }
        continue
      }
      out[n] = isa(r, Sampler) ? r.desc : r.cpu
      if out[n] == nil { throw "gpu replay: the group's {n} was made before g.record(true), so the CPU hasn't its contents" }
    }
    return out
  }
}

// a scene on the GPU (g.scene(s)): a group for a gpu fn's rays.RayScene (std/rays), s's words (rays.scene's) in a storage
// buffer, which rays.trace and rays.occluded walk
pub class Scene : Group {
  var scene  // rays.scene's, the one it holds (the CPU's)
  fn init(g, s: map) {
    super.init(g, {})
    self.set(s)
  }
  // the scene s from now on: of the same geometries as the one before (its key), only its instances and its top go up
  // (a scene's that moves each frame); else all of it, in a new buffer if it doesn't fit
  fn set(s: map) {
    if typeOf(s) != "map" || s.words == nil || s.key == nil { throw "gpu scene: a scene is rays.scene's (\{words, key, ...}), got {typeOf(s)}" }
    var buf = self.res.words
    var bytes = s.words.bytes()
    if buf != nil && bytes <= buf.bytes && self.scene.key == s.key {
      fg_writeAt(self.g.h, buf.h, 0, s.words, 16)
      var tail = s.words.slice(s.top * 4, s.words.len())
      fg_writeAt(self.g.h, buf.h, s.top * 16, tail, tail.bytes())
      self.scene = s
      return
    }
    if buf != nil && bytes <= buf.bytes { fg_writeAt(self.g.h, buf.h, 0, s.words, bytes) } else {
      if buf != nil {
        super.free()  // (its bind groups hold the old buffer)
        buf.free()
      }
      buf = Buffer(self.g, s.words, 9)
      self.res.words = buf
    }
    // geometries built on the GPU (rays.build(g.runner(), ...)): their words copied in there
    if s.fills != nil {
      for f in s.fills {
        var from = f.geometry.buffer
        if !isa(from, Buffer) || from.g != self.g { throw "gpu scene: a geometry built on the GPU is built by this gpu's runner (g.runner())" }
        from.copyTo(buf, 0, f.at * 16, f.geometry.size * 4)
      }
    }
    self.scene = s
  }
  override fn cpu(): map { return {words: self.scene.words} }
  override fn free() {
    super.free()
    if self.res.words != nil { self.res.words.free() }
  }
}

pub class Pipeline {
  var g
  var h = 0
  var bind = 0
  var size = 64
  var layouts  // a gpu fn's groups: [{name, names, h}], group i the i-th (nil: bind's, the shader's own layout)
  var groups   // the Groups it draws or runs with, one for each of its layouts: p.groups = [...] changes them
  var colors   // a render pipeline's fragment fn's colors, a target each (nil: a WGSL one's, not known)
  var colorTypes  // and their types: vec4f, or u32 (an r32uint target's)
  var made     // a render pipeline's fg_render args, to make it again for a pass's targets: [shader, vs, fs, attrs, flags, layouts, bind list]
  var cpu      // a gpu fns' render pipeline's: what gpuDraw takes to draw as it does ({vertex, fragment, consts, depth, blend, draw})
  var variants // a pass's targets' formats -> [its pipeline for them, and bind group]
  var immediates   // what its fns' immediate<T> is for the next draws or runs (a T): p.immediates = value sets it
  var immediate    // T's name (nil: its fns take none), the gpu fn that takes it, its size in bytes
  var immFn
  var immSize = 0
  var table  // its table of textures: {group, name, float, size, native: the device's resource table, layout: else its group's}
  var bound  // a WGSL compute pipeline's buffers (its bind list; a map's, its data)
  // the buffers it may have set on the GPU: their CPU copies out of date
  fn dirties() {
    if self.groups != nil { for gr in self.groups { if !isa(gr, Scene) { for n in gr.res { var r = gr.res[n] if isa(r, Buffer) { r.dirty = true } } } } }
    if self.bound != nil { for b in self.bound { if isa(b, Buffer) && !isa(b, Uniform) { b.dirty = true } } }
  }
  fn binds(): str { return self.bindsWith(self.bind) }
  fn bindsWith(bind: num): str {
    if self.layouts == nil { return "{bind}" }
    var n = self.groups == nil ? 0 : self.groups.len()
    if n != self.layouts.len() {
      var want = ""
      for l in self.layouts { want += (want == "" ? "" : ", ") + l.name }
      throw "gpu: this pipeline takes {self.layouts.len()} groups ({want}), and has {n}: groups: [g.group(\{...}), ...]"
    }
    var s = ""
    for i in 0..n {
      if !isa(self.groups[i], Group) && !isa(self.groups[i], Scene) { throw "gpu: a pipeline's groups are g.group(\{...})s, got {typeOf(self.groups[i])}" }
      s += (i == 0 ? "" : " ") + "{self.groups[i].bindFor(self.layouts[i])}"
    }
    if self.table != nil { s += self.groups[self.table.group].tableFor(self) }
    return s
  }
  // the pipeline and its bind group for what f draws into: made for a pass's targets the first time they're drawn
  fn on(f: Frame): list {
    if f.formats == "" {
      if self.colorTypes != nil && self.colorTypes.join(" ").has("u32") { throw "gpu draw: this pipeline's fragment fn returns a u32, which goes to an r32uint texture (g.pass), not the frame" }
      return [self.h, self.bind]
    }
    if self.colors != nil && self.colors.len() != f.targets {
      var names = self.colors.join(", ")
      throw "gpu draw: this pipeline's fragment fn returns {self.colors.len()} color{self.colors.len() == 1 ? "" : "s ({names})"}, and the pass has {f.targets} target{f.targets == 1 ? "" : "s"}"
    }
    if self.colorTypes != nil {
      var fs = f.formats.split(" ")
      for i in 0..self.colorTypes.len() {
        var whole = self.colorTypes[i] == "u32"
        if whole != (fs[i] == "r32uint") {
          var which = self.colors.len() == 1 ? "its color" : "its color {self.colors[i]}"
          throw "gpu draw: this pipeline's fragment fn returns {which} as a {self.colorTypes[i]}, and its target is {fs[i]}: a u32 goes to an r32uint target, a vec4f to the others"
        }
      }
    }
    if self.variants == nil { self.variants = {} }
    if !self.variants.has(f.formats) {
      var m = self.made
      var h = check(fg_render(self.g.h, m[0], m[1], m[2], m[3] + "|" + f.formats, m[4], m[5]), "gpu render pipeline for {f.formats}")
      self.variants[f.formats] = [h, bindings(self.g, h, m[6])]
    }
    return self.variants[f.formats]
  }
  fn free() {
    if self.bind != 0 { fg_release(self.bind) self.bind = 0 }
    if self.h != 0 { fg_release(self.h) self.h = 0 }
    if self.variants != nil {
      for k in self.variants { var v = self.variants[k] if v[1] != 0 { fg_release(v[1]) } fg_release(v[0]) }
      self.variants = nil
    }
  }
}

// What draws go into: the frame (g.frame), or textures (g.pass). Draws go into the latest one begun.
pub class Frame {
  var g
  var n = 0         // which of g's frames and passes it is
  var formats = ""  // a pass's: its targets' formats, then its depth's ("" for the frame)
  var targets = 1   // its color targets
  fn latest(what: str) {
    if self.n != self.g.frames { throw "gpu {what}: this frame is over: g.frame() and g.pass() begin another, and draws go into the latest" }
  }
  // fill the frame with f, a gpu fn (uv: vec2f, ...): vec4f run for each pixel: uv is (0, 0) at the top left and
  // (1, 1) at the bottom right, the result (r, g, b, a) from 0 to 1. f's other parameters get args. A frame's
  // paints all see the args of its last paint of f.
  fn paint(f, args: list): Frame {
    self.latest("paint")
    if self.g.recording { self.g.rec.paint(self, f, args) }
    var k = self.g.kernel(f, "paint")
    k.setArgs(args, 1)
    var p = k.p.on(self)
    fg_draw(self.g.h, p[0], k.p.bindsWith(p[1]), 0, 3)
    checked("gpu paint")
    return self
  }
  // draw count vertices from buf (nil: the vertex shader makes them from its vertex_index)
  fn draw(p: Pipeline, buf, count: num): Frame {
    self.latest("draw")
    if self.g.recording { self.g.rec.draw(self, p, buf, count, nil) }
    var v = p.on(self)
    setImmediates(p, "draw")
    fg_draw(self.g.h, v[0], p.bindsWith(v[1]), buf == nil ? 0 : buf.h, count)
    checked("gpu draw")
    p.dirties()
    return self
  }
  // draw as many vertices (and instances) as args says, a storage buffer a compute fn may have written: 4 u32s from
  // byte at, {vertices, instances, first vertex, first instance}, as WebGPU's drawIndirect reads them
  fn drawIndirect(p: Pipeline, buf, args: Buffer, at: num): Frame {
    self.latest("drawIndirect")
    if self.g.recording { self.g.rec.draw(self, p, buf, 0, [args, at]) }
    var v = p.on(self)
    setImmediates(p, "drawIndirect")
    fg_drawind(self.g.h, v[0], p.bindsWith(v[1]), buf == nil ? 0 : buf.h, args.h, at)
    checked("gpu drawIndirect")
    p.dirties()
    return self
  }
}

pub class Gpu {
  var h = 0
  var headless = false
  var width = 0
  var height = 0
  var shaders  // WGSL text -> its module, so a reloaded program asking again gets the same one
  var kernels  // the pipelines made for gpu fns
  var layouts  // a group's binding types -> its layout
  var frames = 0  // the frames and passes begun
  var recording = false  // g.record(true): the frame's work, which replay() does again on the CPU (gpuDraw, gpuDispatch)
  var draws  // (its ops)
  var rec
  var clear = 0
  var immMax = 0  // the most bytes of immediates the device takes (0: none, so a uniform stands in for them)
  var tables = false  // a render pipeline's table of textures is the device's resource table (gpu.open's bindless)
  var f16 = false  // the device has shader-f16: gpu fns may use f16 and its vectors
  var subgroups  // the device has subgroups: [their smallest size, their largest] (nil: it hasn't, or gpu.open({subgroups: false}): a compute fn's are workgroup memory, 32 each)
  var sampledMax = 16  // the most textures a shader stage may bind (a table's fallback binds its size + 1)
  var blankTex
  var builder  // its runner (g.runner())
  var parity = 0  // gpu.open({parity: n}): every nth map() also runs on the CPU, its bits compared with the GPU's
  var parityRuns = 0
  var parityLog  // by gpu fn: {file, line, checks, elements, differ, maxUlps}
  var place = "auto"  // gpu.open({place}): where map() runs f over an f32s (see onCpu)
  var placeBelow = 65536
  var cpuMaps = 0  // the map()s it ran on the CPU
  // the 1 x 1 opaque black texture in a table's empty slots, as the device's resource table's read
  fn blank(): Texture {
    if self.blankTex == nil { self.blankTex = Texture(self, {width: 1, height: 1, data: u8s([0, 0, 0, 255])}) }
    return self.blankTex
  }
  // record(true): from now on keep what each frame does on the GPU (its draws, into the frame and into passes'
  // textures, its dispatches, paints and drawIndirects, the CPU's writes between them), so replay() can do the frame
  // again on the CPU (gpuDraw, gpuDispatch) to set beside g.pixels(), and profile it
  fn record(on: bool): Gpu {
    self.recording = on
    self.rec = Recorder(self)
    self.draws = self.rec.ops
    return self
  }
  // the frame recorded last (with the passes and dispatches before it), done again on the CPU: its picture {width,
  // height, colors: [image], depth}, with passes: each pass's picture. o: nil, or {profile: true}: then also profile: a
  // report for each dispatch's and draw's fns (gpuDispatch's and gpuDraw's profile: true), and cost and shaded: the
  // frame's pixels' nodes and fragments over all its draws
  fn replay(o?): map {
    if !self.recording { throw "gpu replay(): call g.record(true) before the frame" }
    return self.rec.replay(o != nil && o.profile == true)
  }
  fn init(o: map) {
    self.shaders = {}
    self.kernels = {}
    self.layouts = {}
    self.parity = o.parity || 0
    self.parityLog = {}
    self.place = o.place || (o.parity ? "gpu" : "auto")  // (a parity check compares the GPU's maps)
    if self.place != "gpu" && self.place != "cpu" && self.place != "auto" { throw "gpu.open(): place is \"gpu\", \"cpu\" or \"auto\", got {self.place}" }
    self.placeBelow = o.placeBelow || 65536
    self.headless = o.headless == true
    self.width = o.width || 256
    self.height = o.height || 256
    self.h = check(fg_open(self.width, self.height, (self.headless ? 1 : 0) + (o.bindless == true ? 2 : 0)), "gpu.open()")
    var fs = fg_features(self.h).split(" ")
    for i in 0..fs.len() {
      if fs[i] == "immediates" && o.immediates != false { self.immMax = parseNum(fs[i + 1]) }
      if fs[i] == "tables" { self.tables = true }
      if fs[i] == "f16" { self.f16 = true }
      if fs[i] == "subgroups" && o.subgroups != false { self.subgroups = [parseNum(fs[i + 1]), parseNum(fs[i + 2])] }
      if fs[i] == "sampled" { self.sampledMax = parseNum(fs[i + 1]) }
    }
  }
  fn shader(wgsl: str): num {
    if !self.shaders.has(wgsl) { self.shaders[wgsl] = check(fg_shader(self.h, wgsl), "gpu shader") }
    return self.shaders[wgsl]
  }
  // a scene on the GPU, the group of a gpu fn's rays.RayScene: s is rays.scene's; set(s) replaces it
  fn scene(s: map): Scene { return Scene(self, s) }
  // a vertex buffer: layout.pack(items, false), or numbers of your own
  fn vertices(data: f32s | u32s | i32s | u8s): Buffer { return Buffer(self, data, 1) }
  // a storage buffer, which a draw can also read as vertices: layout.pack(items, true), or numbers of your own
  fn storage(data: f32s | u32s | i32s | u8s): Buffer { return Buffer(self, data, 9) }
  // a group of resources for a gpu fn's group type: {name: buffer | texture | sampler, ...}, one for each of its resources
  fn group(res: map): Group { return Group(self, res) }
  // a texture: an image (gpu.image's, its texels going up), or {width, height, format, mips: its number of levels}
  fn texture(o: map): Texture { return Texture(self, o) }
  // a sampler, from the map that is one on the CPU: {filter: "nearest" | "linear" (or mag and min apart), mipmap,
  // address: "clamp" | "repeat" | "mirror" (or addressU and addressV apart), lodMin, lodMax}
  fn sampler(d: map): Sampler { return Sampler(self, d) }
  // the layouts of a shader's groups (wgsl(f).groups): "" for none, and p's layouts
  fn layoutsOf(p: Pipeline, groups: list): str {
    if groups.len() == 0 { return "" }
    p.layouts = []
    var hs = ""
    for gr in groups {
      var types = ""
      var names = []
      var kinds = []
      var table = nil  // (a table takes no binding of its group: tableFor's)
      for r in gr.resources {
        if r.type.slice(0, 6) == "table-" { table = r.name continue }
        types += (types == "" ? "" : " ") + r.type
        kinds.push(r.type)
        names.push(r.name)
      }
      if !self.layouts.has(types) { self.layouts[types] = check(fg_layout(self.h, types), "gpu layout of {gr.name}") }
      p.layouts.push({name: gr.name, names: names, types: kinds, h: self.layouts[types], table: table})
      hs += (hs == "" ? "" : " ") + "{self.layouts[types]}"
    }
    return hs
  }
  // a uniform buffer holding one struct of layout
  fn uniform(layout: Layout): Uniform {
    var u = Uniform(self, f32s(layout.size < 4 ? 4 : layout.size), 4)
    u.layout = layout
    return u
  }
  // a uniform buffer holding these bytes (gpuPack(f, "G.r", value)); write() replaces them
  fn uniformOf(data: f32s | u32s | i32s | u8s): Uniform { return Uniform(self, data, 4) }
  // {shader: wgsl, entry: "main", bind: [buffers, in binding order], size: its @workgroup_size (64)}; or entry: a
  // gpu compute fn, whose WGSL comes along (after shader's, if given) and whose workgroup is its own, and groups: a
  // g.group for each group it takes, in order, and consts: its const parameters' values ({name: value}, wgslFor's);
  // label: its name in fut --profile's pass times (a gpu fn's own name otherwise, else nothing)
  fn compute(o: map): Pipeline {
    var p = Pipeline()
    p.g = self
    p.size = o.size || 64
    var src = o.shader
    var entry = o.entry || "main"
    var layouts = ""
    var lines = nil
    var info = nil
    if typeOf(o.entry) == "function" {
      info = stageOf(o.consts == nil ? wgsl(o.entry) : wgslFor(o.entry, o.consts), "compute", "compute pipeline: entry")
      src = (o.shader || "") + (self.subgroups == nil && info.emulated != nil ? info.emulated : info.wgsl)
      lines = info.lines
      entry = info.main
      p.size = info.size
      layouts = self.layoutsOf(p, info.groups)
      p.groups = o.groups
      var tb = tableOf(self, p, info.groups, [info], src, false)
      src = tb[0]
      layouts += tb[1]
      var im = immediatesOf(self, p, [info], info.groups.len() + (p.table == nil ? 0 : 1), src, o.entry)
      src = im[0]
      layouts += im[1]
    }
    var first = info == nil ? "" : enables(self, info, "compute pipeline", true)  // (before everything)
    p.h = check(fg_compute(self.h, shaderAt(self, first + src, first + (o.shader || ""), lines), entry, layouts), "gpu compute pipeline")
    p.bind = bindings(self, p.h, o.bind)
    p.bound = o.bind
    if info != nil { p.cpu = {entry: o.entry, consts: o.consts} }
    var label = o.label || (info == nil ? nil : info.name)  // (the profile's pass times: its gpu fn's name)
    if label != nil { fg_label(self.h, p.h, label) }
    return p
  }
  // {shader: wgsl, vertex: "vs", fragment: "fs", layout: its vertices' Layout (nil: no vertex buffer),
  //  bind: [buffers, in binding order], draw: "triangles" | "points" | "lines" | "strip" | "linestrip",
  //  depth: true (test z from 0 to 1), blend: true (source-over, straight alpha)}; or vertex: a gpu vertex fn and
  //  fragment: a gpu fragment fn, whose WGSL comes along (after shader's, if given), and groups: a g.group for each
  //  group they take (the vertex fn's, then the fragment fn's others); a vertex fn taking a struct of numbers and
  //  vectors gets each vertex's from the buffer draw() is given, packed tight in its fields' order; consts: their const
  //  parameters' values ({name: value}: each takes those it has; wgslFor's)
  fn render(o: map): Pipeline {
    var tops = {triangles: 0, points: 1, lines: 2, strip: 3, linestrip: 4}
    var top = o.draw || "triangles"
    if !tops.has(top) { throw "gpu render pipeline: draw is triangles, points, lines, strip or linestrip, not {top}" }
    var p = Pipeline()
    p.g = self
    var attrs = o.layout == nil ? "" : o.layout.attrs
    var frameAttrs = nil  // what its first pipeline draws into, if not the frame
    var src = o.shader
    var before = o.shader  // what comes before the gpu fns' WGSL
    var vs = o.vertex || "vs"
    var fs = o.fragment || "fs"
    var layouts = ""
    var lines = nil
    var both = nil
    var label = o.label  // its gpu fns' names, for the profile's pass times
    if typeOf(o.vertex) == "function" || typeOf(o.fragment) == "function" {
      isFn(o.vertex, "vertex", "render pipeline: vertex")
      isFn(o.fragment, "fragment", "render pipeline: fragment")
      both = o.consts == nil ? wgsl([o.vertex, o.fragment]) : wgslFor([o.vertex, o.fragment], o.consts)
      var v = stageOf(both.fns[0], "vertex", "render pipeline: vertex")
      var f = stageOf(both.fns[1], "fragment", "render pipeline: fragment")
      if f.varyings != "" && f.varyings != v.varyings { throw "gpu render pipeline: {f.name} takes {f.varyings}, and {v.name} returns {v.varyings}" }
      src = (o.shader || "") + both.wgsl
      lines = both.lines
      vs = v.main
      fs = f.main
      if v.attributes.len() > 0 {  // its vertex's values: a vertex buffer of their formats, packed tight
        var want = v.attributes.join(" ")
        if o.layout != nil && attrs != want { throw "gpu render pipeline: {v.name}'s vertex is {want}, and layout's is {attrs}" }
        attrs = want
      } else if o.layout != nil { throw "gpu render pipeline: {v.name} takes no vertex buffer (a struct of its vertex's values), and layout is one" }
      layouts = self.layoutsOf(p, both.groups)
      p.groups = o.groups
      var tb = tableOf(self, p, both.groups, [v, f], src, true)
      src = tb[0]
      layouts += tb[1]
      if p.table != nil && p.table.native { before = TABLES + (o.shader || "") }
      var im = immediatesOf(self, p, [v, f], both.groups.len() + (p.table == nil || p.table.native ? 0 : 1), src, nil)
      if im[2] == 1 { p.immFn = o.fragment } else if im[2] == 0 { p.immFn = o.vertex }
      src = im[0]
      layouts += im[1]
      p.colors = f.colors
      p.colorTypes = f.colorTypes
      if f.colorTypes.join(" ").has("u32") {  // (a u32 color goes to an r32uint target: made for those, not the frame's)
        if o.blend == true { throw "gpu render pipeline: {f.name} returns a u32, which doesn't blend: no blend" }
        frameAttrs = attrs + "|"
        for t in f.colorTypes { frameAttrs += t == "u32" ? "r32uint " : "rgba8unorm " }
        frameAttrs += "depth24plus"
      }
      p.cpu = {vertex: o.vertex, fragment: o.fragment, consts: o.consts, depth: o.depth == true, blend: o.blend == true, draw: top}
      label = o.label || "{v.name}/{f.name}"
    }
    var first = both == nil ? "" : enables(self, both, "render pipeline", false)  // (before everything)
    var shader = shaderAt(self, first + src, first + (before || ""), lines)
    var flags = tops[top] + (o.depth == true ? 8 : 0) + (o.blend == true ? 16 : 0)
    p.made = [shader, vs, fs, attrs, flags, layouts, o.bind]
    p.h = check(fg_render(self.h, shader, vs, fs, frameAttrs || attrs, flags, layouts), "gpu render pipeline")
    if label != nil { fg_label(self.h, p.h, label) }
    p.bind = bindings(self, p.h, o.bind)
    return p
  }
  // run a compute pipeline's workgroups: [x, y, z] (each up to 65535)
  fn dispatch(p: Pipeline, workgroups: list) {
    if workgroups.len() < 1 || workgroups.len() > 3 { throw "gpu dispatch(): workgroups is [x, y, z], 1 to 3 of them" }
    var w = [1, 1, 1]
    for i in 0..workgroups.len() { w[i] = workgroups[i] }
    for x in w { if typeOf(x) != "number" || x < 0 || x > 65535 || x != floor(x) { throw "gpu dispatch(): each of workgroups is a whole number to 65535, got {x}" } }
    if self.recording { self.rec.dispatch(p, w) }
    setImmediates(p, "dispatch")
    fg_dispatch(self.h, p.h, p.binds(), w[0], w[1], w[2])
    checked("gpu dispatch")
    p.dirties()
    if self.recording { self.rec.dispatched(p) }
  }
  // a storage buffer of bytes, all 0
  fn zeros(bytes: num): Buffer { return Buffer(self, bytes, 9) }
  // the runner rays.build builds geometries on here: rays.build(g.runner(), d), their words staying on the GPU
  fn runner(): Runner {
    if self.builder == nil { self.builder = Runner(self) }
    return self.builder
  }
  // run a compute pipeline over n items: ceil(n / size) workgroups
  fn run(p: Pipeline, n: num) {
    var groups = int((n + p.size - 1) / p.size)
    if groups > 65535 { throw "gpu run(): {n} items is {groups} workgroups, more than 65535 (a bigger @workgroup_size?)" }
    if self.recording { self.rec.dispatch(p, [groups, 1, 1]) }
    setImmediates(p, "run")
    fg_dispatch(self.h, p.h, p.binds(), groups, 1, 1)
    checked("gpu run")
    p.dirties()
    if self.recording { self.rec.dispatched(p) }
  }
  // begin a frame cleared to 0xRRGGBB; present() shows it (or pixels(), headless)
  fn frame(rgb: num): Frame {
    if self.recording { self.rec.frame(rgb) self.draws = self.rec.ops }
    check(fg_frame(self.h, rgb), "gpu frame")
    if self.headless && self.frames > 0 { frameMark() }  // (the last frame ended: a window's present() says so)
    self.frames += 1
    var f = Frame()
    f.g = self
    f.n = self.frames
    return f
  }
  // begin a pass that draws into textures instead of the frame, until the next g.frame() or g.pass(): {target: a
  // texture, or targets: [textures] for a fragment fn returning a struct of colors (a target each, in order), depth: a
  // depth32float texture (nil: a depth buffer of its own), clear: 0xRRGGBB (0 if nil), or keep: true to draw over what
  // they hold}. Their level 0, all one size. Then a group can sample them.
  fn pass(o: map): Frame {
    if o.target != nil && o.targets != nil { throw "gpu pass(): target or targets, not both" }
    var ts = o.targets != nil ? o.targets : o.target != nil ? [o.target] : []
    if typeOf(ts) != "list" || ts.len() == 0 { throw "gpu pass(): give it target: a texture, or targets: [textures]" }
    var hs = ""
    var formats = ""
    for i in 0..ts.len() {
      if !isa(ts[i], Texture) { throw "gpu pass(): target {i} is a texture (g.texture), got {typeOf(ts[i])}" }
      hs += (i == 0 ? "" : " ") + "{ts[i].h}"
      formats += "{ts[i].format} "
    }
    if o.depth != nil && !isa(o.depth, Texture) { throw "gpu pass(): depth is a depth32float texture (g.texture), got {typeOf(o.depth)}" }
    formats += o.depth == nil ? "depth24plus" : o.depth.format
    var rgb = o.keep == true ? -1 : o.clear == nil ? 0 : o.clear
    if self.recording { self.rec.beginPass(ts, o.depth, rgb, formats) self.draws = self.rec.ops }
    check(fg_frameto(self.h, hs, o.depth == nil ? 0 : o.depth.h, rgb), "gpu pass")
    for t in ts { t.dirty = true }
    if o.depth != nil { o.depth.dirty = true }
    self.frames += 1
    var f = Frame()
    f.g = self
    f.n = self.frames
    f.formats = formats
    f.targets = ts.len()
    return f
  }
  // f, a gpu fn (x: T, ...): T, applied to each element of data on the GPU, in place. T is num, vec2f or vec4f (an
  // element is that many numbers of data); f's other parameters get args, the same for every element. data is a
  // storage Buffer, which stays on the GPU, or an f32s, which goes there and back.
  fn map(f, data, args: list) {
    var k = self.kernel(f, "map")
    if typeOf(data) == "f32s" && self.onCpu(k, data.len()) {
      gpuMap(f, data, args, nil)
      self.cpuMaps += 1
      profileCount("gpu.mapsOnCpu", 1)
      return
    }
    var check = false
    if self.parity > 0 {
      check = self.parityRuns % self.parity == 0
      self.parityRuns += 1
    }
    var before = nil
    if check { before = isa(data, Buffer) ? data.read(nil) : data.slice(0, data.len()) }
    if isa(data, Buffer) {
      k.map(data, args)
      if check { self.parityCheck(f, k, before, data.read(nil), args) }
      return
    }
    if typeOf(data) != "f32s" { throw "gpu map(): data is a storage Buffer or an f32s, got {typeOf(data)}" }
    var buf = self.storage(data)
    k.map(buf, args)
    buf.read(data)
    buf.free()
    if check { self.parityCheck(f, k, before, data, args) }
  }
  // whether map() runs f over an f32s of n numbers on the CPU (gpuMap: in gangs, on the cores) rather than sending
  // it to the GPU and back: gpu.open({place: "cpu"}) always; {place: "auto"} (the default, but with parity: n) where f
  // is exact (wgsl(f).exact: the same bits on both) and n is below placeBelow (65536 by default), where the trip
  // costs more than the work, and no frame is being recorded (g.record); {place: "gpu"} never. A Buffer's map stays
  // on the GPU. Not timing but f, n and the options decide, so a replay places it the same.
  fn onCpu(k: Kernel, n: num): bool {
    return self.place == "cpu" || self.place == "auto" && !self.recording && k.info.exact == "exact" && n < self.placeBelow
  }
  // gpu.open({parity: n})'s check of a map(): f run on the CPU (exact f32, as gpuDispatch runs it) over before, each
  // element's bits beside after's (the GPU's); parityLog[f's name] adds it up, and fut --profile gets a record of it
  fn parityCheck(f, k: Kernel, before: f32s, after: f32s, args: list) {
    var each = k.each
    var n = floor(before.len() / each)
    var differ = 0
    var worst = 0
    var far = 0  // the largest difference
    for i in 0..n {
      var x = each == 1 ? before[i] : each == 2 ? vec2f(before[2 * i], before[2 * i + 1]) : vec4f(before[4 * i], before[4 * i + 1], before[4 * i + 2], before[4 * i + 3])
      var y = callWith(f, x, args)
      for c in 0..each {
        var want = each == 1 ? y : y[c]
        var got = after[i * each + c]
        var u = ulpsApart(want, got)
        if u > 0 { differ += 1 }
        if u > worst { worst = u }
        var d = want > got ? want - got : got - want
        if u > 0 && d == d && d > far { far = d }
      }
    }
    var name = k.info.name
    if !self.parityLog.has(name) { self.parityLog[name] = {file: k.info.file, line: k.info.line, checks: 0, elements: 0, differ: 0, maxUlps: 0, maxDiff: 0} }
    var log = self.parityLog[name]
    log.checks += 1
    log.elements += n * each
    log.differ += differ
    if worst > log.maxUlps { log.maxUlps = worst }
    if far > log.maxDiff { log.maxDiff = far }
    profileRecord({type: "parity", file: k.info.file, name: name, line: k.info.line, elements: n * each, differ: differ, maxUlps: worst, maxDiff: far})
  }
  // the pipeline for a gpu fn, made once: "map" (see map) or "paint" (see Frame.paint)
  fn kernel(f, how: str) {
    var info = wgsl(f)
    var key = how + " " + info.wgsl
    if !self.kernels.has(key) { self.kernels[key] = Kernel(self, info, how) }
    return self.kernels[key]
  }
  // headless: the frame as u8s, 4 per pixel (r, g, b, a), rows top first
  fn pixels(): u8s {
    var out = u8s(self.width * self.height * 4)
    check(fg_pixels(self.h, out), "gpu pixels")
    return out
  }
}

// f(x, ...args) on the CPU
fn callWith(f, x, a: list) {
  var n = a.len()
  if n == 0 { return f(x) }
  if n == 1 { return f(x, a[0]) }
  if n == 2 { return f(x, a[0], a[1]) }
  if n == 3 { return f(x, a[0], a[1], a[2]) }
  if n == 4 { return f(x, a[0], a[1], a[2], a[3]) }
  if n == 5 { return f(x, a[0], a[1], a[2], a[3], a[4]) }
  return f(x, a[0], a[1], a[2], a[3], a[4], a[5])
}
gpu fn bitsOf(x: num): u32 { return f32Bits(x) }
// how many f32s apart a and b are (0: the same bits, or -0 and 0, or both NaN)
fn ulpsApart(a, b) {
  if a != a || b != b { return a != a && b != b ? 0 : 4294967296 }
  var x = bitsOf(a)
  var y = bitsOf(b)
  var ox = x >= 2147483648 ? 4294967296 - x : x + 2147483648
  var oy = y >= 2147483648 ? 4294967296 - y : y + 2147483648
  return ox > oy ? ox - oy : oy - ox
}

// A gpu fn's pipeline: f's WGSL (wgsl(f)) inside a compute shader (map) or a fragment shader over the whole frame
// (paint), its parameters after the first in a uniform (Args).
class Kernel {
  var g
  var info
  var p
  var args  // the Layout of f's other parameters (nil: it has none)
  var u
  var each = 1
  var binds  // map: a buffer's handle -> its bind group
  fn init(g, info: map, how: str) {
    self.g = g
    self.info = info
    self.binds = {}
    var name = info.name
    var first = 0
    if how == "map" {
      var t = info.types.len() > 0 ? info.types[0] : "none"
      var each = {f32: 1, vec2f: 2, vec4f: 4}
      if !each.has(t) || info.result != t {
        throw "gpu map(): {name} takes and returns num, vec2f or vec4f (each element of the data), not ({t}): {info.result}"
      }
      self.each = each[t]
      first = 1
    } else {
      if info.types.len() == 0 || info.types[0] != "vec2f" || info.result != "vec4f" {
        throw "gpu paint(): {name} takes uv: vec2f (and more) and returns a vec4f color"
      }
      first = 1
    }
    var spec = {}
    var call = ""
    for i in first..info.names.len() {
      if !{f32: 1, vec2f: 1, vec3f: 1, vec4f: 1}.has(info.types[i]) { throw "gpu {how}(): {name}'s parameter {info.names[i]} is a {info.types[i]}: the GPU takes f32 and vector args" }
      spec[info.names[i]] = info.types[i]
      call += ", args.{info.names[i]}"
    }
    var argsDecl = ""
    if spec.len() > 0 {
      self.args = layout(spec)
      argsDecl = "struct Args \{"
      for n in spec { argsDecl += " {n}: {spec[n]}," }
      argsDecl += " }\n@group(0) @binding({how == "map" ? 1 : 0}) var<uniform> args: Args;\n"
      self.u = g.uniform(self.args)
    }
    var wgsl = enables(g, info, how + "()", false) + info.wgsl + argsDecl
    if how == "map" {
      var t = info.types[0]
      wgsl += "@group(0) @binding(0) var<storage, read_write> data: array<{t}>;
@compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id: vec3u) \{
  if (id.x < arrayLength(&data)) \{ data[id.x] = {info.entry}(data[id.x]{call}); }
}
"
      self.p = g.compute({shader: wgsl, bind: [], label: info.name})
    } else {
      wgsl += "struct Out \{ @builtin(position) pos: vec4f, @location(0) uv: vec2f }
@vertex fn vs(@builtin(vertex_index) i: u32) -> Out \{
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  var o: Out;
  o.pos = vec4f(p * 2.0 - 1.0, 0.0, 1.0);
  o.uv = vec2f(p.x, 1.0 - p.y);
  return o;
}
@fragment fn fs(o: Out) -> @location(0) vec4f \{ return {info.entry}(o.uv{call}); }
"
      self.p = g.render({shader: wgsl, bind: self.u == nil ? [] : [self.u], label: info.name})
    }
  }
  fn setArgs(args: list, first: num) {
    var n = self.info.names.len() - first
    if args.len() != n { throw "gpu: {self.info.name} takes {n} args after its first parameter, got {args.len()}" }
    if n == 0 { return }
    var values = {}
    for i in 0..n { values[self.info.names[first + i]] = args[i] }
    try { self.u.set(values) } catch e { throw "gpu: args of {self.info.name}: {e}" }
  }
  fn map(buf: Buffer, args: list) {
    self.setArgs(args, 1)
    var key = "{buf.h}"
    if !self.binds.has(key) { self.binds[key] = bindings(self.g, self.p.h, self.u == nil ? [buf] : [buf, self.u]) }
    self.p.bind = self.binds[key]
    self.p.bound = [buf]
    self.g.run(self.p, buf.bytes / 4 / self.each)
  }
}

// g.shader(src), a compile error's lines (L:C: ...) said also where in the gpu fns they came from: lines is wgsl's (its
// lines' sources), after before's
fn shaderAt(g, src, before, lines) {
  if lines == nil { return g.shader(src) }
  try { return g.shader(src) } catch e {
    var skip = before == nil ? 0 : before.split("\n").len() - 1
    var out = []
    for l in "{e}".split("\n") {
      var at = l.find("gpu shader: ") == 0 ? 12 : 0
      var colon = l.slice(at, l.len()).find(":")
      var n = colon > 0 ? parseNum(l.slice(at, at + colon)) : nil
      var i = n == nil ? -1 : n - 1 - skip
      out.push(i >= 0 && i < lines.len() && lines[i] != nil ? "{l} ({lines[i]})" : l)
    }
    throw out.join("\n")
  }
}
fn isFn(f, stage, what) {
  if typeOf(f) != "function" { throw "gpu {what} is a gpu {stage} fn, got {typeOf(f)}" }
}
// the enable lines info's WGSL needs (wgsl(f).enables), which a shader has first, if the device has what they enable;
// subgroups where it hasn't them: none, a compute entry's WGSL being wgsl(f).emulated (emulates: such an entry's)
fn enables(g, info, what, emulates): str {
  var e = info.enables || ""
  if e.find("f16") >= 0 && !g.f16 { throw "gpu {what}: its gpu fns use f16, and this device hasn't shader-f16 (g.f16 is false)" }
  if e.find("subgroups") >= 0 && g.subgroups == nil {
    if !emulates { throw "gpu {what}: its gpu fns use subgroups, and this device hasn't them (g.subgroups is nil): only a compute entry's subgroups are made of workgroup memory" }
    e = e.find("f16") >= 0 ? "enable f16;\n" : ""
  }
  return e
}
// info, wgsl(f) of an entry point, of the stage a pipeline wants
fn stageOf(info, stage, what) {
  if info.stage != stage { throw "gpu {what}: {info.name} is {info.stage == nil ? "a plain gpu fn" : "a gpu " + info.stage + " fn"}, not a gpu {stage} fn" }
  return info
}

// std/rays' builders' way onto the GPU (rays.build(g.runner(), d)): buffers of words, and their gpu compute fns run as
// pipelines made once each, over n invocations (a 2D grid of workgroups past 65535 of them; Args' stride the grid's
// width)
pub class Runner {
  var g
  var pipes
  fn init(g) {
    self.g = g
    self.pipes = {}
  }
  fn zeros(words: num): Buffer { return self.g.zeros(4 * (words < 1 ? 1 : words)) }
  fn upload(data): Buffer { return self.g.storage(data.len() == 0 ? u32s(1) : data) }
  fn run(name: str, f, n: num, groups: list, args: map) {
    if n == 0 { return }
    if !self.pipes.has(name) { self.pipes[name] = self.g.compute({entry: f}) }
    var p = self.pipes[name]
    var size = p.size
    var wgs = int((n + size - 1) / size)
    var x = wgs < 65535 ? wgs : 65535
    var im = {n: n, stride: size * x, a: 0, b: 0, c: 0, d: 0, e: 0, f: 0}
    for k in args.keys() { im[k] = args[k] }
    var gs = []
    for m in groups { gs.push(self.g.group(m)) }
    p.groups = gs
    p.immediates = im
    self.g.dispatch(p, [x, int((wgs + x - 1) / x), 1])
    for gr in gs { gr.free() }
  }
  fn read(b: Buffer, at: num, words: num): u32s {
    if at == 0 { return b.read(u32s(words)) }
    var t = self.g.zeros(4 * words)
    b.copyTo(t, 4 * at, 0, 4 * words)
    var out = t.read(u32s(words))
    t.free()
    return out
  }
  fn write(b: Buffer, at: num, data: u32s) {
    fg_writeAt(self.g.h, b.h, 4 * at, data, data.bytes())
    checked("gpu write")
    b.keepAt(4 * at, data)
  }
  fn free(b: Buffer) { b.free() }
  fn local(b) { return nil }
}

// the bytes of its immediates, set for the draw or run about to go
fn setImmediates(p: Pipeline, what: str) {
  if p.immSize == 0 { return }
  if p.immediates == nil { throw "gpu {what}: this pipeline's fns take an immediate<{p.immediate}>: set p.immediates = \{...} first" }
  var b
  try { b = gpuPack(p.immFn, "immediate", p.immediates) } catch e { throw "gpu {what}: immediates: {e}" }
  fg_immediates(p.g.h, b, b.bytes())
}
// the immediate<T> of a pipeline's entry points (infos, wgsl's): [its WGSL, its layouts' "i<bytes>" (the device's
// immediates) or "u<bytes>" (a uniform after its groups, ngroups, standing in for them), which info takes it (-1: none)]
fn immediatesOf(g, p: Pipeline, infos: list, ngroups: num, src: str, f): list {
  var at = -1
  for i in 0..infos.len() {
    var t = infos[i].immediate
    if t == nil { continue }
    if at >= 0 && t != infos[at].immediate { throw "gpu pipeline: {infos[at].name} takes immediate<{infos[at].immediate}>, and {infos[i].name} immediate<{t}>: its stages share one" }
    if at < 0 { at = i }
  }
  if at < 0 { return [src, "", -1] }
  p.immediate = infos[at].immediate
  p.immSize = infos[at].immediateSize
  if f != nil { p.immFn = f }
  if p.immSize <= g.immMax { return [src, " i{p.immSize}", at] }
  if p.immSize > 256 { throw "gpu pipeline: immediate<{p.immediate}> is {p.immSize} bytes, and immediates are at most 256" }
  var decl = "var<immediate> fut_immediate: "
  var k = src.find(decl)
  return [src.slice(0, k) + "@group({ngroups}) @binding(0) var<uniform> fut_immediate: " + src.slice(k + decl.len(), src.len()), " u{p.immSize}", at]
}
// A pipeline's table of textures (wgsl's groups' resource of type table-*), whose texture methods its fns call as
// fut_table_<method>(index, ...): [its WGSL with those helpers, its layouts' "r" (the device's resource table, a render
// pipeline's where it has them) or " <the layout of a group of its textures>" (after its groups)]
var TABLES = "enable chromium_experimental_resource_table;\n"
fn tableOf(g, p: Pipeline, groups: list, infos: list, src: str, render: bool): list {
  for gi in 0..groups.len() {
    for r in groups[gi].resources {
      if r.type.slice(0, 6) != "table-" { continue }
      var ops = {}
      for info in infos { if info.tableOps != nil { for o in info.tableOps { ops[o] = true } } }
      p.table = {group: gi, name: r.name, float: r.type == "table-float", size: r.size, native: g.tables && render}
      if p.table.native { return [TABLES + src + tableWgsl(p.table, ops, 0), " r"] }
      var others = 0  // (the pipeline's other textures: a stage may bind at most g.sampledMax)
      for x in groups { for o in x.resources { if o.type.slice(0, 8) == "texture-" { others += 1 } } }
      if r.size + 1 + others > g.sampledMax {
        var fits = g.sampledMax - 1 - others
        var with = others == 0 ? "" : ", with its {others} other texture{others == 1 ? "" : "s"}"
        throw "gpu: {groups[gi].name}.{r.name}, a table of {r.size} textures, binds {r.size + 1} where the device has no resource tables (one a slot, and a blank one){with}: past the {g.sampledMax} textures this device lets a stage bind. Make it table<..., {fits < 1 ? 1 : fits}> or smaller, or use gpu.open(\{bindless: true}) on a device with resource tables"
      }
      var types = ""
      for i in 0..r.size + 1 { types += (i == 0 ? "" : " ") + (p.table.float ? "texture-float" : "texture-unfilterable") }
      if !g.layouts.has(types) { g.layouts[types] = check(fg_layout(g.h, types), "gpu layout of table {r.name}") }
      p.table.layout = g.layouts[types]
      return [src + tableWgsl(p.table, ops, groups.len()), " {p.table.layout}"]
    }
  }
  return [src, ""]
}
// the helpers a table's texture methods are (ops: wgsl's tableOps, "sample Pics_smooth": fut_table_sample__Pics_smooth,
// reading that sampler): each reads the index's texture, from the device's resource table (getResource), or by a switch
// over the table's group's textures (group), the slots past them a blank one; there a sample's level comes from its
// uv's derivatives, taken before the switch, as a sample's would be
fn tableWgsl(t: map, ops: map, group: num): str {
  var heads = {sample: "uv: vec2f) -> vec4f", sampleLevel: "uv: vec2f, l: f32) -> vec4f",
               sampleBias: "uv: vec2f, b: f32) -> vec4f", sampleGrad: "uv: vec2f, dx: vec2f, dy: vec2f) -> vec4f",
               load: "x: u32, y: u32, l: u32) -> vec4f", width: "l: u32) -> u32", height: "l: u32) -> u32", levels: ") -> u32"}
  var out = ""
  if !t.native {
    for k in 0..t.size { out += "@group({group}) @binding({k}) var fut_table_{k}: texture_2d<f32>;\n" }
    out += "@group({group}) @binding({t.size}) var fut_table_none: texture_2d<f32>;\n"
  }
  for key in ops {
    var parts = key.split(" ")
    var op = parts[0]
    var s = parts.len() > 1 ? parts[1] : ""
    out += "fn fut_table_{op}{s == "" ? "" : "__" + s}(i: u32{heads[op] == ") -> u32" ? "" : ", "}{heads[op]} \{\n"
    if t.native { out += "  return {tableCall(op, "getResource<texture_2d<f32>>(i)", s, true)};\n}\n" continue }
    if op == "sample" || op == "sampleBias" { out += "  let gx = dpdx(uv);\n  let gy = dpdy(uv);\n" }
    out += "  switch i \{\n"
    for k in 0..t.size { out += "    case {k}u: \{ return {tableCall(op, "fut_table_{k}", s, false)}; }\n" }
    out += "    default: \{ return {tableCall(op, "fut_table_none", s, false)}; }\n  }\n}\n"
  }
  return out
}
fn tableCall(op: str, x: str, s: str, native: bool): str {
  if op == "sample" { return native ? "textureSample({x}, {s}, uv)" : "textureSampleGrad({x}, {s}, uv, gx, gy)" }
  if op == "sampleBias" { return native ? "textureSampleBias({x}, {s}, uv, b)" : "textureSampleGrad({x}, {s}, uv, gx * exp2(b), gy * exp2(b))" }
  if op == "sampleLevel" { return "textureSampleLevel({x}, {s}, uv, l)" }
  if op == "sampleGrad" { return "textureSampleGrad({x}, {s}, uv, dx, dy)" }
  if op == "load" { return "textureLoad({x}, vec2u(x, y), l)" }
  if op == "width" { return "textureDimensions({x}, l).x" }
  if op == "height" { return "textureDimensions({x}, l).y" }
  return "textureNumLevels({x})"
}
fn bindings(g, pipeline: num, list) {
  if list == nil || list.len() == 0 { return 0 }
  if list.len() > 5 { throw "gpu: at most 5 bindings (got {list.len()})" }
  var h = [0, 0, 0, 0, 0]
  for i in 0..list.len() { h[i] = list[i].h }
  return check(fg_bind(g.h, pipeline, h[0], h[1], h[2], h[3], h[4]), "gpu bind group")
}

// g.record(true)'s log: what each frame did on the GPU, which replay() does again on the CPU. A frame's log is the
// passes and dispatches before its g.frame(), the frame and its draws; the CPU's writes go in as they happen. A buffer or
// texture's contents go in where it is first used: its CPU copy, or (one the GPU changed since: dirty) read back from the
// GPU then. What a WGSL pipeline does can't run on the CPU: a WGSL dispatch's buffers are read back after it, and a pass
// a WGSL pipeline drew into, its textures after it (each a wait for the GPU, while recording).
class Recorder {
  var g
  var ops
  var seen    // a resource's key -> true: what it holds is in ops (or a pass of ops makes it)
  var framed = false  // ops holds a frame
  var cut = -1  // where the next frame's work starts, if a pass or dispatch came after the frame's draws
  var pass      // the pass being recorded
  fn init(g) {
    self.g = g
    self.ops = []
    self.seen = {}
  }
  fn key(r): str { return isa(r, Texture) ? "t{r.h}" : "b{r.h}" }
  // a pass or dispatch: after the frame's draws, the next frame's work begins (unless another draw into the frame follows)
  fn between() {
    if self.framed && self.cut < 0 {
      self.cut = self.ops.len()
      self.seen = {}  // (its resources noted afresh where it first uses them)
    }
  }
  // r (a Buffer or Texture) as ops have it: its key, what it holds noted where it is first used
  fn use(r): str {
    var k = self.key(r)
    if !self.seen.has(k) {
      if r.cpu == nil || r.dirty { self.readBack(r) } else { self.ops.push({op: "data", key: k, value: r.cpu}) }
      self.seen[k] = true
    }
    return k
  }
  // what r holds on the GPU now
  fn fromGpu(r) {
    if isa(r, Texture) {
      if r.format == "depth32float" { throw "gpu replay: a depth texture the GPU drew isn't read back: draw it in the replay (a pass of the frame recorded)" }
      return r.image()
    }
    return r.read(r.cpu != nil ? r.cpu.slice(0, r.cpu.len()) : u8s(r.bytes))
  }
  fn readBack(r) {
    var v = self.fromGpu(r)
    if self.g.recording { r.cpu = v r.dirty = false }
    self.ops.push({op: "data", key: self.key(r), value: v, gpu: true})
    self.seen[self.key(r)] = true
  }
  // a CPU write: what r holds from here on (r.cpu, after it)
  fn wrote(r) { var k = self.key(r) if self.seen.has(k) { self.ops.push({op: "data", key: k, value: r.cpu}) } }
  fn group(gr): map {  // a group's resources: keys to look up as the replay has them then (or values)
    if isa(gr, Scene) { return {fixed: gr.cpu()} }
    var out = {}
    for n in gr.res {
      var r = gr.res[n]
      if typeOf(r) == "list" {
        var ks = []
        for x in r { ks.push(self.use(x)) }
        out[n] = {keys: ks}
      } else if isa(r, Sampler) { out[n] = {value: r.desc} } else { out[n] = {key: self.use(r)} }
    }
    return out
  }
  fn groups(p: Pipeline): list {
    var gs = []
    if p.groups != nil { for gr in p.groups { gs.push(self.group(gr)) } }
    return gs
  }
  fn frame(rgb: num) {
    self.endPass()
    if self.framed {  // the last frame's log ends: this one's holds what came after its draws
      self.ops = self.cut >= 0 ? self.ops.slice(self.cut, self.ops.len()) : []
      if self.cut < 0 { self.seen = {} }
    }
    self.cut = -1
    self.ops.push({op: "frame", clear: rgb, width: self.g.width, height: self.g.height})
    self.framed = true
  }
  fn beginPass(ts: list, depth, rgb: num, formats: str) {
    self.endPass()
    self.between()
    var keys = []
    for t in ts {
      if rgb == -1 { keys.push(self.use(t)) } else {
        keys.push(self.key(t))
        self.seen[self.key(t)] = true
      }
    }
    var dk = nil
    if depth != nil {
      dk = rgb == -1 ? self.use(depth) : self.key(depth)
      self.seen[dk] = true
    }
    var fs = formats.split(" ")
    self.pass = {op: "pass", targets: keys, textures: ts, depth: dk, clear: rgb, width: ts[0].width, height: ts[0].height, formats: fs.slice(0, fs.len() - 1), gpu: false}
    self.ops.push(self.pass)
  }
  fn endPass() {
    var p = self.pass
    if p == nil { return }
    self.pass = nil
    if p.gpu { for t in p.textures { self.readBack(t) } }  // (a WGSL pipeline drew there: the GPU's)
  }
  fn draw(f: Frame, p: Pipeline, buf, count: num, indirect) {
    if f.formats == "" { self.cut = -1 }  // (a draw into the frame: what came before is the frame's)
    if p.cpu == nil {
      if f.formats == "" { self.ops.push({op: "error", error: "a WGSL pipeline isn't replayed into the frame (into a pass's textures it is: read back from the GPU)"}) }
      else if self.pass != nil { self.pass.gpu = true }
      return
    }
    var o = {op: "draw", p: p.cpu, groups: self.groups(p), count: count}
    if buf != nil { o.vertices = self.use(buf) }
    if indirect != nil { o.indirect = {key: self.use(indirect[0]), at: indirect[1]} }
    if p.immSize > 0 { o.immediates = p.immediates }
    self.ops.push(o)
  }
  fn paint(f: Frame, fun, args: list) {
    if f.formats == "" { self.cut = -1 }
    self.ops.push({op: "paint", f: fun, args: args.slice(0, args.len())})
  }
  fn dispatch(p: Pipeline, w: list) {
    self.between()
    if p.cpu == nil { return }  // (a WGSL one's buffers: read back after it, dispatched())
    var o = {op: "dispatch", f: p.cpu.entry, consts: p.cpu.consts, groups: self.groups(p), workgroups: w}
    if p.immSize > 0 { o.immediates = p.immediates }
    self.ops.push(o)
  }
  fn dispatched(p: Pipeline) {
    if p.cpu != nil || p.bound == nil { return }
    for b in p.bound { if isa(b, Buffer) && !isa(b, Uniform) { self.readBack(b) } }
  }
  fn copy(src: Buffer, from: num, dst: Buffer, to: num, bytes: num) {
    self.between()
    self.ops.push({op: "copy", from: self.use(src), at: from, to: self.use(dst), into: to, bytes: bytes})
  }

  fn replay(profile: bool): map { return Replay(profile).run(self.ops) }
}
// a replay of a Recorder's ops on the CPU: what each resource holds as it goes (state, by key), the pictures drawn into
class Replay {
  var profile = false
  var state
  var frame  // the frame's picture
  var pic    // what draws go into: the frame's picture, or the pass's
  var pass
  var passes
  var reports
  var cost
  var shaded
  fn init(profile: bool) {
    self.profile = profile
    self.state = {}
    self.passes = []
    self.reports = []
  }
  fn look(k: str) {
    if !self.state.has(k) { throw "gpu replay(): {k} has no contents (made before g.record(true)?)" }
    return self.state[k]
  }
  fn groupsOf(gs: list): list {
    var out = []
    for gr in gs {
      if gr.fixed != nil { out.push(gr.fixed) continue }
      var m = {}
      for n in gr {
        var r = gr[n]
        if r.keys != nil {
          var l = []
          for k in r.keys { l.push(self.look(k)) }
          m[n] = l
        } else if r.key != nil { m[n] = self.look(r.key) } else { m[n] = r.value }
      }
      out.push(m)
    }
    return out
  }
  fn endPass() {
    var p = self.pass
    if p == nil { return }
    if !p.gpu {
      for i in 0..p.targets.len() { self.state[p.targets[i]] = self.pic.colors[i] }
      if p.depth != nil { self.state[p.depth] = image({width: p.width, height: p.height, format: "depth32float", data: self.pic.depth}) }
      self.passes.push(self.pic)
    }
    self.pass = nil
    self.pic = self.frame
  }
  fn run(ops: list): map {
    for i in 0..ops.len() { self.step(i, ops[i]) }
    self.endPass()
    var out = self.frame != nil ? self.frame : self.passes.len() > 0 ? self.passes[self.passes.len() - 1] : nil
    if out == nil { throw "gpu replay(): nothing drawn since g.record(true)" }
    out.passes = self.passes
    if self.profile {
      out.profile = self.reports
      if self.cost != nil {
        out.cost = self.cost
        out.shaded = self.shaded
      }
      for r in self.reports {
        for stage in ["compute", "vertex", "fragment"] {
          var x = r[stage]
          if x != nil { profileRecord({type: "gpuReplay", op: r.op, kind: r.kind, stage: stage, name: x.name, file: x.file, line: x.line, invocations: x.invocations, nodes: x.nodes, laneFill: x.laneFill, gathers: x.gathers, lines: x.lines, loops: x.loops}) }
        }
      }
    }
    return out
  }
  fn step(i: num, op: map) {
    var kind = op.op
    if kind == "data" {
      self.state[op.key] = copied(op.value)
      return
    }
    if kind == "error" { throw "gpu replay(): {op.error}" }
    if kind == "frame" {
      self.endPass()
      self.frame = gpuDraw({width: op.width, height: op.height, clear: op.clear})
      self.pic = self.frame
      if self.profile {
        self.cost = f32s(op.width * op.height)
        self.shaded = u32s(op.width * op.height)
      }
      return
    }
    if kind == "pass" {
      self.endPass()
      self.pass = op
      if op.gpu {
        self.pic = nil
        return
      }
      if op.clear == -1 {
        var cs = []
        for k in op.targets { cs.push(self.look(k)) }
        var depth = op.depth != nil ? f32s(self.look(op.depth).levels[0]) : f32s(op.width * op.height)
        if op.depth == nil { depth.fill(1) }
        self.pic = {width: op.width, height: op.height, colors: cs, depth: depth}
      } else {
        self.pic = gpuDraw({width: op.width, height: op.height, targets: op.formats, clear: op.clear})
      }
      return
    }
    if kind == "copy" {
      var a = self.look(op.from)
      var b = self.look(op.to)
      for j in 0..op.bytes { setByteAt(b, op.into + j, byteAt(a, op.at + j)) }
      return
    }
    if kind == "dispatch" {
      var r = gpuDispatch(op.f, {workgroups: op.workgroups, groups: self.groupsOf(op.groups), consts: op.consts, immediates: op.immediates, profile: self.profile})
      if self.profile { self.reports.push({op: i, kind: "dispatch", compute: r}) }
      return
    }
    if self.pass != nil && self.pass.gpu { return }  // (the GPU's textures, read back after it)
    if self.pic == nil { throw "gpu replay(): a draw before its frame or pass (g.record(true) came between them?)" }
    if kind == "paint" {
      paintOn(self.pic, op.f, op.args)
      return
    }
    var d = {}  // a draw
    for k in op.p { d[k] = op.p[k] }
    d.groups = self.groupsOf(op.groups)
    d.count = op.count
    d.into = self.pic
    d.profile = self.profile
    if op.vertices != nil { d.vertices = self.look(op.vertices) }
    if op.immediates != nil { d.immediates = op.immediates }
    if op.indirect != nil {
      var b = self.look(op.indirect.key)
      var at = op.indirect.at
      d.count = wordAt(b, at)
      d.instances = wordAt(b, at + 4)
      d.first = wordAt(b, at + 8)
      d.firstInstance = wordAt(b, at + 12)
    }
    self.pic = gpuDraw(d)
    if self.pass == nil { self.frame = self.pic }
    if self.profile {
      var pr = self.pic.profile
      self.reports.push({op: i, kind: "draw", into: self.pass == nil ? "frame" : "pass", vertex: pr.vertex, fragment: pr.fragment, fragments: pr.fragments, helpers: pr.helpers})
      if self.pass == nil {
        self.cost = self.cost + pr.cost
        for j in 0..self.shaded.len() { self.shaded[j] += pr.shaded[j] }
      }
    }
  }
}
// a copy of a recorded value (a replay sets them in place): packed numbers, an image, or a fixed one as it is
fn copied(v) {
  var t = typeOf(v)
  if t == "f32s" || t == "u32s" || t == "i32s" || t == "u8s" { return v.slice(0, v.len()) }
  if t == "map" && v.levels != nil {
    var ls = []
    for l in v.levels { ls.push(l.slice(0, l.len())) }
    return {width: v.width, height: v.height, format: v.format, levels: ls}
  }
  return v
}
// paint(f, args) on the CPU: f(uv, ...args) for each pixel's center, into an rgba8unorm or bgra8unorm picture's first color
fn paintOn(pic: map, f, args: list) {
  var im = pic.colors[0]
  if im.format != "rgba8unorm" && im.format != "bgra8unorm" { throw "gpu replay(): paint() into {im.format} isn't replayed (rgba8unorm and bgra8unorm are)" }
  var px = im.levels[0]
  var w = im.width
  var h = im.height
  var swap = im.format == "bgra8unorm"
  for y in 0..h {
    for x in 0..w {
      var c = callWith(f, vec2f((x + 0.5) / w, (y + 0.5) / h), args)
      var at = (y * w + x) * 4
      for k in 0..4 {
        var v = c[swap && k != 3 ? 2 - k : k]
        v = v != v || v < 0 ? 0 : v > 1 ? 1 : v
        px[at + k] = floor(v * 255 + 0.5)
      }
    }
  }
}
// byte i of packed numbers x (little-endian, as the GPU has them), and setting it
fn byteAt(x, i: num): num {
  var t = typeOf(x)
  if t == "u8s" { return x[i] }
  var k = floor(i / 4)
  var w = t == "f32s" ? f32Bits(x[k]) : t == "i32s" && x[k] < 0 ? x[k] + 4294967296 : x[k]
  return floor(w / SHIFTS[i % 4]) % 256
}
fn setByteAt(x, i: num, v: num) {
  var t = typeOf(x)
  if t == "u8s" { x[i] = v return }
  var k = floor(i / 4)
  var w = t == "f32s" ? f32Bits(x[k]) : t == "i32s" && x[k] < 0 ? x[k] + 4294967296 : x[k]
  var s = SHIFTS[i % 4]
  w = w - (floor(w / s) % 256) * s + v * s
  if t == "f32s" { x[k] = f32FromBits(w) } else if t == "i32s" { x[k] = w >= 2147483648 ? w - 4294967296 : w } else { x[k] = w }
}
var SHIFTS = [1, 256, 65536, 16777216]
// the u32 at byte at of packed numbers x
fn wordAt(x, at: num): num {
  if typeOf(x) == "u32s" && at % 4 == 0 { return x[at / 4] }
  return byteAt(x, at) + byteAt(x, at + 1) * 256 + byteAt(x, at + 2) * 65536 + byteAt(x, at + 3) * 16777216
}

var opened = {}
// the GPU: on the window (open it with window(w, h) first), or {headless: true, width, height} (256 x 256 by
// default); immediates: false to have a uniform stand in for immediates where the device has them; subgroups: false
// to make a compute fn's subgroups of workgroup memory (as where it hasn't them); bindless: true for
// the device's resource tables where it has them (Dawn's, experimental), for a render pipeline's table of textures;
// place: "auto" (the default) runs map() over a small f32s on the CPU where its fn is exact, "cpu" always, "gpu"
// never (Gpu.onCpu).
// Opening it again, as a reloaded program does, gives the same one.
pub fn open(opts): Gpu {
  var o = opts || {}
  var key = "{o.headless == true} {o.width} {o.height} {o.immediates != false} {o.bindless == true} {o.subgroups != false} {o.parity || 0} {o.place || (o.parity ? "gpu" : "auto")} {o.placeBelow || 65536}"
  if !opened.has(key) { opened[key] = Gpu(o) }
  return opened[key]
}

