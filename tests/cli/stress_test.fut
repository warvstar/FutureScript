// FUT_DEOPT_STRESS: tests/opt_*.fut, every function optimized after two calls (FUT_HOT=2), give the same output with
// one check in three failing at random as well (Passes::stressGuards), which takes every resume point they have
import "cli.fut" as cli

// what a test file's `// expect: ` comments say it prints
fn expected(src: str): list {
  var want = []
  for l in src.split("\n") {
    var at = l.find("// expect:")
    if at >= 0 {
      var w = l.slice(at + 10, len(l))
      want.push(w.slice(0, 1) == " " ? w.slice(1, len(w)) : w)
    }
  }
  return want
}

test "tests/opt_*.fut under FUT_DEOPT_STRESS, two seeds: the output they expect" {
  var dir = cli.ROOT + "/tests"
  var runs = []
  for f in listDir(dir) {
    if f.slice(0, 4) != "opt_" || f.slice(len(f) - 4, len(f)) != ".fut" || cli.exists(dir + "/" + f.slice(0, len(f) - 4) + ".stderr") { continue }
    for seed in [1, 2] { runs.push({file: f, seed: seed}) }
  }
  expect len(runs) > 20
  var bad = []
  var at = 0
  while at < len(runs) {  // 8 at once
    var some = runs.slice(at, at + 8)
    var cmds = []
    for r in some {
      var e = environment()
      e.FUT_DEOPT_STRESS = "3,{r.seed}"
      e.FUT_HOT = "2"
      cmds.push({cmd: [futPath(), dir + "/" + r.file], env: e, timeout: 120})
    }
    var got = execAll(cmds)
    for k in 0..len(some) {
      var want = expected(readFile(dir + "/" + some[k].file))
      var out = cli.lines(got[k].out)
      if got[k].code != 0 || json(out) != json(want) {
        bad.push("{some[k].file} (seed {some[k].seed}): want {want}, got {out}: {got[k].err}")
      }
    }
    at += 8
  }
  expect bad == []
}
