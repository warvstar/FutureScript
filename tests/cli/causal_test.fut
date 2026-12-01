// fut --causal, alone in its file: it measures frame rates, which other tests running beside it disturb (so a
// measurement that misses is taken again, up to 3 times)
import "cli.fut" as cli

fn measured(d: str): map {
  var gains = {}
  for f in ["heavy", "side"] {
    var p = d + "/c_{f}.prof"
    if cli.fut(["--profile", p, "--causal", f, "--speedups", "50", cli.program("causal.fut")]).code != 0 { return {} }
    for x in cli.all(cli.records(p), "causal") { if x.speedup == 50 { gains[f] = x.gain } }
  }
  return gains
}

test "fut --causal f: what speeding f up would give, the isolate waited on and the one off the critical path" {
  var d = cli.scratch("causal")
  var gains = {}
  for attempt in 0..3 {
    gains = measured(d)
    if gains.heavy != nil && gains.heavy > 0.4 && gains.side != nil && gains.side > -0.25 && gains.side < 0.25 { break }
  }
  expect gains.heavy != nil && gains.heavy > 0.4 && gains.side != nil && gains.side > -0.25 && gains.side < 0.25
  // f tiers up as it would unprofiled, its calls still timed (and in code that inlines it)
  var prof = d + "/hot.prof"
  var h = cli.fut(["-v", "--profile", prof, "--pass", "wall", "--causal", "work", "--causal-as", "0.5", cli.program("causal_tiered.fut")])
  expect h.out == "16050000\n" && h.err.has("tier 2: work") && cli.first(cli.records(prof), "causal").calls == 12000
  cli.removeTree(d)
}
