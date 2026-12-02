// fut profile diff and fut profile import, as fut programs (fut runs this: fut std/tools/profile.fut -- diff a.prof
// b.prof [--json] | import x.cpuprofile -o out.prof).
import "perf.fut" as perf

fn base(f: str): str {
  var parts = f.split("/")
  return parts[len(parts) - 1]
}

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
    if j >= len(b) || (i < len(a) && !before(b[j], a[i])) { out.push(a[i])  i += 1 } else { out.push(b[j])  j += 1 }
  }
  return out
}

fn records(text: str): list {
  var out = []
  for line in text.split("\n") {
    if line.trim() == "" { continue }
    var r = parseJson(line)
    if typeOf(r) == "map" { out.push(r) }
  }
  return out
}

var METRICS = ["calls", "iters", "allocs", "self", "total", "ms", "selfMs"]

// a profile's passes, each {pass, seconds, samples (fut's: outside left out), counters, fns: "file name" -> {file (its
// name alone), name, hash, deep, line, m: metric -> number}} (a file from --passes has several, one after another)
fn passes(text: str): list {
  var out = []
  for r in records(text) {
    if r.type == "profile" {
      out.push({pass: r.pass, seconds: r.seconds ?? 0, samples: (r.samples ?? 0) - (r.outside ?? 0), counters: r.counters ?? {}, fns: {}})
    } else if r.type == "fn" && len(out) > 0 {
      var m = {}
      for k in METRICS { if r.has(k) { m[k] = r[k] } }
      var f = {file: base(r.file ?? ""), name: r.name ?? "", hash: r.hash ?? "", deep: r.deep ?? "", line: r.line ?? 0, m: m}
      out[len(out) - 1].fns[f.file + " " + f.name] = f
    }
  }
  return out
}

fn sameNumbers(a: map, b: map): bool {
  if len(a) != len(b) { return false }
  for k in a { if !b.has(k) || a[k] != b[k] { return false } }
  return true
}

fn g3(x: num): str { return perf.decimal(x, 3) }

// one pass of each, compared: the lines fut profile diff prints for it
fn diffPass(pa: map, pb: map, asJson: bool): list {
  var fileless = false
  for p in [pa, pb] { for k in p.fns { if p.fns[k].file == "" { fileless = true } } }
  if fileless {  // (an imported .cpuprofile names functions only: match by name)
    for p in [pa, pb] {
      var byName = {}
      for k in p.fns { byName[p.fns[k].name] = p.fns[k] }
      p.fns = byName
    }
  }
  // the measure each function is ranked by: its steps (exact), its share of the samples, or its timed ms
  var counts = pa.pass == "counts"
  var samples = pa.pass == "samples"
  fn measure(p, f) {
    if f == nil { return 0 }
    if counts { return f.m.has("calls") ? f.m.calls + (f.m.iters ?? 0) : 0 }
    if samples { return p.samples > 0 && f.m.has("self") ? 100 * f.m["self"] / p.samples : 0 }
    return f.m.selfMs ?? 0
  }
  var unit = counts ? "steps" : samples ? "% of fut's samples" : "ms"
  var keys = {}
  for k in pa.fns { keys[k] = true }
  for k in pb.fns { keys[k] = true }
  var rows = []
  for k in sorted(keys.keys(), fn(x, y) { return x < y }) {
    var x = pa.fns[k]
    var y = pb.fns[k]
    var r = {a: x, b: y, from: measure(pa, x), to: measure(pb, y)}
    r.why = x == nil ? "new" : y == nil ? "gone" : x.hash == "" || y.hash == "" ? "unknown" : x.hash != y.hash ? "changed" : x.deep != "" && x.deep != y.deep ? "callees changed" : "unchanged"
    var same = r.from == r.to && (!counts || (x != nil && y != nil && sameNumbers(x.m, y.m)))
    if same && (r.why == "unchanged" || !counts) { continue }  // (nothing to say: a function whose deep hash held needn't be measured again)
    rows.push(r)
  }
  fn moved(r) { var d = r.to - r.from  return d < 0 ? -d : d }
  rows = sorted(rows, fn(x, y) { return moved(x) > moved(y) })
  var out = []
  if asJson {
    out.push(json({type: "diff", pass: pa.pass, seconds: [parseNum(g3(pa.seconds)), parseNum(g3(pb.seconds))], unit: unit}))
    for r in rows {
      var f = r.b ?? r.a
      var o = {type: "fn", file: f.file, name: f.name, line: f.line, code: r.why, from: parseNum(g3(r.from)), to: parseNum(g3(r.to))}
      for k in METRICS {
        var ha = r.a != nil && r.a.m.has(k)
        var hb = r.b != nil && r.b.m.has(k)
        if ha || hb { o[k] = [ha ? r.a.m[k] : 0, hb ? r.b.m[k] : 0] }
      }
      out.push(json(o))
    }
    var cs = {}
    for k in pa.counters { cs[k] = true }
    for k in pb.counters { cs[k] = true }
    for k in sorted(cs.keys(), fn(x, y) { return x < y }) {
      var x = pa.counters[k] ?? 0
      var y = pb.counters[k] ?? 0
      if typeOf(x) == "number" && typeOf(y) == "number" && x != y { out.push(json({type: "counter", name: k, from: x, to: y})) }
    }
  } else {
    out.push("// " + pa.pass + " pass: " + g3(pa.seconds) + " s -> " + g3(pb.seconds) + " s; functions by the change in their " + unit)
    var shown = 0
    for r in rows {
      shown += 1
      if shown > 30 { out.push("  ... and {len(rows) - 30} more (--json: all of them)")  break }
      var f = r.b ?? r.a
      var d = r.to - r.from
      var why = r.why == "unchanged" ? "its code and its callees' unchanged: its callers or the input moved it"
              : r.why == "callees changed" ? "its own code unchanged; a function it calls changed"
              : r.why == "changed" ? "its code changed" : r.why == "unknown" ? "(no hashes: an import)" : r.why
      if d == 0 { why += ", the same counts" }
      var at = r.a != nil && r.a.file != "" ? r.a : f
      out.push("  " + (at.file == "" ? "" : at.file + ":{at.line} ") + f.name + ": " + g3(r.from) + " -> " + g3(r.to) + " " + unit + " (" + (d > 0 ? "+" : "") + g3(d) + "); " + why)
    }
    if len(rows) == 0 { out.push("  nothing moved") }
  }
  return out
}

// fut profile diff: what moved between two profiles (their texts), pass by pass (each the two have in common, in a's
// order), by declaration: each function is keyed by its file's name and its own, and its hashes say why it moved: its
// own code changed (hash), or only what it calls did (deep), or neither did and its callers or the input moved it.
// {text} or {error}
pub fn diff(a: str, b: str, asJson: bool): map {
  var xs = passes(a)
  var ys = passes(b)
  if len(xs) == 0 || len(ys) == 0 { return {error: "a profile has no pass"} }
  var out = []
  for pa in xs {
    for pb in ys {
      if pb.pass == pa.pass {
        for l in diffPass(pa, pb, asJson) { out.push(l) }
        break
      }
    }
  }
  if len(out) == 0 { return {error: "no pass in common (" + xs[0].pass + "; " + ys[0].pass + "): compare passes of one kind"} }
  return {text: out.join("\n")}
}

// fut profile import: Chrome's (or Node's --cpu-prof) profile of fut.wasm (its JSON text), as a samples pass. fut.wasm's
// functions are named name@slot in its name section, so samples in them are a fut function's; the rest (fut's runtime,
// JavaScript, the browser) are "outside", as a native samples pass counts time outside fut. {text} or {error}
pub fn importCpuprofile(text: str): map {
  var root = parseJson(text)
  if typeOf(root) != "map" || typeOf(root.nodes) != "list" || typeOf(root.samples) != "list" {
    return {error: "it isn't a .cpuprofile (Chrome's, or node --cpu-prof's): no nodes and samples"}
  }
  var ns = {}  // id -> {name, parent, fut}
  fn node(id) {
    if !ns.has(id) { ns[id] = {name: "", parent: -1, fut: false} }
    return ns[id]
  }
  for n in root.nodes {
    if n.id == nil || n.callFrame == nil { continue }
    var x = node(n.id)
    x.name = n.callFrame.functionName ?? ""
    var at = -1
    for i in 0..len(x.name) { if x.name[i] == "@" { at = i } }
    var tail = at >= 0 ? x.name.slice(at + 1, len(x.name)) : ""
    x.fut = tail != "" && parseNum(tail) != nil && tail.find(".") < 0 && tail.find("-") < 0  // (fut.wasm's name@slot)
    if x.fut { x.name = x.name.slice(0, at) }
    for k in n.children ?? [] { node(k).parent = n.id }
  }
  var taken = 0
  var outside = 0
  var fns = {}     // name -> {self, total}
  var stacks = {}  // "a;b;c" -> n
  for s in root.samples {
    if !ns.has(s) { continue }
    var leaf = ns[s]
    if leaf.name == "(idle)" || leaf.name == "(program)" || leaf.name == "(garbage collector)" {
      if leaf.name != "(idle)" { taken += 1  outside += 1 }
      continue
    }
    taken += 1
    var chain = []  // the fut frames, innermost first
    var id = s
    while id >= 0 && len(chain) < 512 && ns.has(id) {
      var n = ns[id]
      if n.fut { chain.push(n.name) }
      id = n.parent
    }
    if len(chain) == 0 || !leaf.fut {  // (in fut's runtime, JavaScript or the browser: outside, as natively)
      outside += 1
      if len(chain) == 0 { continue }
    } else {
      var f = fns[chain[0]] ?? {own: 0, total: 0}
      f.own += 1
      fns[chain[0]] = f
    }
    var seen = {}
    var st = ""
    var i = len(chain) - 1
    while i >= 0 {
      var name = chain[i]
      if !seen.has(name) {
        seen[name] = true
        var f = fns[name] ?? {own: 0, total: 0}
        f.total += 1
        fns[name] = f
      }
      st = st == "" ? name : st + ";" + name
      i -= 1
    }
    stacks[st] = (stacks[st] ?? 0) + 1
  }
  var secs = root.startTime != nil && root.endTime != nil ? (root.endTime - root.startTime) / 1e6 : 0
  var out = [json({type: "profile", version: 1, pass: "samples", imported: "cpuprofile", seconds: parseNum(perf.decimal(secs, 6)), samples: taken, outside: outside})]
  var names = sorted(fns.keys(), fn(x, y) { return x < y })
  for name in sorted(names, fn(x, y) { return fns[x].total > fns[y].total }) {  // (no file or line: a .cpuprofile names fut.wasm's functions only)
    out.push(json({type: "fn", file: "", name: name, "self": fns[name].own, total: fns[name].total}))
  }
  for st in sorted(stacks.keys(), fn(x, y) { return x < y }) { out.push(json({type: "stack", stack: st, n: stacks[st]})) }
  return {text: out.join("\n") + "\n"}
}

fn main() {
  var a = args()
  var usage = "usage: fut profile diff a.prof b.prof [--json]\n       fut profile import x.cpuprofile -o out.prof"
  if len(a) >= 3 && a[0] == "diff" && (len(a) == 3 || (len(a) == 4 && a[3] == "--json")) {
    var x = readFile(a[1])
    var y = readFile(a[2])
    if x == nil || y == nil { printErr("fut profile diff: can't read the profile " + (x == nil ? a[1] : a[2]))  exit(2) }
    var r = diff(x, y, len(a) == 4)
    if r.error != nil { printErr("fut profile diff: {a[1]} and {a[2]}: " + r.error)  exit(2) }
    print(r.text)
  } else if len(a) == 4 && a[0] == "import" && a[2] == "-o" {
    var text = readFile(a[1])
    if text == nil { printErr("fut profile import: can't read {a[1]}")  exit(2) }
    var r = importCpuprofile(text)
    if r.error != nil { printErr("fut profile import: {a[1]}: " + r.error)  exit(2) }
    writeFile(a[3], r.text)
  } else {
    printErr(usage)
    exit(2)
  }
}
