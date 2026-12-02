// fut --profile: exact counts per function, frames, allocation sites, --time, counters, gpu fns run on the CPU,
// --pass samples; expect allocs' failure; OSR's one compile for several loops. The same numbers natively and in wasm.
import "commands.fut" as c

fn prog(name: str): str { return c.program("profile/" + name) }

// fut --profile out args... file: {r: its result, recs: the profile's records}
fn profile(name: str, file: str, args?): map {
  var d = c.scratch("profile_" + name)
  var out = d + "/out.prof"
  writeFile(out, "")
  var r = c.fut(["--profile", out] + (args ?? []), file)
  var recs = []
  for l in c.lines(readFile(out) ?? "") { recs.push(parseJson(l)) }
  c.removeTree(d)
  return {r: r, recs: recs}
}
fn ofType(recs: list, t: str): list {
  var out = []
  for x in recs { if x.type == t { out.push(x) } }
  return out
}
fn byName(recs: list): map {
  var m = {}
  for x in ofType(recs, "fn") { m[x.name] = x }
  return m
}
fn last(name: str): str {
  var parts = name.split(".")
  return parts[len(parts) - 1]
}

test "fut --profile: exact calls, iterations and allocations per function, keyed by fut map's hashes" {
  var p = profile("counts", prog("profile.fut"))
  expect p.r.code == 0 && p.r.out == "285 4 9\n3257\n" && p.recs[0].type == "profile"
  var want = {"P.bump": [5, 0, 5], sq: [10, 0, 0], sum: [1, 10, 0], deep: [16, 0, 0], catcher: [1, 4, 5], apply: [1, 3, 0],
              score: [12, 1200, 12], crunch: [3, 12, 0], main: [1, 30, 10], "fn@49": [3, 0, 0]}
  var fns = byName(p.recs)
  var wrong = []
  for k in want {
    var f = fns[k] ?? {}
    if json([f.calls, f.iters, f.allocs]) != json(want[k]) { wrong.push("{k}: {[f.calls, f.iters, f.allocs]}") }
  }
  expect wrong == [] && len(fns.keys()) == len(want.keys())
  var hash = {}
  var deep = {}
  for x in c.jsonLines(c.fut(["map", "--json"], prog("profile.fut")).out) {
    if x.type == "fn" || x.type == "method" { hash[x.name] = x.hash }
    if x.deep != nil { deep[x.name] = x.deep }
  }
  var bad = []
  var opened = []
  for k in fns {
    var f = fns[k]
    if f.deepOpen { opened.push(k) }
    if k.has("@") { continue }
    if f.hash != hash[last(k)] || f.deep != deep[last(k)] { bad.push(k) }
  }
  expect bad == [] && opened == ["apply"]
}

test "fut --profile: each frame's steps and allocations, and calls and iterations per frame as histograms" {
  var p = profile("frames", prog("frames.fut"))
  var frames = []
  for x in ofType(p.recs, "frame") { frames.push("{x.steps}/{x.allocs}") }
  expect p.r.code == 0 && frames == ["21/11", "21/11", "21/11", "2001/1001", "21/11", "21/11"]
  expect ofType(p.recs, "frames")[0].n == 6
  var fns = byName(p.recs)
  expect fns.particle.callsPerFrame == {"8": 5, "512": 1} && fns.update.itersPerFrame == {"8": 5, "512": 1}
  expect fns.particle.itersPerFrame == nil
}

test "fut --profile: allocation sites by function, line and kind, and how many a collection found still reachable" {
  var p = profile("sites", prog("sites.fut"))
  var sites = {}
  var total = 0
  for x in ofType(p.recs, "allocsite") {
    sites["{x.name}:{x.line}:{x.kind}"] = x
    total += x.count
  }
  expect p.r.code == 0
  var want = {"keep:4:P": 100003, "keep:3:list": 2, "churn:10:list": 400000, "both:17:closure": 1, "both:18:list": 1}
  var wrong = []
  for k in want { if sites[k]?.count != want[k] { wrong.push("{k}: {sites[k]?.count}") } }
  expect wrong == []
  var kept = sites["keep:4:P"]
  var churned = sites["churn:10:list"]
  var ki = -1
  var ci = -1
  for i in 0..len(p.recs) {
    if p.recs[i].type == "allocsite" && p.recs[i].name == "keep" && p.recs[i].line == 4 { ki = i }
    if p.recs[i].type == "allocsite" && p.recs[i].name == "churn" && p.recs[i].line == 10 { ci = i }
  }
  expect ci < ki && (kept.survived ?? 0) + (kept.young ?? 0) >= 100000 && (churned.survived ?? 0) < 1000
  expect total == p.recs[0].allocs
}

test "expect allocs: a failure names what the block made, by kind (an instance by its class)" {
  var r = run({source: "class P \{ var x = 0 }\ntest \"a\" \{\n  expect allocs \{ var a = [P(), P()] } == 0\n}\n", args: ["test"], timeout: 120})
  expect r.code != 0 && (r.out + r.err).has("made 2 P, 1 list")
}

test "fut --profile --time small,work: those functions timed, each call; with and without their timed callees" {
  var p = profile("time", prog("time.fut"), ["--time", "small,work"])
  var fns = byName(p.recs)
  expect p.r.code == 0 && p.recs[0].pass == "time" && len(fns.keys()) == 2
  var small = fns.small
  var work = fns.work
  expect small.calls == 300000 && work.calls == 300 && work.iters == 300000
  var sc = 0
  var wc = 0
  for k in small.callUs { sc += small.callUs[k] }
  for k in work.callUs { wc += work.callUs[k] }
  expect sc == 300000 && wc == 300
  expect work.selfMs > 0 && work.selfMs < work.ms && small.selfMs == small.ms
}

test "fut --profile: profileCount's counters each frame and in all; a gpu fn run on the CPU, its lanes and gathers" {
  var p = profile("counters", prog("counters.fut"))
  var hits = []
  for x in ofType(p.recs, "frame") { hits.push(x.counters?.hits) }
  var summary = ofType(p.recs, "frames")[0] ?? {}
  var gpu = ofType(p.recs, "gpu")[0] ?? {}
  expect p.r.code == 0 && p.r.out.trim() == "5" && p.recs[0].counters.hits == 33 && hits == [1, 11, 21]
  expect summary.counters.hits == {p50: 11, p95: 21, max: 21}
  expect gpu.name == "odd" && gpu.invocations == 4096 && gpu.byLane == 1024 && gpu.gathers == 64 && gpu.alone == 0
  expect gpu.laneFill > 0.7 && gpu.laneFill < 0.8 && gpu.hash != nil
}

test "fut --profile --pass samples: own samples and callers', lines and stacks natively; wasm can't be interrupted, and says so" {
  var p = profile("samples", prog("samples.fut"), ["--pass", "samples"])
  if c.WASM {
    expect p.r.code == 2 && p.r.err.has("can't be interrupted")
    return
  }
  var head = p.recs[0] ?? {}
  var fns = byName(p.recs)
  var spin = fns.spin ?? {}
  var stacks = {}
  var line3 = false
  for x in p.recs {
    if x.type == "stack" { stacks[x.stack] = x.n }
    if x.type == "line" && x.line == 3 { line3 = true }
  }
  expect p.r.code == 0 && head.pass == "samples" && head.samples >= 50 && spin.self > head.samples / 2
  expect fns.work.total == head.samples - head.outside - (fns.main?.self ?? 0) && (stacks["main;work;spin"] ?? 0) > 0
  expect spin.line == 1 && spin.end == 5 && len(spin.hash ?? "") == 12 && line3
}

test "OSR: one compile has ways into a function's several outermost loops" {
  var osr = []
  if c.WASM {  // (wasm: OSR code carries on in itself at each loop it reaches)
    var r = c.fut(["-v"], prog("osr_many.fut"))
    for l in c.lines(r.err) { if l.has("OSR into three") { osr.push(l) } }
    expect r.out == "[135, 999103, 8595]\n"
    expect osr == ["[fut] opt: OSR into three, loop 0", "[fut] opt: OSR into three, loop 1 (with another's)", "[fut] opt: OSR into three, loop 2 (with another's)"]
  } else {  // (natively a frame that comes to a loop another frame's compile has a way into takes it; the sampler moves
            // frames, so whether the inner call gets there first can vary, but never a second compile)
    var r = c.fut(["-v"], c.ROOT + "/tests/osr.fut")
    var bad = []
    for l in c.lines(r.err) { if l.has("OSR into phases") && l.has("loop 1") && !l.has("(with another's)") { bad.push(l) } }
    expect r.code == 0 && r.out.has("991552") && bad == []
  }
}

test "Wasm OSR: medium loops tier up across calls" {
  if !c.WASM { return }
  var r = c.fut(["-v"], prog("osr_repeated.fut"))
  expect r.code == 0 && r.out == "17997000\n17997000\n"
  expect r.err.has("OSR into sum, loop 0")
}
