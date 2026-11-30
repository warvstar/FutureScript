// zod schemas as plain fut, for convert mode. A schema expression is read into data (read: a node per schema, as
// zod builds it), then written out as fut: the checks it makes (Gen: a function per named schema, zod's issues and
// messages) and its JSON Schema (jsonOf, written as a literal). tools/ts/shims/zod.fut, checked against zod, is the
// reference for both: what's here follows it.
// A node: {kind, checks, desc} and by kind: inner (optional nullable default), value (default), element (array),
// shape ([key, node] pairs, in order), options (enum literal: the values; du: the object nodes), discriminator,
// keyType valueType (record); a named schema is {kind: "ref", name, mod, target}.

var SAFE = 9007199254740991
pub var URL_SRC = "^([a-zA-Z][a-zA-Z0-9+.-]*):(//)?([^\\s/?#]*)[^\\s]*$"
pub var EMAIL_SRC = "^(?!\\.)(?!.*\\.\\.)([A-Za-z0-9_'+\\-\\.]*)[A-Za-z0-9_+-]@([A-Za-z0-9][A-Za-z0-9\\-]*\\.)+[A-Za-z]\{2,\}$"
pub var BASE64_SRC = "^$|^(?:[0-9a-zA-Z+/]\{4\})*(?:(?:[0-9a-zA-Z+/]\{2\}==)|(?:[0-9a-zA-Z+/]\{3\}=))?$"

fn node(kind: str): map { return {kind: kind, checks: [], desc: nil} }
// A named schema's own copy (zod copies a schema to add a check or change it).
fn copyOf(n: map): map {
  var s = real(n)
  var c = {}
  for k in s.keys() { c[k] = s[k] }
  c.checks = s.checks.slice(0, len(s.checks))
  return c
}
pub fn real(n: map): map { return n.kind == "ref" ? n.target : n }
pub fn descOf(n: map): any { return real(n).desc }
fn wrap(kind: str, base: map): map { var w = node(kind) w.inner = base w.desc = descOf(base) return w }
pub fn isOptional(n: map): bool {
  var s = real(n)
  var k = s.kind
  return k == "optional" || k == "default" || (k == "nullable" && isOptional(s.inner))
}

// ---- reading a schema expression

// The schema e (in module mod) builds, or nil if it isn't one this reads. cx: {resolve(name, mod): {name, mod, init}
// | nil (a top-level const), irOf(c): the schema node of const c | nil}.
pub fn read(e: map, mod: str, cx: map): any {
  var k = e.k
  if k == "Paren" || k == "As" || k == "NonNull" { return read(e.e, mod, cx) }
  if k == "Ident" {
    var c = cx.resolve(e.name, mod)
    if c == nil { return nil }
    var t = cx.irOf(c)
    if t == nil { return nil }
    return {kind: "ref", name: c.name, mod: c.mod, target: t, checks: [], desc: nil}
  }
  if k != "Call" || e.callee.k != "Member" { return nil }
  for a in e.args { if a.k == "Spread" { return nil } }
  var recv = e.callee.e
  if recv.k == "Ident" && recv.name == "z" { return zfn(e.callee.name, e.args, mod, cx) }
  var base = read(recv, mod, cx)
  if base == nil { return nil }
  return method(base, e.callee.name, e.args, mod, cx)
}
fn zfn(name: str, args: list, mod: str, cx: map): any {
  var a0 = len(args) > 0 ? args[0] : nil
  if name == "string" { return node("string") }
  if name == "number" { return node("number") }
  if name == "int" { var n = node("number") n.checks.push({k: "int", msg: nil}) return n }
  if name == "boolean" { return node("boolean") }
  if name == "any" || name == "unknown" { return node("any") }
  if name == "never" { return node("never") }
  if name == "url" || name == "email" || name == "base64" { return method(node("string"), name, args, mod, cx) }
  if name == "literal" {
    var l = a0 == nil ? nil : lit(a0)
    if l == nil || typeOf(l.v) == "list" || typeOf(l.v) == "map" { return nil }
    var n = node("literal")
    n.options = [l.v]
    return n
  }
  if name == "enum" {
    var vs = a0 == nil ? nil : strs(a0, mod, cx, 0)
    if vs == nil { return nil }
    var n = node("enum")
    n.options = vs
    return n
  }
  if name == "array" {
    var el = a0 == nil ? nil : read(a0, mod, cx)
    if el == nil { return nil }
    var n = node("array")
    n.element = el
    return n
  }
  if name == "object" {
    var shape = a0 == nil ? [] : shapeOf(a0, mod, cx, 0)
    if shape == nil { return nil }
    var n = node("object")
    n.shape = shape
    return n
  }
  if name == "record" && len(args) >= 1 {
    var kt = len(args) == 1 ? node("string") : read(a0, mod, cx)
    var vt = read(args[len(args) - 1], mod, cx)
    if kt == nil || vt == nil { return nil }
    var n = node("record")
    n.keyType = kt
    n.valueType = vt
    return n
  }
  if name == "discriminatedUnion" && len(args) == 2 && a0.k == "Str" && args[1].k == "Arr" {
    var opts = []
    for x in args[1].items {
      var o = x == nil ? nil : read(x, mod, cx)
      if o == nil || real(o).kind != "object" || tagValues(real(o), a0.v) == nil { return nil }
      opts.push(o)
    }
    var n = node("du")
    n.discriminator = a0.v
    n.options = opts
    return n
  }
  if (name == "optional" || name == "nullable") && a0 != nil {
    var inner = read(a0, mod, cx)
    return inner == nil ? nil : wrap(name, inner)
  }
  return nil
}
// The values an object option's discriminator field takes (its literal or enum), or nil.
pub fn tagValues(o: map, key: str): any {
  for pair in o.shape {
    if pair[0] != key { continue }
    var t = real(pair[1])
    while t.has("inner") && t.inner != nil { t = real(t.inner) }
    return t.kind == "literal" || t.kind == "enum" ? t.options : nil
  }
  return nil
}
fn method(base: map, name: str, args: list, mod: str, cx: map): any {
  var a0 = len(args) > 0 ? args[0] : nil
  if name == "optional" || name == "nullable" { return wrap(name, base) }
  if name == "nullish" { return wrap("optional", wrap("nullable", base)) }
  if (name == "default" || name == "prefault") && a0 != nil {
    var l = lit(a0)
    if l == nil { return nil }
    var w = wrap("default", base)
    w.value = l.v
    return w
  }
  if name == "describe" && a0 != nil && a0.k == "Str" { var c = copyOf(base) c.desc = a0.v return c }
  if name == "array" && len(args) == 0 { var n = node("array") n.element = base return n }
  var kind = real(base).kind
  // checks
  var ch = nil
  var m1 = msgOf(len(args) > 1 ? args[1] : nil)
  var m0 = msgOf(a0)
  if name == "min" || name == "max" || name == "length" || name == "gte" || name == "gt" || name == "lte" || name == "lt" {
    var l = a0 == nil ? nil : lit(a0)
    if l == nil || typeOf(l.v) != "number" || m1 == nil { return nil }
    var k = name
    if kind == "number" && name == "min" { k = "gte" }
    if kind == "number" && name == "max" { k = "lte" }
    ch = {k: k, n: l.v, msg: m1.m}
  }
  else if name == "nonempty" && m0 != nil { ch = {k: "min", n: 1, msg: m0.m} }
  else if (name == "positive" || name == "nonnegative" || name == "negative" || name == "nonpositive") && m0 != nil {
    ch = {k: name == "positive" ? "gt" : name == "nonnegative" ? "gte" : name == "negative" ? "lt" : "lte", n: 0, msg: m0.m}
  }
  else if name == "int" && m0 != nil { ch = {k: "int", msg: m0.m} }
  else if name == "finite" { return copyOf(base) }
  else if name == "trim" || name == "toLowerCase" || name == "toUpperCase" { ch = {k: name == "trim" ? "trim" : name == "toLowerCase" ? "lower" : "upper"} }
  else if name == "regex" && a0 != nil && a0.k == "Regex" && m1 != nil { ch = {k: "regex", src: a0.pattern, flags: a0.flags, msg: m1.m} }
  else if (name == "startsWith" || name == "endsWith" || name == "includes") && a0 != nil && a0.k == "Str" && m1 != nil {
    ch = {k: name == "startsWith" ? "starts_with" : name == "endsWith" ? "ends_with" : "includes", t: a0.v, msg: m1.m}
  }
  else if name == "url" {
    var proto = nil
    if a0 != nil && a0.k == "Obj" {
      for pr in a0.props { if pr.kind == "init" && pr.key != nil && pr.key.v == "protocol" { if pr.value.k != "Regex" { return nil } proto = {src: pr.value.pattern, flags: pr.value.flags} } }
    }
    if m0 == nil { return nil }
    ch = {k: "url", protocol: proto, msg: m0.m}
  }
  else if (name == "email" || name == "base64") && m0 != nil { ch = {k: name, msg: m0.m} }
  else if name == "refine" && a0 != nil && a0.k == "Fn" && len(args) <= 2 {
    var p = len(args) > 1 ? args[1] : nil
    var msg = msgOf(p)
    if msg == nil { return nil }
    var path = nil
    if p != nil && p.k == "Obj" {
      for pr in p.props {
        if pr.kind == "init" && pr.key != nil && pr.key.v == "path" {
          path = strs(pr.value, mod, cx, 0)
          if path == nil { return nil }
        }
      }
    }
    ch = {k: "refine", f: a0, mod: mod, msg: msg.m, path: path}
  }
  if ch != nil { var c = copyOf(base) c.checks.push(ch) return c }
  // objects
  if kind != "object" { return nil }
  if (name == "extend" || name == "safeExtend") && a0 != nil {
    var more = shapeOf(a0, mod, cx, 0)
    if more == nil { return nil }
    var c = copyOf(base)
    c.shape = c.shape.slice(0, len(c.shape))
    for pair in more { put(c.shape, pair[0], pair[1]) }
    return c
  }
  if name == "merge" && a0 != nil {
    var o = read(a0, mod, cx)
    if o == nil || real(o).kind != "object" { return nil }
    var c = copyOf(base)
    c.shape = c.shape.slice(0, len(c.shape))
    for pair in real(o).shape { put(c.shape, pair[0], pair[1]) }
    return c
  }
  if (name == "pick" || name == "omit") && a0 != nil && a0.k == "Obj" {
    var keys = {}
    for pr in a0.props { if pr.kind != "init" || pr.key == nil { return nil } keys[pr.key.v] = true }
    var c = copyOf(base)
    c.shape = []
    for pair in real(base).shape { if keys.has(pair[0]) == (name == "pick") { c.shape.push(pair) } }
    return c
  }
  if (name == "partial" || name == "required") && len(args) == 0 {
    var c = copyOf(base)
    c.shape = []
    for pair in real(base).shape {
      var f = pair[1]
      if name == "partial" { f = wrap("optional", f) } else if real(f).kind == "optional" { f = real(f).inner }
      c.shape.push([pair[0], f])
    }
    return c
  }
  if name == "strip" { return copyOf(base) }
  return nil
}
// key's place in shape (a later one replaces it there, as in a JS object), else at the end.
fn put(shape: list, key: str, n: map) {
  for i in 0..len(shape) { if shape[i][0] == key { shape[i] = [key, n] return } }
  shape.push([key, n])
}
// An object's fields: {k: schema, ...} (spreads of other such objects in it), a const holding one, X.shape, or
// Object.fromEntries(KEYS.map((k) => [k, schema])). nil if e isn't one.
pub fn shapeOf(e: map, mod: str, cx: map, depth: num): any {
  if depth > 16 { return nil }
  var k = e.k
  if k == "Paren" || k == "As" || k == "NonNull" { return shapeOf(e.e, mod, cx, depth + 1) }
  if k == "Ident" {
    var c = cx.resolve(e.name, mod)
    return c == nil ? nil : shapeOf(c.init, c.mod, cx, depth + 1)
  }
  if k == "Member" && e.name == "shape" {
    var o = read(e.e, mod, cx)
    return o == nil || real(o).kind != "object" ? nil : real(o).shape.slice(0, len(real(o).shape))
  }
  if k == "Obj" {
    var shape = []
    for pr in e.props {
      if pr.kind == "spread" {
        var more = shapeOf(pr.value, mod, cx, depth + 1)
        if more == nil { return nil }
        for pair in more { put(shape, pair[0], pair[1]) }
        continue
      }
      if pr.kind != "init" || pr.key == nil || !(pr.key.k == "Name" || pr.key.k == "Str") { return nil }
      var n = read(pr.value, mod, cx)
      if n == nil { return nil }
      put(shape, pr.key.v, n)
    }
    return shape
  }
  // Object.fromEntries(KEYS.map((k) => [k, schema]))
  if k == "Call" && e.callee.k == "Member" && e.callee.e.k == "Ident" && e.callee.e.name == "Object" && e.callee.name == "fromEntries" && len(e.args) == 1 {
    var m = e.args[0]
    if m.k != "Call" || m.callee.k != "Member" || m.callee.name != "map" || len(m.args) != 1 || m.args[0].k != "Fn" { return nil }
    var keys = strs(m.callee.e, mod, cx, 0)
    var f = m.args[0]
    if keys == nil || len(f.params) != 1 || f.params[0].target.k != "Ident" || !f.body.has("expr") { return nil }
    var r = f.body.body[0].e
    if r.k != "Arr" || len(r.items) != 2 || r.items[0].k != "Ident" || r.items[0].name != f.params[0].target.name { return nil }
    var n = read(r.items[1], mod, cx)
    if n == nil { return nil }
    var shape = []
    for key in keys { shape.push([key, n]) }
    return shape
  }
  return nil
}
// A list of strings: ["a", "b"] (as const), or a const holding one.
fn strs(e: map, mod: str, cx: map, depth: num): any {
  if depth > 16 { return nil }
  if e.k == "Paren" || e.k == "As" { return strs(e.e, mod, cx, depth + 1) }
  if e.k == "Ident" {
    var c = cx.resolve(e.name, mod)
    return c == nil ? nil : strs(c.init, c.mod, cx, depth + 1)
  }
  if e.k != "Arr" { return nil }
  var out = []
  for x in e.items { if x == nil || x.k != "Str" { return nil } out.push(x.v) }
  return out
}
// A literal's value: {v}, or nil if e isn't one (strings, numbers, booleans, null, and lists and objects of them).
fn lit(e: map): any {
  var k = e.k
  if k == "Paren" || k == "As" { return lit(e.e) }
  if k == "Str" || k == "Num" || k == "Bool" { return {v: e.v} }
  if k == "Null" || (k == "Ident" && e.name == "undefined") { return {v: nil} }
  if k == "Tpl" && len(e.exprs) == 0 { return {v: e.quasis[0]} }
  if k == "Unary" && e.op == "-" && e.e.k == "Num" { return {v: -e.e.v} }
  if k == "Arr" {
    var out = []
    for x in e.items { var l = x == nil ? nil : lit(x) if l == nil { return nil } out.push(l.v) }
    return {v: out}
  }
  if k == "Obj" {
    var out = {}
    for pr in e.props {
      if pr.kind != "init" || pr.key == nil || !(pr.key.k == "Name" || pr.key.k == "Str") { return nil }
      var l = lit(pr.value)
      if l == nil { return nil }
      out[pr.key.v] = l.v
    }
    return {v: out}
  }
  return nil
}
// A check's own message: {m} (nil: zod's), from "text" or {message: "text"} / {error: "text"}; nil if unreadable.
fn msgOf(p: any): any {
  if p == nil { return {m: nil} }
  if p.k == "Str" { return {m: p.v} }
  if p.k != "Obj" { return nil }
  var m = nil
  for pr in p.props {
    if pr.kind != "init" || pr.key == nil { return nil }
    var key = pr.key.v
    if key == "message" || key == "error" { if pr.value.k != "Str" { return nil } m = pr.value.v }
    else if key != "path" && key != "protocol" { return nil }
  }
  return {m: m}
}

// ---- JSON Schema (draft 2020-12), as zod's toJSONSchema writes it; io "input" or "output"

pub fn jsonOf(n: map, io: str, top: bool): map {
  var out = {}
  if top { out["$schema"] = "https://json-schema.org/draft/2020-12/schema" }
  var k = n.kind
  if k == "ref" { return merged(out, jsonOf(n.target, io, false)) }
  var own = n.desc != nil && (!n.has("inner") || n.inner == nil || descOf(n.inner) != n.desc)
  if k == "optional" {
    if own { out.description = n.desc }
    out = merged(out, jsonOf(n.inner, io, false))
  }
  else if k == "default" {
    out.default = n.value
    if own { out.description = n.desc }
    out = merged(out, jsonOf(n.inner, io, false))
  }
  else if k == "nullable" {
    var j = jsonOf(n.inner, io, false)
    if len(j) == 1 && j.has("type") && typeOf(j.type) == "string" { out.type = [j.type, "null"] }
    else { out.anyOf = [j, {type: "null"}] }
  }
  else if k == "string" {
    out.type = "string"
    var bag = {}
    for ch in n.checks {
      if ch.k == "min" || ch.k == "length" { bag.minLength = ch.n }
      if ch.k == "max" || ch.k == "length" { bag.maxLength = ch.n }
      if ch.k == "regex" { bag.pattern = ch.src }
      if ch.k == "url" { bag.format = "uri" }
      if ch.k == "email" { bag.format = "email" bag.pattern = EMAIL_SRC }
      if ch.k == "base64" { bag.format = "base64" bag.contentEncoding = "base64" bag.pattern = BASE64_SRC }
    }
    for key in ["minLength", "maxLength", "format", "contentEncoding", "pattern"] { if bag.has(key) { out[key] = bag[key] } }
  }
  else if k == "number" {
    var isInt = false
    var lo = nil
    var hi = nil
    for ch in n.checks {
      if ch.k == "int" { isInt = true }
      if ch.k == "gte" || ch.k == "gt" { lo = ch }
      if ch.k == "lte" || ch.k == "lt" { hi = ch }
    }
    out.type = isInt ? "integer" : "number"
    if lo != nil { out[lo.k == "gte" ? "minimum" : "exclusiveMinimum"] = lo.n } else if isInt { out.minimum = -SAFE }
    if hi != nil { out[hi.k == "lte" ? "maximum" : "exclusiveMaximum"] = hi.n } else if isInt { out.maximum = SAFE }
  }
  else if k == "boolean" { out.type = "boolean" }
  else if k == "enum" || k == "literal" {
    var allStr = true
    var allNum = true
    for o in n.options { if typeOf(o) != "string" { allStr = false } if typeOf(o) != "number" { allNum = false } }
    if allStr { out.type = "string" } else if allNum { out.type = "number" }
    if k == "literal" && len(n.options) == 1 { out["const"] = n.options[0] } else { out["enum"] = n.options }
  }
  else if k == "array" {
    for ch in n.checks {
      if ch.k == "min" || ch.k == "length" { out.minItems = ch.n }
      if ch.k == "max" || ch.k == "length" { out.maxItems = ch.n }
    }
    out.type = "array"
    out.items = jsonOf(n.element, io, false)
  }
  else if k == "object" {
    out.type = "object"
    var props = {}
    var req = []
    for pair in n.shape {
      props[pair[0]] = jsonOf(pair[1], io, false)
      var optional = io == "input" ? isOptional(pair[1]) : real(pair[1]).kind == "optional"
      if !optional { req.push(pair[0]) }
    }
    out.properties = props
    if len(req) > 0 { out.required = req }
    if io == "output" { out.additionalProperties = false }
  }
  else if k == "record" {
    out.type = "object"
    out.propertyNames = jsonOf(n.keyType, io, false)
    out.additionalProperties = jsonOf(n.valueType, io, false)
  }
  else if k == "du" {
    var xs = []
    for o in n.options { xs.push(jsonOf(o, io, false)) }
    out.oneOf = xs
  }
  else if k == "never" { out["not"] = {} }
  if n.desc != nil && !(k == "optional" || k == "default") { out.description = n.desc }
  return out
}
fn merged(a: map, b: map): map {
  for k in b.keys() { if k != "$schema" { a[k] = b[k] } }
  return a
}

// ---- values as fut literals

// v as fut source: one line if it fits in width, else a line per item, indented from ind.
pub fn literal(v: any, ind: str, width: num): str {
  var t = typeOf(v)
  if t == "nil" { return "nil" }
  if t == "string" { return quote(v) }
  if t == "number" { return numText(v) }
  if t == "bool" { return v ? "true" : "false" }
  var items = []
  var inner = ind + "  "
  if t == "list" { for x in v { items.push(literal(x, inner, width)) } }
  else { for k in v.keys() { items.push(keyText(k) + ": " + literal(v[k], inner, width)) } }
  var a = t == "list" ? "[" : "\{"
  var b = t == "list" ? "]" : "\}"
  var one = a + items.join(", ") + b
  if ind.len() + one.len() <= width && !one.has("\n") { return one }
  // again, the items one line each (each laid out for its own indentation)
  items = []
  if t == "list" { for x in v { items.push(literal(x, inner, width)) } }
  else { for k in v.keys() { items.push(keyText(k) + ": " + literal(v[k], inner, width)) } }
  return a + "\n" + inner + items.join(",\n" + inner) + "\n" + ind + b
}
fn keyText(k: str): str { return ident(k) && !reserved.has(k) ? k : quote(k) }
var reserved = {"fn": true, "nil": true, "true": true, "false": true, "self": true, "in": true, "enum": true, "const": true,
  "not": true, "default": true, "match": true}
pub fn ident(s: str): bool {
  if s == "" { return false }
  for i in 0..s.len() {
    var c = s.byte(i)
    if !((c >= 97 && c <= 122) || (c >= 65 && c <= 90) || c == 95 || (i > 0 && c >= 48 && c <= 57)) { return false }
  }
  return true
}
pub fn quote(s: str): str {
  var out = ["\""]
  var a = 0
  for i in 0..s.len() {
    var c = s.byte(i)
    var e = c == 34 ? "\\\"" : c == 92 ? "\\\\" : c == 123 ? "\\\{" : c == 125 ? "\\\}" : c == 10 ? "\\n" : c == 9 ? "\\t" : c == 13 ? "\\r" : ""
    if e != "" { out.push(s.slice(a, i)) out.push(e) a = i + 1 }
  }
  out.push(s.slice(a, s.len()))
  out.push("\"")
  return out.join("")
}
fn numText(v: num): str { return str(v) }
// JSON's text of v (for messages: zod quotes values as JSON.stringify does).
fn jsonText(v: any): str { return json(v) }

// ---- the checks, as fut

// Writes a named schema's check function: fn check<Name>(v, has, at, ctx): the value as the schema gives it back,
// its issues pushed to ctx.issues. has: v is there (an object's key that's missing isn't; zod's undefined), at: v's
// path. cx: {checkFn(ref node): the function's name for another named schema, pattern(src, flags): the name of a
// compiled regex, rule(check): the name of a refine's function, std(package): note an import}.
pub class Gen {
  var cx: map = {}
  var lines: list = []
  var ind: str = "  "
  var names: map = {}
  var ctx: str = "ctx"
  fn init(cx: map, reserved: map) {
    self.cx = cx
    for k in ["v", "has", "at", "ctx", "len", "typeOf", "floor", "str", "json", "print", "regex", "strings", "lists", "js"] { self.names[k] = true }
    for k in reserved.keys() { self.names[k] = true }
  }
  fn put(s: str) { self.lines.push(self.ind + s) }
  fn open(s: str) { self.put(s + " \{") self.ind = self.ind + "  " }
  fn mid(s: str) { self.ind = self.ind.slice(2, self.ind.len()) self.put("\} " + s + " \{") self.ind = self.ind + "  " }
  fn close() { self.ind = self.ind.slice(2, self.ind.len()) self.put("\}") }
  fn fresh(base: str): str {
    var n = base
    var i = 2
    while self.names.has(n) { n = base + str(i) i += 1 }
    self.names[n] = true
    return n
  }
  // The body: checks v (has, at: the parameters), leaving the result in v.
  fn body(n: map): str {
    self.gen(n, "v", "has", {base: "at", segs: []})
    return self.lines.join("\n")
  }
  fn path(at: map): str {
    if len(at.segs) == 0 { return at.base }
    if at.base == "[]" { return "[" + at.segs.join(", ") + "]" }
    return "[..." + at.base + ", " + at.segs.join(", ") + "]"
  }
  fn sub(at: map, seg: str): map { return {base: at.base, segs: at.segs + [seg]} }
  fn issue(fields: str, stops: bool) { self.put("zodIssue(" + self.ctx + ", \{" + fields + "\}, " + (stops ? "true" : "false") + ")") }
  fn typeIssue(expected: str, v: str, has: str, at: map) {
    self.put("zodType(" + quote(expected) + ", " + v + ", " + has + ", " + self.path(at) + ", " + self.ctx + ")")
  }
  // Writes the checks of n on the value in var v (has: the text saying it's there), leaving the result in v.
  fn gen(n: map, v: str, has: str, at: map) {
    var k = n.kind
    if k == "ref" {
      self.put(v + " = " + self.cx.checkFn(n) + "(" + v + ", " + has + ", " + self.path(at) + ", " + self.ctx + ")")
      return
    }
    if k == "optional" {
      if has == "true" { self.gen(n.inner, v, has, at) return }
      self.open("if " + has)
      self.gen(n.inner, v, "true", at)
      self.close()
      return
    }
    if k == "nullable" {
      self.open(has == "true" ? "if " + v + " != nil" : "if " + v + " != nil || !" + has)
      self.gen(n.inner, v, has, at)
      self.close()
      return
    }
    if k == "default" {
      if has == "true" { self.gen(n.inner, v, has, at) return }
      self.open("if !" + has)
      self.put(v + " = " + literal(n.value, self.ind, 100))
      self.mid("else")
      self.gen(n.inner, v, "true", at)
      self.close()
      return
    }
    if k == "any" {
      // (in an object, zod's any and unknown still want the key there)
      if has != "true" {
        self.open("if !" + has)
        self.issue("code: \"invalid_type\", expected: \"nonoptional\", path: " + self.path(at) + ", message: \"Invalid input: expected nonoptional, received undefined\"", true)
        self.close()
      }
      return
    }
    if k == "never" { self.typeIssue("never", v, has, at) return }
    if k == "enum" || k == "literal" {
      var conds = []
      var vals = []
      for o in n.options { conds.push(v + " != " + literal(o, "", 1000)) vals.push(jsonText(o)) }
      var cond = conds.join(" && ")
      if len(n.options) > 4 { self.cx.std("lists") cond = "!lists.contains(" + literal(n.options, "", 1000) + ", " + v + ")" }
      var msg = len(vals) == 1 ? "Invalid input: expected " + vals[0] : "Invalid option: expected one of " + vals.join("|")
      self.open("if " + cond)
      self.issue("code: \"invalid_value\", values: " + literal(n.options, "", 1000) + ", path: " + self.path(at) + ", message: " + quote(msg), true)
      self.close()
      return
    }
    if k == "string" || k == "number" || k == "boolean" {
      var bad = k == "string" ? "typeOf(" + v + ") != \"string\"" : k == "boolean" ? "typeOf(" + v + ") != \"bool\"" : "!zodNumber(" + v + ")"
      if len(n.checks) == 0 {
        self.open("if " + bad)
        self.typeIssue(k, v, has, at)
        self.close()
        return
      }
      self.open("if " + bad)
      self.typeIssue(k, v, has, at)
      self.sizes(n, v, at)
      self.mid("else")
      self.checks(n, v, at, nil, nil)
      self.close()
      return
    }
    if k == "object" { self.object(n, v, has, at) return }
    if k == "array" {
      self.open("if typeOf(" + v + ") != \"list\"")
      self.typeIssue("array", v, has, at)
      self.sizes(n, v, at)
      // too long: that is all it says (zod reads none of it)
      for ch in n.checks {
        if ch.k != "min" && ch.k != "max" && ch.k != "length" { break }
        if ch.k == "min" { continue }
        var nt = numText(ch.n)
        var exact = ch.k == "length"
        self.mid("else if len(" + v + ") > " + nt)
        self.put("zodStop(" + self.ctx + ", \{origin: \"array\", code: \"too_big\", maximum: " + nt + ", inclusive: true, " + (exact ? "exact: true, " : "") + "path: " + self.path(at) + ", message: " + quote(ch.msg ?? "Too big: expected array to have " + (exact ? "exactly " : "<=") + nt + " items") + "\})")
      }
      self.mid("else")
      var sized = false
      var other = false
      for ch in n.checks { if ch.k == "min" || ch.k == "max" || ch.k == "length" { sized = true } else { other = true } }
      var stops = other ? self.fresh("stops") : nil
      var hard = sized ? self.fresh("hard") : nil
      if stops != nil { self.put("var " + stops + " = " + self.ctx + ".stops") }
      if hard != nil { self.put("var " + hard + " = " + self.ctx + ".hard") }
      var items = self.fresh("items")
      var i = self.fresh("i")
      self.put("var " + items + " = []")
      self.open("for " + i + " in 0.." + "len(" + v + ")")
      if n.element.kind == "ref" {
        self.put(items + ".push(" + self.cx.checkFn(n.element) + "(" + v + "[" + i + "], true, " + self.path(self.sub(at, i)) + ", " + self.ctx + "))")
      } else {
        var x = self.fresh("x")
        self.put("var " + x + " = " + v + "[" + i + "]")
        self.gen(n.element, x, "true", self.sub(at, i))
        self.put(items + ".push(" + x + ")")
      }
      self.close()
      self.put(v + " = " + items)
      self.checks(n, v, at, stops, hard)
      self.close()
      return
    }
    if k == "record" {
      self.open("if typeOf(" + v + ") != \"map\"")
      self.typeIssue("record", v, has, at)
      self.mid("else")
      var out = self.fresh("out")
      var key = self.fresh("key")
      var sub = self.fresh("sub")
      var val = self.fresh("x")
      self.put("var " + out + " = \{\}")
      self.open("for " + key + " in " + v + ".keys()")
      self.put("var " + sub + " = \{issues: [], stops: 0, hard: 0\}")
      var save = self.ctx
      self.ctx = sub
      var kv = self.fresh("k")
      self.put("var " + kv + " = " + key)
      self.gen(n.keyType, kv, "true", {base: "[]", segs: []})
      self.ctx = save
      self.open("if len(" + sub + ".issues) > 0")
      self.issue("code: \"invalid_key\", origin: \"record\", issues: " + sub + ".issues, path: " + self.path(self.sub(at, key)) + ", message: \"Invalid key in record\"", true)
      self.put("continue")
      self.close()
      self.put("var " + val + " = " + v + "[" + key + "]")
      self.gen(n.valueType, val, "true", self.sub(at, key))
      self.put(out + "[" + kv + "] = " + val)
      self.close()
      self.put(v + " = " + out)
      self.close()
      return
    }
    if k == "du" {
      var d = n.discriminator
      var field = ident(d) && !reserved.has(d) ? v + "." + d : v + "[" + quote(d) + "]"
      self.open("if typeOf(" + v + ") != \"map\"")
      self.issue("code: \"invalid_type\", expected: \"object\", path: " + self.path(at) + ", message: \"Invalid input: expected object, received \" + zodReceived(" + v + ", " + has + ")", true)
      var all = []
      for o in n.options {
        var tags = tagValues(real(o), d)
        var conds = []
        for t in tags { conds.push(field + " == " + literal(t, "", 1000)) all.push(t) }
        self.mid("else if " + conds.join(" || "))
        self.gen(o, v, has, at)
      }
      var names = []
      for t in all { names.push(typeOf(t) == "string" ? "'" + t + "'" : str(t)) }
      self.mid("else")
      self.issue("code: \"invalid_union\", errors: [], note: \"No matching discriminator\", discriminator: " + quote(d) + ", options: " + literal(all, "", 1000) + ", path: " + self.path(self.sub(at, quote(d))) + ", message: " + quote("Invalid discriminator value. Expected " + names.join(" | ")), true)
      self.close()
      return
    }
    throw "zodgen: no checks for " + k
  }
  fn object(n: map, v: str, has: str, at: map) {
    self.open("if typeOf(" + v + ") != \"map\"")
    self.typeIssue("object", v, has, at)
    self.mid("else")
    var stops = len(n.checks) > 0 ? self.fresh("stops") : nil
    if stops != nil { self.put("var " + stops + " = " + self.ctx + ".stops") }
    var out = self.fresh("out")
    self.put("var " + out + " = \{\}")
    for pair in n.shape {
      var key = pair[0]
      var f = pair[1]
      var plain = ident(key) && !reserved.has(key)
      var x = self.fresh(plain ? key : "x")
      var read = plain ? v + "." + key : v + "[" + quote(key) + "]"
      var there = v + ".has(" + quote(key) + ")"
      self.put("var " + x + " = " + read)
      self.gen(f, x, there, self.sub(at, quote(key)))
      var set = (plain ? out + "." + key : out + "[" + quote(key) + "]") + " = " + x
      // a field left out stays out (unless a default fills it)
      var r = real(f)
      if r.kind != "default" && isOptional(f) { self.put("if " + there + " \{ " + set + " \}") } else { self.put(set) }
    }
    self.put(v + " = " + out)
    self.checks(n, v, at, stops, nil)
    self.close()
  }
  // A value of the wrong type: its length checks still run if it has a length.
  fn sizes(n: map, v: str, at: map) {
    var cs = []
    for ch in n.checks { if ch.k == "min" || ch.k == "max" || ch.k == "length" { cs.push("[" + quote(ch.k) + ", " + numText(ch.n) + (ch.msg == nil ? "" : ", " + quote(ch.msg)) + "]") } }
    if len(cs) > 0 { self.put("zodSizes(" + v + ", " + self.path(at) + ", " + self.ctx + ", [" + cs.join(", ") + "])") }
  }
  // Writes n's checks on v (after its type is known good): each failed one an issue; a failed int ends them. stops,
  // hard: the vars holding ctx.stops and ctx.hard from before v's items were read (nil if there are none): a check
  // of its length doesn't run after an item's issue ends every check (zodStop), and the others not after one that
  // ends v's.
  fn checks(n: map, v: str, at: map, stops: any, hard: any) {
    if len(n.checks) == 0 { return }
    var opened = 0
    var guard = ""
    var isStr = n.kind == "string"
    var origin = isStr ? "string" : "array"
    var unit = isStr ? "characters" : "items"
    var size = isStr ? "zodLength(" + v + ")" : "len(" + v + ")"
    var p = self.path(at)
    for ch in n.checks {
      var k = ch.k
      var g = k == "min" || k == "max" || k == "length" ? (hard == nil ? "" : self.ctx + ".hard == " + hard) : (stops == nil ? "" : self.ctx + ".stops == " + stops)
      if g != guard {
        if guard != "" { self.close() opened -= 1 }
        if g != "" { self.open("if " + g) opened += 1 }
        guard = g
      }
      if k == "trim" { self.put(v + " = " + v + ".trim()") }
      else if k == "lower" || k == "upper" { self.cx.std("strings") self.put(v + " = strings." + k + "(" + v + ")") }
      else if k == "min" || k == "max" || k == "length" {
        var nt = numText(ch.n)
        var exact = k == "length"
        if k == "min" || k == "length" {
          var msg = ch.msg ?? "Too small: expected " + origin + " to have " + (exact ? "exactly " : ">=") + nt + " " + unit
          self.open("if " + size + " < " + nt)
          self.issue("origin: " + quote(origin) + ", code: \"too_small\", minimum: " + nt + ", inclusive: true, " + (exact ? "exact: true, " : "") + "path: " + p + ", message: " + quote(msg), false)
          self.close()
        }
        if k == "max" || k == "length" {
          var msg = ch.msg ?? "Too big: expected " + origin + " to have " + (exact ? "exactly " : "<=") + nt + " " + unit
          self.open("if " + size + " > " + nt)
          self.issue("origin: " + quote(origin) + ", code: \"too_big\", maximum: " + nt + ", inclusive: true, " + (exact ? "exact: true, " : "") + "path: " + p + ", message: " + quote(msg), false)
          self.close()
        }
      }
      else if k == "gte" || k == "gt" || k == "lte" || k == "lt" {
        var nt = numText(ch.n)
        var small = k == "gte" || k == "gt"
        var inclusive = k == "gte" || k == "lte"
        var op = small ? (inclusive ? " < " : " <= ") : (inclusive ? " > " : " >= ")
        var msg = ch.msg ?? (small ? "Too small: expected number to be " + (inclusive ? ">=" : ">") : "Too big: expected number to be " + (inclusive ? "<=" : "<")) + nt
        self.open("if " + v + op + nt)
        self.issue("origin: \"number\", code: " + (small ? "\"too_small\", minimum: " : "\"too_big\", maximum: ") + nt + ", inclusive: " + (inclusive ? "true" : "false") + ", path: " + p + ", message: " + quote(msg), false)
        self.close()
      }
      else if k == "int" {
        // a number that isn't whole ends the checks
        self.open("if zodInt(" + v + ", " + p + ", " + self.ctx + (ch.msg == nil ? "" : ", " + quote(ch.msg)) + ")")
        opened += 1
      }
      else if k == "regex" {
        var re = self.cx.pattern(ch.src, ch.flags)
        var msg = ch.msg ?? "Invalid string: must match pattern /" + ch.src + "/" + ch.flags
        self.open("if !" + re + ".test(" + v + ")")
        self.issue("origin: \"string\", code: \"invalid_format\", format: \"regex\", pattern: " + quote("/" + ch.src + "/" + ch.flags) + ", path: " + p + ", message: " + quote(msg), false)
        self.close()
      }
      else if k == "starts_with" || k == "ends_with" || k == "includes" {
        self.cx.std("strings")
        var test = k == "starts_with" ? "strings.startsWith(" + v + ", " + quote(ch.t) + ")" : k == "ends_with" ? "strings.endsWith(" + v + ", " + quote(ch.t) + ")" : v + ".has(" + quote(ch.t) + ")"
        var what = k == "starts_with" ? "start with" : k == "ends_with" ? "end with" : "include"
        var field = k == "starts_with" ? "prefix" : k == "ends_with" ? "suffix" : "includes"
        self.open("if !" + test)
        self.issue("origin: \"string\", code: \"invalid_format\", format: " + quote(k) + ", " + field + ": " + quote(ch.t) + ", path: " + p + ", message: " + quote(ch.msg ?? "Invalid string: must " + what + " " + jsonText(ch.t)), false)
        self.close()
      }
      else if k == "url" {
        var re = self.cx.pattern(URL_SRC, "")
        var m = self.fresh("m")
        var msg = quote(ch.msg ?? "Invalid URL")
        self.put("var " + m + " = " + re + ".match(" + v + ")")
        self.open("if " + m + " == nil || (" + m + ".groups[2] != nil && " + m + ".groups[3] == \"\")")
        self.issue("code: \"invalid_format\", format: \"url\", path: " + p + ", message: " + msg, false)
        if ch.protocol != nil {
          var pr = self.cx.pattern(ch.protocol.src, ch.protocol.flags)
          self.mid("else if !" + pr + ".test(" + m + ".groups[1])")
          self.issue("code: \"invalid_format\", format: \"url\", note: \"Invalid protocol\", pattern: " + quote(ch.protocol.src) + ", path: " + p + ", message: " + msg, false)
        }
        self.close()
      }
      else if k == "email" {
        var re = self.cx.pattern(EMAIL_SRC, "")
        self.open("if !" + re + ".test(" + v + ")")
        self.issue("origin: \"string\", code: \"invalid_format\", format: \"email\", pattern: " + quote(EMAIL_SRC) + ", path: " + p + ", message: " + quote(ch.msg ?? "Invalid email address"), false)
        self.close()
      }
      else if k == "base64" {
        var re = self.cx.pattern(BASE64_SRC, "")
        self.open("if !" + re + ".test(" + v + ")")
        self.issue("code: \"invalid_format\", format: \"base64\", path: " + p + ", message: " + quote(ch.msg ?? "Invalid base64-encoded string"), false)
        self.close()
      }
      else if k == "refine" {
        var rp = at
        if ch.path != nil { for s in ch.path { rp = self.sub(rp, quote(s)) } }
        self.open("if !" + self.cx.rule(ch) + "(" + (len(ch.f.params) == 0 ? "" : v) + ")")
        self.issue("code: \"custom\", path: " + self.path(rp) + ", message: " + quote(ch.msg ?? "Invalid input"), false)
        self.close()
      }
    }
    for i in 0..opened { self.close() }
  }
}

// The regexes and refine functions n's checks use (not those of the named schemas it refers to), in the order
// they're written: {k: "regex", src, flags, key} | {k: "rule", check, key}; key: the field they're on (for names).
pub fn extras(n: map, key: str, out: list) {
  if n.kind == "ref" { return }
  if n.has("inner") && n.inner != nil { extras(n.inner, key, out) }
  if n.has("element") && n.element != nil { extras(n.element, key, out) }
  if n.has("keyType") && n.keyType != nil { extras(n.keyType, key, out) extras(n.valueType, key, out) }
  if n.kind == "object" { for pair in n.shape { extras(pair[1], pair[0], out) } }
  if n.kind == "du" { for o in n.options { extras(o, key, out) } }
  for ch in n.checks {
    if ch.k == "regex" { out.push({k: "regex", src: ch.src, flags: ch.flags, key: key}) }
    if ch.k == "url" {
      out.push({k: "regex", src: URL_SRC, flags: "", key: "url"})
      if ch.protocol != nil { out.push({k: "regex", src: ch.protocol.src, flags: ch.protocol.flags, key: key + "Protocol"}) }
    }
    if ch.k == "email" { out.push({k: "regex", src: EMAIL_SRC, flags: "", key: "email"}) }
    if ch.k == "base64" { out.push({k: "regex", src: BASE64_SRC, flags: "", key: "base64"}) }
    if ch.k == "refine" { out.push({k: "rule", check: ch, key: key}) }
  }
}
