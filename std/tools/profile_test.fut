import "profile.fut" as profile

fn lines(recs) {
  var out = []
  for r in recs { out.push(json(r)) }
  return out.join("\n")
}

var A = lines([
  {type: "profile", pass: "counts", seconds: 1.5},
  {type: "fn", file: "/a/g.fut", name: "leaf", line: 1, hash: "l1", deep: "l1", calls: 100, iters: 0},
  {type: "fn", file: "/a/g.fut", name: "mid", line: 2, hash: "m1", deep: "m1", calls: 100, iters: 0},
  {type: "fn", file: "/a/g.fut", name: "other", line: 3, hash: "o1", deep: "o1", calls: 10, iters: 1000},
  {type: "fn", file: "/a/g.fut", name: "same", line: 4, hash: "s1", deep: "s1", calls: 5, iters: 0}
])
var B = lines([
  {type: "profile", pass: "counts", seconds: 2},
  {type: "fn", file: "/b/g.fut", name: "leaf", line: 1, hash: "l2", deep: "l2", calls: 500, iters: 0},
  {type: "fn", file: "/b/g.fut", name: "mid", line: 2, hash: "m1", deep: "m2", calls: 500, iters: 0},
  {type: "fn", file: "/b/g.fut", name: "other", line: 3, hash: "o1", deep: "o1", calls: 10, iters: 5000},
  {type: "fn", file: "/b/g.fut", name: "same", line: 4, hash: "s1", deep: "s1", calls: 5, iters: 0}
])

test "diff: why each function moved" {
  var rows = {}
  for l in profile.diff(A, B, true).text.split("\n") {
    var r = parseJson(l)
    if r.type == "fn" { rows[r.name] = r }
  }
  expect rows.leaf.code == "changed" && rows.mid.code == "callees changed" && rows.other.code == "unchanged"
  expect rows.other.iters == [1000, 5000] && !rows.has("same")
  var text = profile.diff(A, B, false).text
  expect text.has("// counts pass: 1.5 s -> 2 s") && text.has("g.fut:3 other: 1010 -> 5010 steps (+4000); its code and its callees' unchanged")
}

test "diff: passes of one kind, each" {
  expect profile.diff(A, lines([{type: "profile", pass: "wall", seconds: 1}]), false).error.has("no pass in common")
  var two = A + "\n" + lines([{type: "profile", pass: "wall", seconds: 1}])
  var text = profile.diff(two, two, false).text
  expect text.has("// counts pass") && text.has("// wall pass")
}

test "import: a .cpuprofile's fut functions" {
  var cpu = {startTime: 0, endTime: 5000000, nodes: [
    {id: 1, callFrame: {functionName: "(root)"}, children: [2, 5]},
    {id: 2, callFrame: {functionName: "<top>@0"}, children: [3]},
    {id: 3, callFrame: {functionName: "mid@4"}, children: [4]},
    {id: 4, callFrame: {functionName: "leaf@7"}},
    {id: 5, callFrame: {functionName: "(garbage collector)"}}
  ], samples: [4, 4, 4, 3, 5]}
  var recs = []
  for l in profile.importCpuprofile(json(cpu)).text.split("\n") { if l != "" { recs.push(parseJson(l)) } }
  var fns = {}
  for r in recs { if r.type == "fn" { fns[r.name] = r } }
  expect recs[0].samples == 5 && recs[0].outside == 1 && recs[0].seconds == 5
  expect fns.leaf["self"] == 3 && fns.mid.total == 4 && fns.mid["self"] == 1
  var stacks = {}
  for r in recs { if r.type == "stack" { stacks[r.stack] = r.n } }
  expect stacks["<top>;mid;leaf"] == 3 && stacks["<top>;mid"] == 1
  expect profile.importCpuprofile("\{\}").error.has("isn't a .cpuprofile")
}
