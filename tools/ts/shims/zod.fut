// zod (v4) for translated TypeScript: `import { z } from "zod"` becomes this module. The part of zod's API code
// uses (schemas, checks, parse/safeParse, prettifyError, toJSONSchema), written in fut over fut values, with zod's
// issues and messages. Not zod's code: its behavior, checked against it (tools/ts/tests/run/zod.ts).
// undefined and null: fut has one nil. A key missing from an object is undefined, and a key holding nil is null
// (so a JSON null reads as JS's); a nil given to parse() is undefined. A string's length is in code points, as zod
// 4.6 counts it.

import "std/js"

var inf = 1 / 0
var SAFE = 9007199254740991

// ---- errors

pub class ZodError : js.Error {
  var name: str = "ZodError"
  var message: str = ""
  var stack: str = ""
  var cause: any = nil
  var issues: list = []
  fn init(issues: list) {
    super.init(js.stringify(issues, nil, 2))
    self.name = "ZodError"
    self.issues = issues
  }
  fn toJSON(): map { return {name: self.name, message: self.message} }
  override fn toString(): str { return self.message }
  // {formErrors, fieldErrors}: messages without a path, and the rest by their first path element.
  fn flatten(): map {
    var form = []
    var fields = {}
    for i in self.issues {
      if len(i.path) == 0 { form.push(i.message) continue }
      var k = js.string(i.path[0])
      if fields[k] == nil { fields[k] = [] }
      fields[k].push(i.message)
    }
    return {formErrors: form, fieldErrors: fields}
  }
}

// The issues as zod's prettifyError writes them: "✖ message", then "  → at path" when there is one; shortest
// paths first.
pub fn prettifyError(e: any): str {
  var issues = e.issues.slice(0, len(e.issues))
  // stable sort by path length
  for a in 1..len(issues) {
    var x = issues[a]
    var b = a - 1
    while b >= 0 && len(issues[b].path) > len(x.path) { issues[b + 1] = issues[b] b -= 1 }
    issues[b + 1] = x
  }
  var lines = []
  for i in issues {
    lines.push("✖ " + i.message)
    if len(i.path) > 0 { lines.push("  → at " + dotPath(i.path)) }
  }
  return lines.join("\n")
}
fn dotPath(path: list): str {
  var out = []
  for seg in path {
    if typeOf(seg) == "number" { out.push("[" + js.numberText(seg) + "]") }
    else if identifier(seg) { out.push((len(out) == 0 ? "" : ".") + seg) }
    else { out.push("[" + js.stringify(seg) + "]") }
  }
  return out.join("")
}
fn identifier(s: str): bool {
  if len(s) == 0 { return false }
  for i in 0..len(s) {
    var c = s.byte(i)
    var ok = (c >= 97 && c <= 122) || (c >= 65 && c <= 90) || c == 95 || c == 36 || (i > 0 && c >= 48 && c <= 57)
    if !ok { return false }
  }
  return true
}

// An object's missing key, while it's parsed (JS's undefined there; nil is null).
class Missing { fn init() {} }
var MISSING = Missing()

// ---- what parsing collects

// ctx: {issues, stops, hard}: stops[i] says issue i ends the checks after it (a wrong type does; a failed check
// doesn't), except those of a length; hard[i] that it ends those too (a number that isn't whole, a list too long to
// read), and its holders' checks.
fn newCtx(): map { return {issues: [], stops: [], hard: []} }
fn add(ctx: map, issue: map, stops: bool, hard?: bool) {
  ctx.issues.push(issue)
  ctx.stops.push(stops || hard == true)
  ctx.hard.push(hard == true)
}
fn stopped(ctx: map, from: num): bool {
  for i in from..len(ctx.stops) { if ctx.stops[i] { return true } }
  return false
}
fn halted(ctx: map, from: num): bool {
  for i in from..len(ctx.hard) { if ctx.hard[i] { return true } }
  return false
}
fn sized(k: str): bool { return k == "min" || k == "max" || k == "length" }
fn received(v: any): str {
  if v == MISSING { return "undefined" }
  var t = typeOf(v)
  if t == "nil" { return "null" }
  if t == "number" {
    if v != v { return "NaN" }
    if v == inf { return "Infinity" }
    if v == -inf { return "-Infinity" }
    return "number"
  }
  if t == "string" { return "string" }
  if t == "bool" { return "boolean" }
  if t == "list" { return "array" }
  if t == "function" || t == "class" { return "function" }
  return "object"
}
fn typeIssue(expected: str, v: any, path: list, ctx: map) {
  var got = received(v)
  var issue = {expected: expected, code: "invalid_type"}
  if got == "NaN" || got == "Infinity" || got == "-Infinity" { issue.received = got }
  issue.path = path
  issue.message = "Invalid input: expected {expected}, received {got}"
  add(ctx, issue, true)
}
// A check's own message: from a str, or {message} / {error}.
fn custom(p: any): any {
  if p == nil { return nil }
  if typeOf(p) == "string" { return p }
  if typeOf(p) == "map" { return p.message ?? p.error }
  return nil
}
// A string's length as zod counts it: code points.
fn units(s: str): num {
  var n = 0
  for i in 0..len(s) { if (s.byte(i) & 0xC0) != 0x80 { n += 1 } }
  return n
}
fn quoted(v: any): str { return js.stringify(v) }
fn isObject(v: any): bool { var t = typeOf(v) return v != MISSING && (t == "map" || t == "instance") }
fn fieldOf(v: any, k: str): any { return typeOf(v) == "map" ? v[k] : nil }
fn hasField(v: any, k: str): bool { return typeOf(v) == "map" && v.has(k) }
// A default's value, fresh each time (as zod copies one).
fn fresh(v: any): any {
  var t = typeOf(v)
  if t == "function" { return v() }
  if t == "list" { return v.slice(0, len(v)) }
  if t == "map" { var m = {} for k in v.keys() { m[k] = v[k] } return m }
  return v
}

var EMAIL = js.RegExp("^(?!\\.)(?!.*\\.\\.)([A-Za-z0-9_'+\\-\\.]*)[A-Za-z0-9_+-]@([A-Za-z0-9][A-Za-z0-9\\-]*\\.)+[A-Za-z]\{2,\}$")
var BASE64 = js.RegExp("^$|^(?:[0-9a-zA-Z+/]\{4\})*(?:(?:[0-9a-zA-Z+/]\{2\}==)|(?:[0-9a-zA-Z+/]\{3\}=))?$")
var URL = js.RegExp("^([a-zA-Z][a-zA-Z0-9+.-]*):(//)?([^\\s/?#]*)[^\\s]*$")

// ---- schemas

pub class Schema {
  var kind: str = ""            // string number boolean object array enum literal record union du any never
                                //   optional nullable default catch pipe
  var inner: any = nil          // the wrapped schema
  var checks: list = []         // in order: {k, ...}
  var shape: any = nil          // object: key -> schema
  var element: any = nil        // array
  var options: any = nil        // enum, literal: the values; union, du: the schemas
  var discriminator: any = nil
  var keyType: any = nil        // record
  var valueType: any = nil
  var defaultValue: any = nil
  var catchValue: any = nil
  var transformFn: any = nil
  var description: any = nil
  var unknownKeys: str = "strip"
  fn init(kind: str) { self.kind = kind }

  fn copy(): Schema {
    var s = Schema(self.kind)
    s.inner = self.inner
    s.checks = self.checks.slice(0, len(self.checks))
    s.shape = self.shape
    s.element = self.element
    s.options = self.options
    s.discriminator = self.discriminator
    s.keyType = self.keyType
    s.valueType = self.valueType
    s.defaultValue = self.defaultValue
    s.catchValue = self.catchValue
    s.transformFn = self.transformFn
    s.description = self.description
    s.unknownKeys = self.unknownKeys
    return s
  }
  fn wrap(kind: str): Schema {
    var s = Schema(kind)
    s.inner = self
    s.description = self.description
    return s
  }
  fn with(check: map): Schema {
    var s = self.copy()
    s.checks.push(check)
    return s
  }

  // ---- wrappers
  fn optional(): Schema { return self.wrap("optional") }
  fn nullable(): Schema { return self.wrap("nullable") }
  fn nullish(): Schema { return self.wrap("nullable").wrap("optional") }
  fn default(v: any): Schema { var s = self.wrap("default") s.defaultValue = v return s }
  fn prefault(v: any): Schema { var s = self.wrap("default") s.defaultValue = v return s }
  fn catch_(v: any): Schema { var s = self.wrap("catch") s.catchValue = v return s }
  fn transform(f: fn): Schema { var s = self.wrap("pipe") s.transformFn = f return s }
  fn describe(d: str): Schema { var s = self.copy() s.description = d return s }
  fn meta(m?: map): any {
    if m == nil { return self.description == nil ? nil : {description: self.description} }
    var s = self.copy()
    if m.description != nil { s.description = m.description }
    return s
  }
  fn array(): Schema { return array(self) }
  fn or(other: Schema): Schema { return union([self, other]) }
  fn unwrap(): any { return self.kind == "array" ? self.element : self.inner }
  fn isOptional(): bool { return self.kind == "optional" || self.kind == "default" || self.kind == "catch" || (self.kind == "nullable" && self.inner.isOptional()) }
  fn isNullable(): bool { return self.kind == "nullable" || ((self.kind == "optional" || self.kind == "default") && self.inner.isNullable()) }

  // ---- checks (strings, numbers, arrays)
  fn min(n: num, p?: any): Schema { return self.with({k: self.kind == "number" ? "gte" : "min", n: n, msg: custom(p)}) }
  fn max(n: num, p?: any): Schema { return self.with({k: self.kind == "number" ? "lte" : "max", n: n, msg: custom(p)}) }
  fn length(n: num, p?: any): Schema { return self.with({k: "length", n: n, msg: custom(p)}) }
  fn nonempty(p?: any): Schema { return self.with({k: "min", n: 1, msg: custom(p)}) }
  fn gte(n: num, p?: any): Schema { return self.with({k: "gte", n: n, msg: custom(p)}) }
  fn gt(n: num, p?: any): Schema { return self.with({k: "gt", n: n, msg: custom(p)}) }
  fn lte(n: num, p?: any): Schema { return self.with({k: "lte", n: n, msg: custom(p)}) }
  fn lt(n: num, p?: any): Schema { return self.with({k: "lt", n: n, msg: custom(p)}) }
  fn positive(p?: any): Schema { return self.gt(0, p) }
  fn nonnegative(p?: any): Schema { return self.gte(0, p) }
  fn negative(p?: any): Schema { return self.lt(0, p) }
  fn nonpositive(p?: any): Schema { return self.lte(0, p) }
  fn int(p?: any): Schema { return self.with({k: "int", msg: custom(p)}) }
  fn finite(p?: any): Schema { return self }
  fn trim(): Schema { return self.with({k: "trim"}) }
  fn toLowerCase(): Schema { return self.with({k: "lower"}) }
  fn toUpperCase(): Schema { return self.with({k: "upper"}) }
  fn regex(re: any, p?: any): Schema { return self.with({k: "regex", re: re, msg: custom(p)}) }
  fn startsWith(t: str, p?: any): Schema { return self.with({k: "starts_with", t: t, msg: custom(p)}) }
  fn endsWith(t: str, p?: any): Schema { return self.with({k: "ends_with", t: t, msg: custom(p)}) }
  fn includes(t: str, p?: any): Schema { return self.with({k: "includes", t: t, msg: custom(p)}) }
  fn url(p?: any): Schema { return self.with({k: "url", protocol: typeOf(p) == "map" ? p.protocol : nil, msg: custom(p)}) }
  fn email(p?: any): Schema { return self.with({k: "email", msg: custom(p)}) }
  fn base64(p?: any): Schema { return self.with({k: "base64", msg: custom(p)}) }
  fn refine(f: fn, p?: any): Schema {
    return self.with({k: "refine", f: f, msg: custom(p), path: typeOf(p) == "map" ? p.path : nil})
  }

  // ---- objects
  fn extend(more: map): Schema {
    var s = self.copy()
    var shape = {}
    for k in self.shape.keys() { shape[k] = self.shape[k] }
    for k in more.keys() { shape[k] = more[k] }
    s.shape = shape
    return s
  }
  fn merge(other: Schema): Schema { return self.extend(other.shape) }
  fn partial(mask?: map): Schema {
    var s = self.copy()
    var shape = {}
    for k in self.shape.keys() { shape[k] = mask == nil || mask[k] ? self.shape[k].optional() : self.shape[k] }
    s.shape = shape
    return s
  }
  fn required(mask?: map): Schema {
    var s = self.copy()
    var shape = {}
    for k in self.shape.keys() {
      var f = self.shape[k]
      if (mask == nil || mask[k]) && f.kind == "optional" { f = f.inner }
      shape[k] = f
    }
    s.shape = shape
    return s
  }
  fn pick(mask: map): Schema {
    var s = self.copy()
    var shape = {}
    for k in self.shape.keys() { if mask[k] { shape[k] = self.shape[k] } }
    s.shape = shape
    return s
  }
  fn omit(mask: map): Schema {
    var s = self.copy()
    var shape = {}
    for k in self.shape.keys() { if !mask[k] { shape[k] = self.shape[k] } }
    s.shape = shape
    return s
  }
  fn keyof(): Schema { return enum(self.shape.keys()) }
  fn strict(): Schema { var s = self.copy() s.unknownKeys = "strict" return s }
  fn passthrough(): Schema { var s = self.copy() s.unknownKeys = "passthrough" return s }
  fn loose(): Schema { return self.passthrough() }
  fn strip(): Schema { var s = self.copy() s.unknownKeys = "strip" return s }

  // ---- parsing
  // v as this schema reads it (defaults filled, unknown keys dropped, transforms done); throws a ZodError.
  fn parse(v: any, params?: any): any {
    var ctx = newCtx()
    var out = self.run(v ?? MISSING, [], ctx)
    if len(ctx.issues) > 0 { throw ZodError(ctx.issues) }
    return out == MISSING ? nil : out
  }
  // {success: true, data} or {success: false, error: ZodError}.
  fn safeParse(v: any, params?: any): map {
    var ctx = newCtx()
    var out = self.run(v ?? MISSING, [], ctx)
    if len(ctx.issues) > 0 { return {success: false, error: ZodError(ctx.issues)} }
    return {success: true, data: out == MISSING ? nil : out}
  }
  fn parseAsync(v: any): any { return self.parse(v) }
  fn safeParseAsync(v: any): map { return self.safeParse(v) }

  fn run(v: any, path: list, ctx: map): any {
    var k = self.kind
    if k == "optional" { return v == MISSING ? nil : self.inner.run(v, path, ctx) }
    if k == "nullable" { return v == nil ? nil : self.inner.run(v, path, ctx) }
    if k == "default" { return v == MISSING ? fresh(self.defaultValue) : self.inner.run(v, path, ctx) }
    if k == "catch" {
      var sub = newCtx()
      var r = self.inner.run(v, path, sub)
      if len(sub.issues) == 0 { return r }
      var c = self.catchValue
      if typeOf(c) == "function" { return arity(c)[1] == 0 ? c() : c({error: ZodError(sub.issues), input: v}) }
      return fresh(c)
    }
    if k == "pipe" {
      var start = len(ctx.issues)
      var r = self.inner.run(v, path, ctx)
      if len(ctx.issues) > start { return r }
      return self.transformFn(r)
    }
    var start = len(ctx.issues)
    var out = v
    if k == "string" { if typeOf(v) != "string" { typeIssue("string", v, path, ctx) return self.sizes(v, path, ctx, start) } }
    else if k == "number" {
      if typeOf(v) != "number" || v != v || v == inf || v == -inf { typeIssue("number", v, path, ctx) return v }
    }
    else if k == "boolean" { if typeOf(v) != "bool" { typeIssue("boolean", v, path, ctx) return v } }
    else if k == "enum" || k == "literal" {
      if !js.includes(self.options, v) {
        var vals = []
        for o in self.options { vals.push(quoted(o)) }
        var msg = len(vals) == 1 ? "Invalid input: expected " + vals[0] : "Invalid option: expected one of " + vals.join("|")
        add(ctx, {code: "invalid_value", values: self.options, path: path, message: msg}, true)
        return v
      }
    }
    else if k == "object" { if !isObject(v) || js.isArray(v) { typeIssue("object", v, path, ctx) return v } out = self.object(v, path, ctx) }
    else if k == "array" {
      if typeOf(v) != "list" { typeIssue("array", v, path, ctx) return self.sizes(v, path, ctx, start) }
      // a list longer than its leading size checks allow: that is all that's said (none of it is read)
      for ch in self.checks {
        if !sized(ch.k) { break }
        if ch.k != "min" && len(v) > ch.n {
          var exact = ch.k == "length"
          var issue = {origin: "array", code: "too_big", maximum: ch.n, inclusive: true}
          if exact { issue.exact = true }
          issue.path = path
          issue.message = ch.msg ?? "Too big: expected array to have {exact ? "exactly " : "<="}{js.numberText(ch.n)} items"
          add(ctx, issue, true, true)
          return v
        }
      }
      out = []
      for i in 0..len(v) { out.push(self.element.run(v[i], [...path, i], ctx)) }
    }
    else if k == "record" { if !isObject(v) || js.isArray(v) { typeIssue("record", v, path, ctx) return v } out = self.record(v, path, ctx) }
    else if k == "union" { return self.union(v, path, ctx) }
    else if k == "du" { return self.du(v, path, ctx) }
    else if k == "never" { typeIssue("never", v, path, ctx) return v }
    // a check of a length runs unless an issue ended every check; the others, unless one ended this value's
    for ch in self.checks {
      if sized(ch.k) ? halted(ctx, start) : stopped(ctx, start) { continue }
      out = self.check(ch, out, path, ctx)
    }
    return out
  }
  // A value of the wrong type still has its length checked if it has one (a list for a string, or the reverse).
  fn sizes(v: any, path: list, ctx: map, start: num): any {
    if typeOf(v) != "string" && typeOf(v) != "list" { return v }
    for ch in self.checks { if sized(ch.k) && !halted(ctx, start) { self.check(ch, v, path, ctx) } }
    return v
  }

  fn object(v: any, path: list, ctx: map): map {
    var out = {}
    for key in self.shape.keys() {
      var s = self.shape[key]
      var has = hasField(v, key)
      if s.kind == "any" && !has {
        add(ctx, {code: "invalid_type", expected: "nonoptional", path: [...path, key], message: "Invalid input: expected nonoptional, received undefined"}, true)
        continue
      }
      var r = s.run(has ? v[key] : MISSING, [...path, key], ctx)
      if r == MISSING { r = nil }
      if r != nil || has || s.kind == "default" { out[key] = r }
    }
    if typeOf(v) == "map" && self.unknownKeys != "strip" {
      var extra = []
      for key in v.keys() { if !self.shape.has(key) { extra.push(key) if self.unknownKeys == "passthrough" { out[key] = v[key] } } }
      if self.unknownKeys == "strict" && len(extra) > 0 {
        var names = []
        for e in extra { names.push(quoted(e)) }
        add(ctx, {code: "unrecognized_keys", keys: extra, path: path, message: "Unrecognized key{len(extra) == 1 ? "" : "s"}: {names.join(", ")}"}, false)
      }
    }
    return out
  }
  fn record(v: any, path: list, ctx: map): map {
    var out = {}
    if typeOf(v) != "map" { return out }
    for key in v.keys() {
      var sub = newCtx()
      var kk = self.keyType.run(key, [], sub)
      if len(sub.issues) > 0 {
        add(ctx, {code: "invalid_key", origin: "record", issues: sub.issues, path: [...path, key], message: "Invalid key in record"}, true)
        continue
      }
      out[kk] = self.valueType.run(v[key], [...path, key], ctx)
    }
    return out
  }
  fn union(v: any, path: list, ctx: map): any {
    var tried = []
    for s in self.options {
      var sub = newCtx()
      var r = s.run(v, path, sub)
      if len(sub.issues) == 0 { return r }
      tried.push(sub)
    }
    // one option got past its type: its issues are the answer
    var past = []
    for i in 0..len(tried) { if !stopped(tried[i], 0) { past.push(i) } }
    if len(past) == 1 { return self.options[past[0]].run(v, path, ctx) }
    var errors = []
    for t in tried {
      var rel = []
      for is in t.issues { var c = {} for f in is.keys() { c[f] = f == "path" ? is.path.slice(len(path), len(is.path)) : is[f] } rel.push(c) }
      errors.push(rel)
    }
    add(ctx, {code: "invalid_union", errors: errors, path: path, message: "Invalid input"}, true)
    return v
  }
  fn du(v: any, path: list, ctx: map): any {
    if !isObject(v) || js.isArray(v) {
      add(ctx, {code: "invalid_type", expected: "object", path: path, message: "Invalid input: expected object, received {received(v)}"}, true)
      return v
    }
    var d = fieldOf(v, self.discriminator)
    var all = []
    for s in self.options {
      var tag = s.shape[self.discriminator]
      while tag.inner != nil { tag = tag.inner }
      for x in tag.options { all.push(x) }
      if js.includes(tag.options, d) { return s.run(v, path, ctx) }
    }
    var names = []
    for x in all { names.push(typeOf(x) == "string" ? "'" + x + "'" : js.string(x)) }
    add(ctx, {code: "invalid_union", errors: [], note: "No matching discriminator", discriminator: self.discriminator, options: all, path: [...path, self.discriminator], message: "Invalid discriminator value. Expected {names.join(" | ")}"}, true)
    return v
  }

  fn check(ch: map, v: any, path: list, ctx: map): any {
    var k = ch.k
    if k == "trim" { return js.trim(v) }
    if k == "lower" { return js.toLowerCase(v) }
    if k == "upper" { return js.toUpperCase(v) }
    if k == "min" || k == "max" || k == "length" {
      var isStr = typeOf(v) == "string"
      var size = isStr ? units(v) : len(v)
      var origin = isStr ? "string" : "array"
      var unit = isStr ? "characters" : "items"
      var n = ch.n
      var nt = js.numberText(n)
      if (k == "min" || k == "length") && size < n {
        var exact = k == "length"
        var issue = {origin: origin, code: "too_small", minimum: n, inclusive: true}
        if exact { issue.exact = true }
        issue.path = path
        issue.message = ch.msg ?? "Too small: expected {origin} to have {exact ? "exactly " : ">="}{nt} {unit}"
        add(ctx, issue, false)
      } else if (k == "max" || k == "length") && size > n {
        var exact = k == "length"
        var issue = {origin: origin, code: "too_big", maximum: n, inclusive: true}
        if exact { issue.exact = true }
        issue.path = path
        issue.message = ch.msg ?? "Too big: expected {origin} to have {exact ? "exactly " : "<="}{nt} {unit}"
        add(ctx, issue, false)
      }
      return v
    }
    if k == "gte" || k == "gt" {
      var bad = k == "gte" ? v < ch.n : v <= ch.n
      if bad { add(ctx, {origin: "number", code: "too_small", minimum: ch.n, inclusive: k == "gte", path: path, message: ch.msg ?? "Too small: expected number to be {k == "gte" ? ">=" : ">"}{js.numberText(ch.n)}"}, false) }
      return v
    }
    if k == "lte" || k == "lt" {
      var bad = k == "lte" ? v > ch.n : v >= ch.n
      if bad { add(ctx, {origin: "number", code: "too_big", maximum: ch.n, inclusive: k == "lte", path: path, message: ch.msg ?? "Too big: expected number to be {k == "lte" ? "<=" : "<"}{js.numberText(ch.n)}"}, false) }
      return v
    }
    if k == "int" {
      var note = "Integers must be within the safe integer range."
      if v != floor(v) { add(ctx, {expected: "int", format: "safeint", code: "invalid_type", path: path, message: ch.msg ?? "Invalid input: expected int, received number"}, true, true) }
      else if v > SAFE { add(ctx, {code: "too_big", maximum: SAFE, note: note, origin: "int", inclusive: true, path: path, message: "Too big: expected int to be <={SAFE}"}, false) }
      else if v < -SAFE { add(ctx, {code: "too_small", minimum: -SAFE, note: note, origin: "int", inclusive: true, path: path, message: "Too small: expected int to be >=-{SAFE}"}, false) }
      return v
    }
    if k == "regex" {
      ch.re.lastIndex = 0
      if !ch.re.test(v) {
        var pat = ch.re.toString()
        add(ctx, {origin: "string", code: "invalid_format", format: "regex", pattern: pat, path: path, message: ch.msg ?? "Invalid string: must match pattern {pat}"}, false)
      }
      return v
    }
    if k == "starts_with" || k == "ends_with" || k == "includes" {
      var ok = k == "starts_with" ? js.startsWith(v, ch.t) : k == "ends_with" ? js.endsWith(v, ch.t) : js.includes(v, ch.t)
      if !ok {
        var what = k == "starts_with" ? "start with" : k == "ends_with" ? "end with" : "include"
        var issue = {origin: "string", code: "invalid_format", format: k}
        issue[k == "starts_with" ? "prefix" : k == "ends_with" ? "suffix" : "includes"] = ch.t
        issue.path = path
        issue.message = ch.msg ?? "Invalid string: must {what} {quoted(ch.t)}"
        add(ctx, issue, false)
      }
      return v
    }
    if k == "url" {
      var m = URL.exec(v)
      var ok = m != nil && (js.get(m, 2) != nil ? js.get(m, 3) != "" : true)
      if ok && ch.protocol != nil {
        ch.protocol.lastIndex = 0
        if !ch.protocol.test(js.get(m, 1)) {
          add(ctx, {code: "invalid_format", format: "url", note: "Invalid protocol", pattern: ch.protocol.source, path: path, message: ch.msg ?? "Invalid URL"}, false)
          return v
        }
      }
      if !ok { add(ctx, {code: "invalid_format", format: "url", path: path, message: ch.msg ?? "Invalid URL"}, false) }
      return v
    }
    if k == "email" {
      EMAIL.lastIndex = 0
      if !EMAIL.test(v) { add(ctx, {origin: "string", code: "invalid_format", format: "email", pattern: EMAIL.source, path: path, message: ch.msg ?? "Invalid email address"}, false) }
      return v
    }
    if k == "base64" {
      BASE64.lastIndex = 0
      if !BASE64.test(v) { add(ctx, {code: "invalid_format", format: "base64", path: path, message: ch.msg ?? "Invalid base64-encoded string"}, false) }
      return v
    }
    if k == "refine" {
      if !js.truthy(arity(ch.f)[1] == 0 ? ch.f() : ch.f(v)) {
        var p = ch.path == nil ? path : [...path, ...ch.path]
        add(ctx, {code: "custom", path: p, message: ch.msg ?? "Invalid input"}, false)
      }
      return v
    }
    return v
  }

  // ---- JSON Schema
  // toJSONSchema(self, {io}): what convert mode's code calls on a schema it doesn't know (as on its own schemas).
  fn jsonSchema(io?: str): map { return self.json(io ?? "output", true) }
  fn json(io: str, top: bool): map {
    var k = self.kind
    var out = {}
    if top { out["$schema"] = "https://json-schema.org/draft/2020-12/schema" }
    var own = self.description != nil && (self.inner == nil || self.inner.description != self.description)
    if k == "optional" || k == "catch" || k == "pipe" {
      if own { out.description = self.description }
      out = merged(out, self.inner.json(io, false))
    }
    else if k == "default" {
      out.default = self.defaultValue
      if own { out.description = self.description }
      out = merged(out, self.inner.json(io, false))
    }
    else if k == "nullable" {
      var j = self.inner.json(io, false)
      if len(j) == 1 && j.has("type") && typeOf(j.type) == "string" { out.type = [j.type, "null"] }
      else { out.anyOf = [j, {type: "null"}] }
    }
    else if k == "string" {
      out.type = "string"
      // zod's order: lengths, format, encoding, pattern
      var bag = {}
      for ch in self.checks {
        if ch.k == "min" || ch.k == "length" { bag.minLength = ch.n }
        if ch.k == "max" || ch.k == "length" { bag.maxLength = ch.n }
        if ch.k == "regex" { bag.pattern = ch.re.source }
        if ch.k == "url" { bag.format = "uri" }
        if ch.k == "email" { bag.format = "email" bag.pattern = EMAIL.source }
        if ch.k == "base64" { bag.format = "base64" bag.contentEncoding = "base64" bag.pattern = BASE64.source }
      }
      for key in ["minLength", "maxLength", "format", "contentEncoding", "pattern"] { if bag.has(key) { out[key] = bag[key] } }
    }
    else if k == "number" {
      var isInt = false
      for ch in self.checks { if ch.k == "int" { isInt = true } }
      out.type = isInt ? "integer" : "number"
      var lo = nil
      var hi = nil
      for ch in self.checks {
        if ch.k == "gte" || ch.k == "gt" { lo = ch }
        if ch.k == "lte" || ch.k == "lt" { hi = ch }
      }
      if lo != nil { out[lo.k == "gte" ? "minimum" : "exclusiveMinimum"] = lo.n } else if isInt { out.minimum = -SAFE }
      if hi != nil { out[hi.k == "lte" ? "maximum" : "exclusiveMaximum"] = hi.n } else if isInt { out.maximum = SAFE }
    }
    else if k == "boolean" { out.type = "boolean" }
    else if k == "enum" || k == "literal" {
      var allStr = true
      var allNum = true
      for o in self.options { if typeOf(o) != "string" { allStr = false } if typeOf(o) != "number" { allNum = false } }
      if allStr { out.type = "string" } else if allNum { out.type = "number" }
      if k == "literal" && len(self.options) == 1 { out["const"] = self.options[0] } else { out["enum"] = self.options }
    }
    else if k == "array" {
      for ch in self.checks {
        if ch.k == "min" || ch.k == "length" { out.minItems = ch.n }
        if ch.k == "max" || ch.k == "length" { out.maxItems = ch.n }
      }
      out.type = "array"
      out.items = self.element.json(io, false)
    }
    else if k == "object" {
      out.type = "object"
      var props = {}
      var req = []
      for key in self.shape.keys() {
        var s = self.shape[key]
        props[key] = s.json(io, false)
        var optional = io == "input" ? s.isOptional() : s.kind == "optional"
        if !optional { req.push(key) }
      }
      out.properties = props
      if len(req) > 0 { out.required = req }
      if io == "output" && self.unknownKeys != "passthrough" { out.additionalProperties = false }
      if self.unknownKeys == "strict" { out.additionalProperties = false }
    }
    else if k == "record" {
      out.type = "object"
      out.propertyNames = self.keyType.json(io, false)
      out.additionalProperties = self.valueType.json(io, false)
    }
    else if k == "union" || k == "du" {
      var xs = []
      for s in self.options { xs.push(s.json(io, false)) }
      if k == "du" { out.oneOf = xs } else { out.anyOf = xs }
    }
    else if k == "never" { out["not"] = {} }
    if self.description != nil && !(k == "optional" || k == "default" || k == "catch" || k == "pipe") { out.description = self.description }
    return out
  }
}
fn merged(a: map, b: map): map {
  for k in b.keys() { if k != "$schema" { a[k] = b[k] } }
  return a
}

// ---- z.*

pub fn string(p?: any): Schema { return Schema("string") }
pub fn number(p?: any): Schema { return Schema("number") }
pub fn int_(p?: any): Schema { return Schema("number").int() }
pub fn boolean(p?: any): Schema { return Schema("boolean") }
pub fn any(): Schema { return Schema("any") }
pub fn unknown(): Schema { return Schema("any") }
pub fn never(): Schema { return Schema("never") }
pub fn url(p?: any): Schema { return Schema("string").url(p) }
pub fn email(p?: any): Schema { return Schema("string").email(p) }
pub fn base64(p?: any): Schema { return Schema("string").base64(p) }
pub fn object(shape?: map): Schema { var s = Schema("object") s.shape = shape ?? {} return s }
pub fn strictObject(shape?: map): Schema { return object(shape).strict() }
pub fn looseObject(shape?: map): Schema { return object(shape).passthrough() }
pub fn array(el: Schema): Schema { var s = Schema("array") s.element = el return s }
// z.enum: a list of values, or a TS enum's object (its values).
pub fn enum(values: any): Schema {
  var s = Schema("enum")
  if typeOf(values) == "list" { s.options = values }
  else {
    var vs = []
    for k in values.keys() { var v = values[k] if !(typeOf(v) == "string" && values.has(v) && typeOf(values[v]) == "number") { vs.push(v) } }
    s.options = vs
  }
  return s
}
pub fn literal(v: any): Schema { var s = Schema("literal") s.options = typeOf(v) == "list" ? v : [v] return s }
pub fn record(k: Schema, v?: Schema): Schema {
  var s = Schema("record")
  s.keyType = v == nil ? string() : k
  s.valueType = v ?? k
  return s
}
pub fn union(options: list): Schema { var s = Schema("union") s.options = options return s }
pub fn discriminatedUnion(key: str, options: list): Schema { var s = Schema("du") s.discriminator = key s.options = options return s }
pub fn optional(s: Schema): Schema { return s.optional() }
pub fn nullable(s: Schema): Schema { return s.nullable() }

// The JSON Schema (draft 2020-12) of s; params.io "input" (defaults make a field optional) or "output".
pub fn toJSONSchema(s: Schema, params?: map): map {
  var io = params == nil ? "output" : params.io ?? "output"
  return s.json(io, true)
}
