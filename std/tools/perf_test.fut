import "perf.fut" as perf

// a profile as fut --passes counts,wall,samples writes one, cut down: kept's Q escapes, gone's P doesn't, mixed's +
// isn't on numbers, big isn't optimized, go's check kept failing
var PROFILE = [
  {type: "profile", pass: "counts", seconds: 1, allocs: 400000},
  {type: "fn", file: "/p/a.fut", name: "gone", line: 3, end: 7, hash: "g1", calls: 3000, iters: 300000, allocs: 0},
  {type: "fn", file: "/p/a.fut", name: "kept", line: 8, end: 12, hash: "k1", calls: 3000, iters: 300000, allocs: 300000},
  {type: "fn", file: "/p/a.fut", name: "mixed", line: 13, end: 17, hash: "m1", calls: 3000, iters: 3000000, allocs: 90000},
  {type: "fn", file: "/p/a.fut", name: "big", line: 21, end: 26, hash: "b1", calls: 3000, iters: 300000, allocs: 3000},
  {type: "fn", file: "/p/a.fut", name: "go", line: 20, end: 20, hash: "o1", calls: 4000, iters: 40000, allocs: 0},
  {type: "allocsite", file: "/p/a.fut", name: "gone", kind: "P", line: 5, count: 300000, survived: 0},
  {type: "allocsite", file: "/p/a.fut", name: "kept", kind: "Q", line: 10, count: 300000, survived: 100},
  {type: "allocsite", file: "/p/a.fut", name: "mixed", kind: "string", line: 15, count: 90000, survived: 8},
  {type: "allocsite", file: "", name: "(top)", kind: "list", line: 30, count: 5000, survived: 0},
  {type: "profile", pass: "wall", seconds: 0.5},
  {type: "opt", in: "gone", file: "/p/a.fut", name: "gone", code: "4,5,6", alloc: "", generic: ""},
  {type: "opt", in: "kept", file: "/p/a.fut", name: "kept", code: "9,10,11", alloc: "10:new", generic: ""},
  {type: "opt", in: "mixed", file: "/p/a.fut", name: "mixed", code: "14,15,16", alloc: "15:generic", generic: "15:+:b"},
  {type: "unopt", file: "/p/a.fut", name: "big", line: 21, why: "opt: a long list"},
  {type: "unopt", file: "", name: "", line: 0, tier1: true},
  {type: "deopt", in: "go", file: "/p/a.fut", name: "get", line: 19, shape: 2, again: 1},
  {type: "profile", pass: "samples", seconds: 1, samples: 1000, outside: 0},
  {type: "fn", file: "/p/a.fut", name: "<top>", "self": 0, total: 1000},
  {type: "fn", file: "/p/a.fut", name: "mixed", line: 13, end: 17, hash: "m1", "self": 700, total: 700},
  {type: "fn", file: "/p/a.fut", name: "kept", line: 8, end: 12, hash: "k1", "self": 200, total: 200},
  {type: "line", file: "/p/a.fut", line: 15, "self": 650},
  {type: "line", file: "/p/a.fut", line: 10, "self": 150}
]

fn text(recs) {
  var out = []
  for r in recs { out.push(json(r)) }
  return out.join("\n")
}

fn byKey(r) {
  var m = {}
  for x in r.findings { m[x.key] = x }
  return m
}

test "what hot code shouldn't do, and why" {
  var r = perf.report(text(PROFILE), {})
  var f = byKey(r)
  expect f.has("hot-alloc:a.fut:kept:Q") && !f.has("hot-alloc:a.fut:gone:P")   // escaped, scalarized
  expect f["hot-alloc:a.fut:kept:Q"].msg.has("it escapes") && f["hot-alloc:a.fut:kept:Q"].time == 15
  expect f["hot-generic:a.fut:mixed:`+`"].msg.has("its right operand")
  expect f["hot-alloc:a.fut:mixed:string"].msg.has("+ on strings makes a string")
  expect f["hot-unoptimized:a.fut:big:"].msg.has("it has a long list")
  expect f["hot-deopt:a.fut:go:get"].msg.has("(get, inlined there)") && f["hot-deopt:a.fut:go:get"].msg.has("an f32s of 2")
  expect f["hot-alloc:a.fut:(top):list"].file == "/p/a.fut" && f["hot-alloc:a.fut:(top):list"].msg.has("move the loop into a function")
  expect r.findings[0].key == "hot-alloc:a.fut:mixed:string"   // the most time first
  expect r.hot[0].name == "mixed" && r.timed
}

test "a baseline: new, still and fixed" {
  var first = perf.render(perf.report(text(PROFILE), {}), true, "", fn(f) { return nil })
  var later = PROFILE.slice(0, len(PROFILE))
  for i in 0..len(later) {
    if later[i].type == "opt" && later[i].in == "kept" { later[i] = {type: "opt", in: "kept", file: "/p/a.fut", name: "kept", code: "9,10,11", alloc: "", generic: ""} }
  }
  var r = perf.report(text(later), {baseline: first})
  expect r.fresh == 0 && len(r.fixed) == 1 && r.fixed[0].key == "hot-alloc:a.fut:kept:Q"
  var shown = perf.render(r, false, "/p/", fn(f) { return nil })
  expect shown.has("a.fut:10: fixed: 300000 Q made here") && shown.has("since the baseline: 1 fixed, 0 new")
}

test "--json: each finding's rule and fix, the hot functions, a summary" {
  var lines = perf.render(perf.report(text(PROFILE), {}), true, "", fn(f) { return "fn a() \{\n  x\n\}" }).split("\n")
  var first = parseJson(lines[0])
  expect first.type == "finding" && first.rule.has("Warning") && first.fix != "" && first.fnLine == 13
  var last = parseJson(lines[len(lines) - 1])
  expect last.type == "perf" && last.findings == 6 && last.allocs == 400000
}

test "nothing hot" {
  var r = perf.report(text([{type: "profile", pass: "counts", allocs: 1}, {type: "profile", pass: "wall", seconds: 0}]), {})
  expect len(r.findings) == 0 && perf.render(r, false, "", fn(f) { return nil }).has("nothing found in hot code")
  expect perf.report(text([{type: "profile", pass: "counts"}]), {}).error.has("a wall pass")
}

test "numbers" {
  expect perf.decimal(99.72999) == "99.73" && perf.decimal(0.0545299) == "0.05453" && perf.decimal(3000) == "3000"
  expect perf.pct(0.05) == "under 0.1%" && perf.pct(8.33) == "8.3%" && perf.pct(61.2) == "61%" && perf.pct(0) == "0%"
}
