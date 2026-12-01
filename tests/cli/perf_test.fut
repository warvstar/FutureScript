// fut perf, run on programs/perf.fut and programs/perf_clean.fut (natively: it runs fut again)
import "cli.fut" as cli

fn starts(s: str, p: str): bool { return s.slice(0, len(p)) == p }

test "fut perf: what hot code does that it shouldn't, each with its code; --check, a baseline, a saved profile" {
  var d = cli.scratch("perf")
  var p = cli.program("perf.fut")
  var r = cli.fut(["perf", "--json", p])
  expect r.code == 0
  var found = {}
  var fs = {}
  for x in cli.all(cli.jsonLines(r.out), "finding") {
    found["{x.code}:{x.line}"] = true
    fs[x.key] = x
  }
  // allocations the optimizing tier doesn't remove (and not the P it does), + on strings and numbers, a check that
  // kept failing, a function it can't optimize, a list literal made each time
  for w in ["hot-alloc:10", "hot-alloc:15", "hot-alloc:40", "hot-generic:15", "hot-deopt:19", "hot-unoptimized:21"] {
    expect found.has(w)
  }
  expect !found.has("hot-alloc:5")
  var q = {}
  var g = {}
  for k in fs {
    if fs[k].code == "hot-alloc" && fs[k].line == 10 { q = fs[k] }
    if fs[k].code == "hot-generic" { g = fs[k] }
  }
  expect (q.message ?? "").has("escapes") && q.fn == "kept" && q.col == 3 && starts(q.rule ?? "", "Warning")
  expect (q.fix ?? "") != "" && q.has("steps") && (g.message ?? "").has("both operands")

  var t = cli.fut(["perf", "--check", p])
  expect t.code == 1 && t.out.has("[hot-alloc]") && t.out.has(":10:3: warning: ")
  var c = cli.fut(["perf", "--check", cli.program("perf_clean.fut")])
  expect c.code == 0 && c.out.has("nothing found in hot code")
  expect starts(cli.fut(["explain", "hot-alloc"]).out, "hot-alloc: Warning")

  // a baseline: the same program again, nothing new and nothing fixed; --check passes with nothing new
  writeFile(d + "/base.json", r.out)
  var prof = d + "/run.prof"
  var b = cli.fut(["perf", "--json", "--check", "--baseline", d + "/base.json", "--save", prof, p])
  var bl = cli.jsonLines(b.out)
  var summary = cli.first(bl, "perf")
  expect b.code == 0 && summary.new == 0 && summary.fixed == 0
  for x in cli.all(bl, "finding") { expect x.status == "still" }
  // the report from the saved profile: the same findings, without running the program
  var again = {}
  for x in cli.all(cli.jsonLines(cli.fut(["perf", "--json", prof]).out), "finding") { again[x.key] = true }
  expect len(again) == len(fs)
  for k in fs { expect again.has(k) }
  cli.removeTree(d)
}
