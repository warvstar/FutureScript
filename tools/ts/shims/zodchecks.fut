// What the checks convert mode writes for zod schemas call (tools/ts/zodgen.fut writes the checks). A module that
// has such checks gets a copy of the functions it uses (each with the comment above it), so it needs no zod.

// Adds issue to ctx.issues. stops: it ends the checks of the value after it (a wrong type does), except those of
// its length.
fn zodIssue(ctx: map, issue: map, stops: bool) {
  ctx.issues.push(issue)
  if stops { ctx.stops += 1 }
}

// Adds issue to ctx.issues, ending every check after it, of the value and of what holds it (a number that isn't
// whole does, and a list too long to read).
fn zodStop(ctx: map, issue: map) {
  ctx.issues.push(issue)
  ctx.stops += 1
  ctx.hard += 1
}

// v isn't the type expected: zod's issue, naming what it is (has: v is there at all).
fn zodType(expected: str, v: any, has: bool, at: list, ctx: map) {
  var got = zodReceived(v, has)
  var issue = {expected: expected, code: "invalid_type"}
  if got == "NaN" || got == "Infinity" || got == "-Infinity" { issue.received = got }
  issue.path = at
  issue.message = "Invalid input: expected {expected}, received {got}"
  zodIssue(ctx, issue, true)
}

// What v is, in zod's words (JavaScript's: a value that isn't there is undefined, nil is null).
fn zodReceived(v: any, has: bool): str {
  if !has { return "undefined" }
  var t = typeOf(v)
  if t == "nil" { return "null" }
  if t == "number" { return v != v ? "NaN" : v == 1 / 0 ? "Infinity" : v == -1 / 0 ? "-Infinity" : "number" }
  if t == "string" { return "string" }
  if t == "bool" { return "boolean" }
  if t == "list" { return "array" }
  if t == "function" || t == "class" { return "function" }
  return "object"
}

// Is v a finite number?
fn zodNumber(v: any): bool { return typeOf(v) == "number" && v == v && v != 1 / 0 && v != -1 / 0 }

// Is number v whole? If not, an issue that ends its checks. (One past the safe integers is an issue too, but the
// checks go on.)
fn zodInt(v: num, at: list, ctx: map, msg?: str): bool {
  if v != floor(v) {
    zodStop(ctx, {expected: "int", format: "safeint", code: "invalid_type", path: at, message: msg ?? "Invalid input: expected int, received number"})
    return false
  }
  var note = "Integers must be within the safe integer range."
  if v > 9007199254740991 {
    zodIssue(ctx, {code: "too_big", maximum: 9007199254740991, note: note, origin: "int", inclusive: true, path: at, message: "Too big: expected int to be <=9007199254740991"}, false)
  } else if v < -9007199254740991 {
    zodIssue(ctx, {code: "too_small", minimum: -9007199254740991, note: note, origin: "int", inclusive: true, path: at, message: "Too small: expected int to be >=-9007199254740991"}, false)
  }
  return true
}

// s's length in characters (code points), as zod counts it.
fn zodLength(s: str): num {
  var n = 0
  for i in 0..len(s) { if (s.byte(i) & 0xC0) != 0x80 { n += 1 } }
  return n
}

// A value of the wrong type still has its length checked if it has one (a list where a string should be, or a
// string where a list should be), as zod does: sizes is [kind ("min", "max" or "length"), n, message or nil] each.
fn zodSizes(v: any, at: list, ctx: map, sizes: list) {
  var t = typeOf(v)
  if t != "string" && t != "list" { return }
  var size = t == "string" ? zodLength(v) : len(v)
  var origin = t == "string" ? "string" : "array"
  var unit = t == "string" ? "characters" : "items"
  for c in sizes {
    var k = c[0]
    var n = c[1]
    var exact = k == "length"
    if k != "max" && size < n {
      var issue = {origin: origin, code: "too_small", minimum: n, inclusive: true}
      if exact { issue.exact = true }
      issue.path = at
      issue.message = (len(c) > 2 ? c[2] : nil) ?? "Too small: expected {origin} to have {exact ? "exactly " : ">="}{n} {unit}"
      zodIssue(ctx, issue, false)
    } else if k != "min" && size > n {
      var issue = {origin: origin, code: "too_big", maximum: n, inclusive: true}
      if exact { issue.exact = true }
      issue.path = at
      issue.message = (len(c) > 2 ? c[2] : nil) ?? "Too big: expected {origin} to have {exact ? "exactly " : "<="}{n} {unit}"
      zodIssue(ctx, issue, false)
    }
  }
}

// What a failed parse throws (and safeParse gives as its error): the issues, and as message what zod's
// prettifyError writes for them.
fn zodError(issues: list): map { return {name: "ZodError", message: zodPretty(issues), issues: issues} }

// The issues as zod's prettifyError writes them: "✖ message", then "  → at path" when there is one; shortest paths
// first.
fn zodPretty(issues: list): str {
  var sorted = issues.slice(0, len(issues))
  for a in 1..len(sorted) {
    var x = sorted[a]
    var b = a - 1
    while b >= 0 && len(sorted[b].path) > len(x.path) { sorted[b + 1] = sorted[b] b -= 1 }
    sorted[b + 1] = x
  }
  var lines = []
  for i in sorted {
    lines.push("✖ " + i.message)
    if len(i.path) > 0 { lines.push("  → at " + zodPath(i.path)) }
  }
  return lines.join("\n")
}

// A path as zod writes it: questions[0].options[0].label.
fn zodPath(path: list): str {
  var out = []
  for seg in path {
    if typeOf(seg) == "number" { out.push("[" + str(seg) + "]") }
    else if zodIdent(seg) { out.push((len(out) == 0 ? "" : ".") + seg) }
    else { out.push("[" + json(seg) + "]") }
  }
  return out.join("")
}

// Is s a JavaScript identifier (ASCII)?
fn zodIdent(s: str): bool {
  if len(s) == 0 { return false }
  for i in 0..len(s) {
    var c = s.byte(i)
    var ok = (c >= 97 && c <= 122) || (c >= 65 && c <= 90) || c == 95 || c == 36 || (i > 0 && c >= 48 && c <= 57)
    if !ok { return false }
  }
  return true
}
