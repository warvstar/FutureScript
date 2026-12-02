// fut perf's report: what a program does in its hot code that it shouldn't, from a profile's counts, wall and samples
// passes (`fut perf` runs them, or reads a .prof that has them, then runs this: fut std/tools/perf.fut -- [--json]
// [--check] [--baseline report.json] [--main file.fut] run.prof). Each finding has a code (explainCode(code): its rule
// and fix), a key that stays the same while the code around it changes (code:file:function:what), the share of the
// sampled time on its line or in its function, and the reason the optimizing tier left it there. Hot: a function with
// 1% or more of the steps (calls and loop iterations) or of the samples, an allocation site with 1% or more of the
// allocations (and 1000 or more). With a baseline (an earlier --json report): which findings are new, which still
// there, which fixed, and how the wall time, allocations and steps moved.

// a list sorted by before(a, b) (a goes first), stable
fn sorted(l: list, before: fn): list {
  if len(l) < 2 { return l.slice(0, len(l)) }
  var mid = int(len(l) / 2)
  var a = sorted(l.slice(0, mid), before)
  var b = sorted(l.slice(mid, len(l)), before)
  var out = []
  var i = 0
  var j = 0
  while i < len(a) || j < len(b) {
    if j >= len(b) || (i < len(a) && !before(b[j], a[i])) {
      out.push(a[i])
      i += 1
    } else {
      out.push(b[j])
      j += 1
    }
  }
  return out
}

// x to 4 significant digits (or digits), as text (whole numbers as they are)
pub fn decimal(x: num, digits?: num): str {
  if x == floor(x) && x < 1e15 && x > -1e15 { return str(int(x)) }
  var hi = 10 ** (digits ?? 4)
  var m = x < 0 ? -x : x
  var e = 0
  while m >= hi { m /= 10  e += 1 }
  while m < hi / 10 { m *= 10  e -= 1 }
  var r = floor(m + 0.5)
  r = e >= 0 ? r * 10 ** e : r / 10 ** -e  // (one exact power of ten: the nearest double to the digits)
  return str(x < 0 ? -r : r)
}

// a share as fut perf says it: 61%, 8.3%, under 0.1%
pub fn pct(x: num): str {
  if x > 0 && x < 0.1 { return "under 0.1%" }
  if x >= 10 || x == 0 { return "{x:.0}%" }
  return "{x:.1}%"
}

fn base(f: str): str {
  var parts = f.split("/")
  return parts[len(parts) - 1]
}

fn allocWhy(kind: str): str {
  if kind == "new" { return "the optimized code keeps it: it escapes (stored in a field, list or global, returned, or passed to a call it didn't inline)" }
  if kind == "call" { return "a call makes it: a builtin's (str, push, a format) or a function's it didn't inline" }
  if kind == "list" { return "a list literal, made each time" }
  if kind == "map" { return "a map literal, made each time" }
  if kind == "closure" { return "a closure, made each time (it captures the function's variables)" }
  if kind == "format" { return "string formatting, each time" }
  if kind == "generic" { return "an operation on values it doesn't know the types of (+ on strings makes a string)" }
  if kind == "access" { return "a field or index of an object whose class it doesn't know" }
  return ""
}

fn shape(s: num): str {
  if s == 1 { return "a number" }
  if s >= 2 && s <= 4 { return "an f32s of {s}" }
  if s == 15 { return "of mixed types" }
  return ""
}

fn parts(s: str): list {  // "a,b,c" -> its non-empty parts
  var out = []
  for p in (s ?? "").split(",") { if p != "" { out.push(p) } }
  return out
}

fn after(s: str, c: str): str { return s.slice(s.find(c) + 1, len(s)) }

fn at(file: str, line: num): str { return "{file}\n{line}" }

// the report of a profile (its text): {findings ({code, key, file, line, fn, msg, time, status, ...}), fixed (the
// baseline's findings gone), hot (the hottest functions), timed, totals, was (the baseline's totals), fresh}, or {error}. o: {baseline: an earlier --json
// report's text | nil, main: the program's file (for the top level's allocations, which have none) | nil}
pub fn report(text: str, o: map): map {
  var fns = {}          // by file, name and line
  var sites = []
  var lineSamples = {}  // at -> samples
  var t = {steps: 0, allocs: 0, samples: 0, seconds: 0}
  var code = {}         // at -> true
  var allocKinds = {}   // at -> {kind: true}
  var generic = {}      // at -> {op:side: true}
  var unopt = {}        // function -> why
  var slow = {}         // function -> {n, spec}: calls of its tier-1 body once hot, its optimized code's number arguments
  var deopts = []
  var pass = ""
  var passes = {}
  for line in text.split("\n") {
    if line.trim() == "" { continue }
    var r = parseJson(line)
    if typeOf(r) != "map" { continue }
    var ty = r.type
    if ty == "profile" {
      pass = r.pass
      passes[pass] = true
      if pass == "counts" { t.allocs = r.allocs ?? 0 }
      if pass == "wall" { t.seconds = r.seconds ?? 0 }
      if pass == "samples" { t.samples = (r.samples ?? 0) - (r.outside ?? 0) }
    } else if ty == "fn" && pass == "counts" {
      var k = "{r.file}\n{r.name}\n{r.line}"
      var f = fns[k] ?? {own: 0, findings: 0}
      f.file = r.file ?? ""
      f.name = r.name ?? ""
      f.hash = r.hash ?? ""
      f.line = r.line ?? 0
      f.end = r.end ?? 0
      f.calls = r.calls ?? 0
      f.iters = r.iters ?? 0
      f.allocs = r.allocs ?? 0
      f.steps = f.calls + f.iters
      t.steps += f.steps
      fns[k] = f
    } else if ty == "fn" && r.name == "<top>" && r.file != nil {
      o.main = o.main ?? r.file  // (the program's file: the top level's allocations have none)
    } else if ty == "fn" && pass == "samples" && r.line != nil {
      var k = "{r.file}\n{r.name}\n{r.line}"
      var f = fns[k] ?? {own: 0, findings: 0, file: r.file, name: r.name, hash: r.hash ?? "", line: r.line, end: r.end ?? r.line, calls: 0, iters: 0, allocs: 0, steps: 0}
      f.own = r["self"] ?? 0
      fns[k] = f
    } else if ty == "line" && pass == "samples" {
      var a = at(r.file, r.line)
      lineSamples[a] = (lineSamples[a] ?? 0) + (r["self"] ?? 0)
    } else if ty == "allocsite" && pass == "counts" {
      sites.push({file: r.file ?? "", name: r.name ?? "", kind: r.kind ?? "", line: r.line ?? 0, count: r.count ?? 0, survived: r.survived ?? 0})
    } else if pass != "wall" {
      continue
    } else if ty == "opt" {
      var file = r.file
      for l in parts(r.code) { code[at(file, parseNum(l))] = true }
      for a in parts(r.alloc) {
        var k = at(file, parseNum(a.slice(0, a.find(":"))))
        var kinds = allocKinds[k] ?? {}
        kinds[after(a, ":")] = true
        allocKinds[k] = kinds
      }
      for g in parts(r.generic) {
        var k = at(file, parseNum(g.slice(0, g.find(":"))))
        var ops = generic[k] ?? {}
        ops[after(g, ":")] = true
        generic[k] = ops
      }
    } else if ty == "unopt" && (r.name ?? "") != "" {
      var w = r.why ?? ""
      unopt[r.name] = r.tier1 != nil ? "it stays in tier 1" : w.find("opt: ") == 0 ? "it has " + w.slice(5, len(w)) : w
    } else if ty == "slowcalls" && r.none == nil {
      slow[r.name] = {n: r.n ?? 0, spec: r.spec ?? 0}
    } else if ty == "deopt" {
      deopts.push({file: r.file, name: r.name, in: r.in, line: r.line, shape: r.shape ?? 0})
    }
  }
  if !passes.has("counts") || !passes.has("wall") {
    return {error: "the profile needs a counts pass and a wall pass (fut --replay log --profile out --passes counts,wall,samples f.fut)"}
  }
  var all = []
  for k in fns {
    var f = fns[k]
    if f.name != "" && f.name != "<top>" { all.push(f) }
  }
  var timed = t.samples >= 30  // (fewer: no time shares)
  fn timeOf(f) { return timed && f != nil ? 100 * f.own / t.samples : -1 }
  fn lineTime(a, f) {
    if !timed { return -1 }
    if lineSamples.has(a) { return 100 * lineSamples[a] / t.samples }
    return timeOf(f) >= 0 ? 0 : -1
  }
  fn hot(f) { return (f.steps * 100 >= t.steps && f.steps >= 1000) || (timed && f.own * 100 >= t.samples) }
  fn fnAt(file, line) {  // the innermost function whose lines hold it
    var best = nil
    for f in all { if f.file == file && f.line <= line && line <= f.end && (best == nil || f.line > best.line) { best = f } }
    return best
  }
  fn named(name) {
    for f in all { if f.name == name { return f } }
    return nil
  }
  fn runs(f) { return f != nil ? " ({f.calls} calls, {f.iters} iterations)" : "" }
  fn timeSaid(x, where) { return x >= 0 ? ", " + pct(x) + " of the time " + where : "" }
  fn skipped(f) { return f != nil && slow.has(f.name) && slow[f.name].n * 10 >= f.calls }
  var out = []
  var minAllocs = t.allocs / 100 > 1000 ? t.allocs / 100 : 1000
  for s in sites {
    if s.count < minAllocs { continue }
    var top = s.file == "" || s.name == "(top)"
    var file = s.file == "" ? (o.main ?? "") : s.file
    var a = at(file, s.line)
    var f = top ? nil : named(s.name)
    var optimized = code.has(a) && !skipped(f)
    if optimized && !allocKinds.has(a) { continue }  // (the optimizing tier's code makes none here)
    var why = ""
    if !optimized {
      why = code.has(a) ? "most calls ran its unoptimized code" : top ? "the top level isn't optimized: move the loop into a function" : "this line never ran optimized"
    } else {
      for k in sorted(allocKinds[a].keys(), fn(x, y) { return x < y }) {
        var w = allocWhy(k)
        if w != "" { why = why == "" ? w : why + "; or " + w }
      }
    }
    var x = lineTime(a, f)
    out.push({code: "hot-alloc", file: file, fn: top ? "(top)" : s.name, what: s.kind, line: s.line, f: f, weight: s.count, time: x, count: s.count,
              msg: "{s.count} {s.kind} made here, in {s.name} (" + pct(100 * s.count / (t.allocs > 0 ? t.allocs : 1)) + " of all allocations" +
                   timeSaid(x, "on this line") + "), {s.survived} lived through a collection: " + why})
  }
  for a in generic {
    var file = a.slice(0, a.find("\n"))
    var line = parseNum(after(a, "\n"))
    var f = fnAt(file, line)
    if f == nil || !hot(f) { continue }
    var ops = ""
    var sides = ""
    for op in sorted(generic[a].keys(), fn(x, y) { return x < y }) {
      var sym = op.slice(0, op.find(":"))
      var side = after(op, ":")
      ops = ops == "" ? "`" + sym + "`" : ops + ", `" + sym + "`"
      sides = side == "a" ? "its left operand" : side == "b" ? "its right operand" : "both operands"
    }
    var x = lineTime(a, f)
    out.push({code: "hot-generic", file: file, fn: f.name, what: ops, line: line, f: f, weight: f.steps, time: x, count: 0,
              msg: ops + " here isn't always on numbers (" + sides + ", in " + f.name + runs(f) + timeSaid(x, "on this line") +
                   "): the optimized code calls the runtime for it each time"})
  }
  var said = {}
  for d in deopts {
    var k = "{d.file}\n{d.line}\n{d.in}"
    if said.has(k) { continue }
    said[k] = true
    var f = named(d.in)
    var lo = shape(d.shape % 16)
    var hi = shape(int(d.shape / 16))
    var why = lo == "" ? "" : "; its operand was " + lo + (hi == "" ? "" : " and " + hi)
    var x = timeOf(f)
    out.push({code: "hot-deopt", file: d.file, fn: d.in, what: d.name, line: d.line, f: f, weight: f != nil ? f.steps : 0, time: x, count: 0,
              msg: "the optimized code for " + d.in + (d.name != d.in ? " (" + d.name + ", inlined there)" : "") +
                   " kept failing a check here and was compiled again" + why + runs(f) + (x >= 0 ? ", " + pct(x) + " of the time in " + d.in : "")})
  }
  for name in slow {
    var f = named(name)
    if f == nil || !hot(f) || !skipped(f) || unopt.has(name) { continue }
    var x = timeOf(f)
    out.push({code: "hot-unoptimized", file: f.file, fn: name, what: "passed over", line: f.line, f: f, weight: f.steps, time: x, count: 0,
              msg: name + "'s optimized code is passed over on {slow[name].n} of its {f.calls} calls" + timeSaid(x, "in it") +
                   ": it was compiled for " + (slow[name].spec != 0 ? "numbers as the arguments that were numbers then" : "the arguments it was called with first") +
                   ", and these calls pass something else"})
  }
  for name in unopt {
    var f = named(name)
    if f == nil || !hot(f) { continue }
    var x = timeOf(f)
    out.push({code: "hot-unoptimized", file: f.file, fn: name, what: "", line: f.line, f: f, weight: f.steps, time: x, count: 0,
              msg: name + " isn't optimized: " + unopt[name] + runs(f) + timeSaid(x, "in it")})
  }
  // most time first where there are samples enough; else by code, then steps or allocations
  var order = {"hot-unoptimized": 0, "hot-alloc": 1, "hot-deopt": 2, "hot-generic": 3}
  out = sorted(out, fn(x, y) {
    if timed && x.time != y.time { return x.time > y.time }
    if order[x.code] != order[y.code] { return order[x.code] < order[y.code] }
    return x.weight > y.weight
  })
  var keys = {}
  for x in out {
    x.key = x.code + ":" + base(x.file) + ":" + x.fn + ":" + x.what
    keys[x.key] = true
    if x.f != nil { x.f.findings += 1 }
  }
  // the baseline: an earlier report's findings, by key, and its totals
  var fixed = []
  var was = nil
  var fresh = 0
  if o.baseline != nil {
    var before = {}
    var old = []
    for line in o.baseline.split("\n") {
      if line.trim() == "" { continue }
      var r = parseJson(line)
      if typeOf(r) != "map" { continue }
      if r.type == "finding" { before[r.key] = true  old.push(r) }
      if r.type == "perf" { was = {seconds: r.seconds, steps: r.steps, allocs: r.allocs} }
    }
    for x in out {
      x.status = before.has(x.key) ? "still" : "new"
      if x.status == "new" { fresh += 1 }
    }
    for r in old { if !keys.has(r.key) { fixed.push(r) } }
  }
  // where the time goes: the hottest functions, by time (or steps), findings or none
  var top = []
  for f in all { if hot(f) { top.push(f) } }
  top = sorted(top, fn(a, b) { return timed && a.own != b.own ? a.own > b.own : a.steps > b.steps })
  if len(top) > 8 { top = top.slice(0, 8) }
  return {findings: out, fixed: fixed, hot: top, timed: timed, totals: t, was: was, fresh: fresh, baseline: o.baseline != nil}
}

// a line's column: its first non-blank (the editors' file:line:col); source(file) -> its text | nil
fn colOf(sources: map, source: fn, file: str, line: num): num {
  if !sources.has(file) { sources[file] = (source(file) ?? "").split("\n") }
  var ls = sources[file]
  if line < 1 || line > len(ls) { return 1 }
  var l = ls[line - 1]
  var c = 0
  while c < len(l) && (l[c] == " " || l[c] == "\t") { c += 1 }
  return c < len(l) ? c + 1 : 1
}

// the report as fut perf prints it: lines of JSON (asJson), or file:line:col: warning: lines and a summary; here: the
// directory paths are shown relative to ("" none); source(file): a file's text (nil: none), for columns
pub fn render(r: map, asJson: bool, here: str, source: fn): str {
  var out = []
  var sources = {}
  fn shown(f) { return here != "" && f.find(here) == 0 ? f.slice(len(here), len(f)) : f }
  var t = r.totals
  if asJson {
    for x in r.findings {
      var o = {type: "finding", code: x.code, key: x.key, file: x.file, line: x.line, col: colOf(sources, source, x.file, x.line), fn: x.fn}
      if x.f != nil { o.fnLine = x.f.line  o.fnEnd = x.f.end  o.hash = x.f.hash  o.steps = x.f.steps }
      if x.count > 0 { o.allocs = x.count }
      if x.time >= 0 { o.time = parseNum(decimal(x.time)) }
      if x.status != nil { o.status = x.status }
      o.message = x.msg
      var help = explainCode(x.code)
      o.rule = help?.rule ?? ""
      o.fix = help?.fix ?? ""
      out.push(json(o))
    }
    for f in r.fixed { out.push(json({type: "fixed", code: f.code, key: f.key, file: f.file, line: f.line})) }
    for f in r.hot {
      var o = {type: "hot", fn: f.name, file: f.file, line: f.line, end: f.end, hash: f.hash, calls: f.calls, iters: f.iters, allocs: f.allocs}
      if r.timed { o.time = parseNum(decimal(100 * f.own / t.samples)) }
      o.findings = f.findings
      out.push(json(o))
    }
    var s = {type: "perf", findings: len(r.findings), seconds: parseNum(decimal(t.seconds)), steps: t.steps, allocs: t.allocs, samples: t.samples}
    if r.baseline { s.new = r.fresh  s.fixed = len(r.fixed)  s.was = r.was ?? {} }
    out.push(json(s))
  } else {
    for x in r.findings {
      out.push(shown(x.file) + ":{x.line}:" + str(colOf(sources, source, x.file, x.line)) + ": warning: " + (x.status == "new" ? "(new) " : "") + x.msg + " [" + x.code + "]")
    }
    for f in r.fixed { out.push(shown(f.file) + ":{f.line}: fixed: {f.message} [{f.code}]") }
    if len(r.hot) > 0 {
      out.push("where the time goes" + (r.timed ? "" : " (by calls and iterations: too few samples for time)") + ":")
      for f in r.hot {
        var share = r.timed ? pct(100 * f.own / t.samples) + " of the time" : pct(100 * f.steps / (t.steps > 0 ? t.steps : 1)) + " of the steps"
        var said = f.findings > 0 ? ", {f.findings} " + (f.findings == 1 ? "finding" : "findings") : ", nothing above: its cost is the work itself (the algorithm, or how often it runs)"
        out.push("  " + shown(f.file) + ":{f.line} {f.name}: " + share + said)
      }
    }
    if r.baseline {
      var w = r.was ?? {}
      out.push("since the baseline: {len(r.fixed)} fixed, {r.fresh} new; wall " + decimal(w.seconds ?? 0) + " s -> " + decimal(t.seconds) +
               " s, allocations " + decimal(w.allocs ?? 0) + " -> {t.allocs}, steps " + decimal(w.steps ?? 0) + " -> {t.steps}")
    }
    out.push(len(r.findings) == 0 ? "nothing found in hot code ({t.steps} steps, {t.allocs} allocations)" : "{len(r.findings)} in hot code: fut explain <code> for the rule and fix")
  }
  return out.join("\n")
}

fn main() {
  var a = args()
  var o = {json: false, check: false, baseline: nil, main: nil, profile: nil}
  var i = 0
  while i < len(a) {
    var x = a[i]
    if x == "--json" { o.json = true }
    else if x == "--check" { o.check = true }
    else if x == "--baseline" && i + 1 < len(a) { i += 1  o.baseline = a[i] }
    else if x == "--main" && i + 1 < len(a) { i += 1  o.main = a[i] }
    else { o.profile = x }
    i += 1
  }
  if o.profile == nil {
    printErr("usage: fut std/tools/perf.fut -- [--json] [--check] [--baseline report.json] [--main file.fut] run.prof")
    exit(2)
  }
  var text = readFile(o.profile)
  if text == nil { printErr("fut perf: can't read {o.profile}")  exit(2) }
  var base = nil
  if o.baseline != nil {
    base = readFile(o.baseline)
    if base == nil { printErr("fut perf: can't read the baseline {o.baseline}")  exit(2) }
  }
  var r = report(text, {baseline: base, main: o.main})
  if r.error != nil { printErr("fut perf: " + r.error)  exit(2) }
  var here = cwd() + "/"
  print(render(r, o.json, here, fn(f) { return readFile(f) }))
  var failed = o.baseline != nil ? r.fresh > 0 : len(r.findings) > 0
  if o.check && failed { exit(1) }
}
