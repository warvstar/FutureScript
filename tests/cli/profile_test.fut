// fut's profiling commands, run on programs/ (fut perf: perf_test.fut): fut map --gpu, --evidence, --warm, the hitch record, --ablate,
// fut profile diff and import, FUT_PERF_MAP, --keep-if-slower, --passes (--causal: causal_test.fut). Natively (each
// runs fut again).
import "cli.fut" as cli

test "fut map --gpu: could each function be a gpu fn, how exact, how hot" {
  var d = cli.scratch("map_gpu")
  var src = cli.program("map_gpu.fut")
  var prof = d + "/c.prof"
  expect cli.fut(["--profile", prof, src]).code == 0
  var r = cli.fut(["map", "--gpu", "--json", "--profile", prof, src])
  expect r.code == 0
  var fns = {}
  for x in cli.all(cli.jsonLines(r.out), "fn") { if (x.file ?? "").has("map_gpu.fut") { fns[x.name] = x } }
  expect fns.tint.gpu == "fn" && fns.tint.exact == "exact" && fns.shade.exact == "tolerance"
  expect fns.add.gpu == "could" && fns.add.exact == "exact" && fns.add.calls == 3000
  expect fns.lerp.exact == "tolerance" && fns.wave.exact == "tolerance" && fns.wave.exactLine == 3
  expect fns.greet.gpu == "no" && fns.fact.gpu == "no" && fns.scaled.gpu == "no" && fns.scaled.gpuWhyLine == 10
  var t = cli.fut(["map", "--gpu", "--profile", prof, src])
  expect t.out.has("fn add(a, b)") && t.out.has("3000 a frame: a candidate")
  cli.removeTree(d)
}

test "fut --evidence f: f in f64 and f32 on a replay, and where the runs part" {
  var d = cli.scratch("evidence")
  var src = cli.program("evidence.fut")
  expect cli.fut(["--record", d + "/e.log", src]).code == 0
  var r = cli.fut(["--replay", d + "/e.log", "--profile", d + "/e.prof", "--evidence", "step", src])
  expect r.code == 0
  var recs = cli.records(d + "/e.prof")
  var ev = cli.first(recs, "evidence")
  var pt = cli.first(recs, "parted")
  expect ev.name == "step" && ev.calls == 2000 && ev.maxRel > 0 && ev.maxRel < 0.000001
  expect pt.frames == 20 && pt.frame == 0
  cli.removeTree(d)
}

test "fut --warm run.prof: what the profiled run took to tier 2 starts nearly hot" {
  var d = cli.scratch("warm")
  var prof = d + "/w.prof"
  expect cli.fut(["--profile", prof, cli.program("warm_hot.fut")]).code == 0
  var warm = cli.fut(["-v", "--warm", prof, cli.program("warm.fut")])
  var cold = cli.fut(["-v", cli.program("warm.fut")])
  expect (readFile(prof) ?? "").has("\{\"type\":\"tier\",\"name\":\"step\"\}")
  expect (warm.out + warm.err).has("tier 2: step") && !(cold.out + cold.err).has("tier 2: step")
  cli.removeTree(d)
}

test "fut --profile: a slow frame's hitch record names its collections; isolates' sends counted" {
  var d = cli.scratch("hitch")
  var prof = d + "/h.prof"
  expect cli.fut(["--profile", prof, cli.program("hitch.fut")]).code == 0
  var recs = cli.records(prof)
  var cs = recs[0].counters ?? {}
  expect cs["isolate.sends"] == 5 && cs["isolate.spawns"] == 1 && (cs["isolate.sendBytes"] ?? 0) > 0
  expect (cs["gc.collections"] ?? 0) >= 1 && (cli.first(recs, "events").kinds ?? {}).has("gc")
  var hitch = {}
  for x in cli.all(recs, "hitch") { if x.n == 20 { hitch = x } }
  var named = false
  for e in hitch.events ?? [] { if e.kind == "gc" && (e.name ?? "").has("KB kept") { named = true } }
  expect named
  cli.removeTree(d)
}

test "fut --ablate f: what f's work costs, on a replay; an impure f can't be" {
  var d = cli.scratch("ablate")
  var src = cli.program("ablate.fut")
  var log = d + "/a.log"
  expect cli.fut(["--record", log, src]).code == 0
  expect cli.fut(["--replay", log, "--profile", d + "/a.prof", "--ablate", "heavy", src]).code == 0
  var abl = cli.first(cli.records(d + "/a.prof"), "ablation")
  expect abl.calls == 4000 && abl.sameEnd == true && abl.share > 0.5
  var impure = cli.fut(["--replay", log, "--profile", d + "/b.prof", "--ablate", "bump", src])
  expect impure.code != 0 && impure.err.has("isn't pure")
  // a result of lists, maps and an f32s comes back the same
  var shaped = cli.program("ablate_shaped.fut")
  expect cli.fut(["--record", d + "/s.log", shaped]).code == 0
  expect cli.fut(["--replay", d + "/s.log", "--profile", d + "/s.prof", "--ablate", "shape", shaped]).code == 0
  var s = cli.first(cli.records(d + "/s.prof"), "ablation")
  expect s.calls == 500 && s.sameEnd == true
  cli.removeTree(d)
}

test "fut profile diff and import, FUT_PERF_MAP, --keep-if-slower" {
  var d = cli.scratch("tools")
  var a = cli.program("tools_a/g.fut")
  var pa = d + "/a.prof"
  var pb = d + "/b.prof"
  cli.fut(["--profile", pa, a])
  cli.fut(["--profile", pb, cli.program("tools_b/g.fut")])
  // why each function moved: its code, its callees, or neither
  var rows = {}
  for x in cli.all(cli.jsonLines(cli.fut(["profile", "diff", pa, pb, "--json"]).out), "fn") { rows[x.name] = x }
  expect rows.other?.code == "unchanged" && rows.other.iters == [1000, 5000]
  expect rows.leaf?.code == "changed" && rows.mid?.code == "callees changed"
  // a .cpuprofile's fut functions
  expect cli.fut(["profile", "import", cli.program("tools.cpuprofile"), "-o", d + "/c.prof"]).code == 0
  var recs = cli.records(d + "/c.prof")
  var fns = {}
  for x in cli.all(recs, "fn") { fns[x.name] = x }
  expect recs[0].samples == 5 && (fns.leaf ?? {})["self"] == 3 && fns.mid?.total == 4
  var stacked = false
  for x in cli.all(recs, "stack") { if x.stack == "<top>;mid;leaf" && x.n == 3 { stacked = true } }
  expect stacked
  // FUT_PERF_MAP: /tmp/perf-<pid>.map names JIT code for perf and the like
  var e = environment()
  e.FUT_PERF_MAP = "1"
  var pid = startProcess({cmd: [futPath(), a], env: e})
  while readOutput(pid) != nil {}
  expect waitProcess(pid).code == 0
  var map = "/tmp/perf-{pid}.map"
  var perf = readFile(map) ?? ""
  removeFile(map)
  expect perf.has(" mid (") && perf.has(" leaf (")
  // --keep-if-slower: a session's log and profile kept only if it was slow
  cli.fut(["--record", d + "/s.log", "--profile", d + "/s.prof", "--pass", "wall", "--keep-if-slower", "100000", a])
  cli.fut(["--record", d + "/t.log", "--profile", d + "/t.prof", "--pass", "wall", "--keep-if-slower", "0.000001", a])
  expect !cli.exists(d + "/s.log") && !cli.exists(d + "/s.prof") && cli.exists(d + "/t.log") && cli.exists(d + "/t.prof")
  cli.removeTree(d)
}

test "fut --profile --passes: a replay per pass, all ending in the same state" {
  var d = cli.scratch("passes")
  var src = cli.program("passes.fut")
  var log = d + "/p.log"
  var out = d + "/p.prof"
  expect cli.fut(["--record", log, src]).code == 0
  var r = cli.fut(["--replay", log, "--profile", out, "--passes", "counts,samples,wall", "--repeat", "2", src])
  expect r.code == 0 && r.out == "4\n"
  var heads = cli.all(cli.records(out), "profile")
  expect len(heads) == 3 && heads[0].pass == "counts" && heads[1].pass == "samples" && heads[2].pass == "wall"
  expect heads[0].state == heads[1].state && heads[1].state == heads[2].state && heads[1].runs == 2
  // without a replay, --passes won't; and two runs of a random program end in other states
  var lone = cli.fut(["--profile", out, "--passes", "counts", src])
  expect lone.code == 2 && lone.err.has("--replay")
  for k in ["a", "b"] { cli.fut(["--profile", d + "/{k}.prof", "--pass", "wall", src]) }
  expect cli.records(d + "/a.prof")[0].state != cli.records(d + "/b.prof")[0].state
  cli.removeTree(d)
}
