// fut against C (clang -O2): each benchmark is the same kernel in bench/<name>.fut and bench/<name>.c, run 5 times
// in one process. Reports the best run (warmed up, tiered) and the first (cold), checks that every implementation
// computed the same result, and writes bench/results.md.
//
//     fut bench/run.fut [names...]      # all benchmarks by default
import "std/strings" as strings

fn dirOf(p: str): str {
  var i = len(p) - 1
  while i > 0 && p[i] != "/" { i -= 1 }
  return p.slice(0, i)
}

var BENCH = dirOf(realPath(programPath()))
var ROOT = dirOf(BENCH)
var OUT = ROOT + "/build/bench"
var NAMES = ["fib", "leibniz", "nbody", "binarytrees", "sieve", "maps", "mandelbrot"]
var HARNESS = "
fn main() \{
  var best = 1000000000
  var first = 0
  for r in 0..5 \{
    var t = clock()
    var c = kernel()
    var ms = (clock() - t) * 1000
    if r == 0 \{ first = ms print(\"check \{c}\") }
    if ms < best \{ best = ms }
  }
  print(\"first \{first}\")
  print(\"best \{best}\")
}
"

// cmd's stdout; any failure ends the run, with what it said
fn sh(cmd: list): str {
  var r = exec({cmd: cmd, timeout: 600})
  if r.code != 0 {
    printErr("failed: {cmd.join(" ")}\n{r.out}{r.err}")
    exit(1)
  }
  return r.out
}

fn sysctl(name: str): str { return exec(["sysctl", "-n", name]).out.trim() }

var THREADS = parseNum(sysctl("hw.perflevel0.physicalcpu")) ?? 8

// a run's {check, first, best}
fn parse(out: str): map {
  var v = {}
  for line in strings.lines(out) {
    var sp = line.find(" ")
    if sp > 0 { v[line.slice(0, sp)] = line.slice(sp + 1, len(line)) }
  }
  return {check: v.check, first: parseNum(v.first), best: parseNum(v.best)}
}

fn same(a: str, b: str): bool {
  var x = parseNum(a)
  var y = parseNum(b)
  if x == nil || y == nil { return a == b }
  var d = x > y ? x - y : y - x
  var ax = x < 0 ? -x : x
  var ay = y < 0 ? -y : y
  return d <= 1e-9 * (ax > ay ? ax : ay)
}

// x with d decimals
fn fixed(x: num, d: num): str {
  var scale = 1
  for i in 0..d { scale *= 10 }
  var n = floor((x < 0 ? -x : x) * scale + 0.5)
  var whole = str(floor(n / scale))
  var frac = strings.padStart(str(n - floor(n / scale) * scale), d, "0")
  return (x < 0 && n > 0 ? "-" : "") + whole + (d > 0 ? "." + frac : "")
}

fn left(s: str, n: num): str { return strings.padEnd(s, n, " ") }
fn right(s: str, n: num): str { return strings.padStart(s, n, " ") }

fn main() {
  var names = len(args()) > 0 ? args() : NAMES
  makeDir(OUT)
  sh(["python3", ROOT + "/build.py"])
  sh(["python3", ROOT + "/build.py", "wasm"])
  var fut = ROOT + "/build/fut"
  var rows = []
  for n in names {
    var impls = []  // [name, cmd]
    sh(["clang", "-O2", "-o", "{OUT}/{n}", "{BENCH}/{n}.c", "-lm"])
    impls.push(["C", ["{OUT}/{n}"]])
    if n == "mandelbrot" {
      sh(["clang", "-O2", "-DTHREADS={THREADS}", "-o", "{OUT}/{n}_mt", "{BENCH}/{n}.c", "-lm"])
      impls.push(["C x{THREADS} threads", ["{OUT}/{n}_mt"]])
    }
    var prog = "{OUT}/{n}.fut"
    writeFile(prog, readFile("{BENCH}/{n}.fut") + HARNESS)
    impls.push(["fut", [fut, prog]])
    impls.push(["fut wasm", ["node", ROOT + "/web/run.mjs", prog]])
    var typedSrc = readFile("{BENCH}/{n}_typed.fut")
    if typedSrc != nil {
      var typed = "{OUT}/{n}_typed.fut"
      writeFile(typed, typedSrc + HARNESS)
      impls.push(["fut typed", [fut, typed]])
      impls.push(["fut wasm typed", ["node", ROOT + "/web/run.mjs", typed]])
    }
    var parSrc = readFile("{BENCH}/{n}_par.fut")
    if parSrc != nil {  // the same kernel over isolates, against C's threads
      var par = "{OUT}/{n}_par.fut"
      writeFile(par, "var THREADS = {THREADS}\n" + parSrc + HARNESS)
      impls.push(["fut x{THREADS} isolates", [fut, par]])
    }
    var res = []
    for im in impls { res.push([im[0], parse(sh(im[1]))]) }
    var c = res[0][1]
    for x in res {
      var k = x[0]
      var r = x[1]
      var ok = same(r.check, c.check)
      var ratio = r.best / c.best
      rows.push({name: n, impl: k, best: r.best, first: r.first, ratio: ratio, ok: ok, check: r.check})
      print("{left(n, 12)} {left(k, 16)} best {right(fixed(r.best, 1), 9)} ms  first {right(fixed(r.first, 1), 9)} ms  " +
            "{right(fixed(ratio, 2), 6)}x C  {ok ? "ok" : "WRONG " + r.check}")
    }
  }
  var lines = ["| Benchmark | Implementation | Best (ms) | First run (ms) | vs C |", "|---|---|---:|---:|---:|"]
  var allOk = true
  for r in rows {
    lines.push("| {r.name} | {r.impl} | {fixed(r.best, 1)} | {fixed(r.first, 1)} | {fixed(r.ratio, 2)}x{r.ok ? "" : " (WRONG: " + r.check + ")"} |")
    if !r.ok { allOk = false }
  }
  writeFile(BENCH + "/results.md", "Measured on {sysctl("machdep.cpu.brand_string")}; C is clang -O2. Best of 5 runs in one process.\n\n" + lines.join("\n") + "\n")
  if !allOk {
    printErr("some implementation computed a different result")
    exit(1)
  }
}
