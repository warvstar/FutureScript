// fut's test run (python3 build.py test builds, then runs this with the native fut):
//
//   fut tools/run-tests.fut test <exe> [--split-also] [word...]   every job for exe (build/fut, fut-debug, fut.wasm, fut-mt.wasm)
//   fut tools/run-tests.fut isolates <exe> <n> [word...]          every spec in n isolates at once (python3 build.py tsan)
//   fut tools/run-tests.fut fuzz <exe> [n] [seed]                  n mutated test programs under the sanitizers (python3 build.py fuzz)
//
// Each tests/*.fut lists `// expect: <line>` for stdout and optionally `// error: <text>` lines for stderr; a sibling
// .stderr file instead matches the complete diagnostic output and requires exit status 1. Each spec (tests/specs,
// std's *_test.fut, tests/cli, tests/commands, examples with tests) runs with `fut test` and must pass. Everything runs
// at once, a job per core, as processes this program watches (one event loop over their output, no threads of its
// own); the hot reloads (tests/hot), if they fail under that load (they are timed), are rerun alone before they count.
// Words keep the jobs whose name contains any of them. A job past its time fails alone, and leaves where it was in
// build/hang/ (Node's diagnostic report, and a sample of its threads).
import "std/lists" as lists
import "std/regex" as regex
import "std/strings" as strings

fn dirOf(p: str): str {
  var i = len(p) - 1
  while i > 0 && p[i] != "/" { i -= 1 }
  return p.slice(0, i)
}
fn baseOf(p: str): str { return p.slice(len(dirOf(p)) + 1, len(p)) }

var ROOT = dirOf(dirOf(realPath(programPath())))
var OUT = ROOT + "/build/fut"
var HANG = ROOT + "/build/hang"

var THREAD_SPECS = ["buffers.fut", "codes_isolates.fut", "frozen.fut", "isolates.fut", "shared.fut", "parallel.fut"]  // (they start isolates)
// too slow interpreted for every run (over 2 s each, ui_test and lists_test over 14): FUT_INTERP=1 runs them
var INTERP_SLOW = ["ui_test.fut", "lists_test.fut", "strings_test.fut", "js_test.fut", "clashes.fut", "gc.fut", "codes.fut", "gpu_fns.fut", "syntax2.fut", "measure.fut"]
// specs only the native build runs (std/tools/runs.fut: child processes; std/gpu: Dawn, as a C library; ui_native: std/ui's
// DOM stubs; isolation: wasm's tests share one process, in order)
var NATIVE_SPECS = ["isolation.fut", "runs_test.fut", "gpu_test.fut", "gpu_particles.fut", "gpu_shader.fut", "ui_native.fut"]
var GPU_SPECS = ["gpu_test.fut", "gpu_particles.fut", "gpu_shader.fut", "gpu_profile_test.fut"]  // these need build/libfutgpu.dylib (python3 build.py gpu)
// std/ui is the DOM's (a JavaScript module): the wasm build only
var WASM_SPECS = ["hello_ui.fut", "ui_test.fut", "views.fut", "garden.fut", "dashboard.fut", "templates.fut", "components.fut", "keep.fut", "inspect.fut", "mount_into.fut"]
var OPT_SPECS = ["escape.fut"]  // specs of what the optimizing tier does: not where there is none (split: patches; interpreted)

fn has(l: list, x): bool { return lists.contains(l, x) }
fn exists(p: str): bool { return fileInfo(p) != nil }
fn startsWith(s: str, p: str): bool { return s.slice(0, len(p)) == p }
fn endsWith(s: str, e: str): bool { return len(s) >= len(e) && s.slice(len(s) - len(e), len(s)) == e }

// dir's files ending in suffix, sorted, as paths
fn files(dir: str, suffix: str): list {
  var out = []
  for f in lists.sort(listDir(dir) ?? []) {
    if endsWith(f, suffix) && fileInfo(dir + "/" + f).kind == "file" { out.push(dir + "/" + f) }
  }
  return out
}

fn lines(text: str): list {
  var ls = text.split("\n")
  if len(ls) > 0 && ls[len(ls) - 1] == "" { ls.pop() }
  return ls
}

// the rest of each line after marker ("// expect:", then a space if there is one)
fn marked(src: str, marker: str): list {
  var out = []
  for l in src.split("\n") {
    var i = l.find(marker)
    if i >= 0 {
      var rest = l.slice(i + len(marker), len(l))
      if rest.slice(0, 1) == " " { rest = rest.slice(1, len(rest)) }
      out.push(rest)
    }
  }
  return out
}

fn indent(s: str): str { return strings.replace(s.trim(), "\n", "\n  ") }

// ---- the build under test: a native binary, or a wasm build under Node (split: a client applying another
// instance's patches; interp: its bodies interpreted) ----
class Target {
  var path
  var split = false
  var interp = false
  fn init(path, split?, interp?) {
    self.path = path
    self.split = split == true
    self.interp = interp == true
  }
  fn wasm(): bool { return endsWith(self.path, ".wasm") }
  fn name(): str { return baseOf(self.path) }
  // the command that runs a fut program on it
  fn runner(): list {
    if !self.wasm() { return [self.path] }
    var cmd = ["env", "FUT_WASM={self.path}"]
    if self.split { cmd.push("FUT_SPLIT=1") }
    if self.interp { cmd.push("FUT_INTERP=1") }
    return cmd + ["node", ROOT + "/web/run.mjs"]
  }
}

// ---- jobs: each a name and its steps, a process at a time; finish turns their results into [name, ok, detail] ----
// A step: {cmd, timeout (s), env (names added to this program's)}. next(results) gives the next step, or nil when done.
class Job {
  var name
  var next
  var finish
  fn init(name, next, finish) {
    self.name = name
    self.next = next
    self.finish = finish
  }
}

// a job of one step
fn one(name: str, step: map, finish: fn): Job {
  return Job(name, fn(rs) { return len(rs) == 0 ? step : nil }, fn(rs) { return finish(rs[0]) })
}

fn step(cmd: list, timeout?, env?): map { return {cmd: cmd, timeout: timeout ?? 60, env: env} }

// a spec's run with fut test: [name with its last line, ok, all it said]
fn specResult(label: str, r: map): list {
  var ls = lines(r.out.trim())
  var last = len(ls) > 0 ? ls[len(ls) - 1] : "no output"
  return ["{label} ({last})", r.code == 0, indent(r.out + r.err)]
}

fn program(t: str, target: Target, prefix: str): Job {
  var name = prefix + baseOf(t)
  var src = readFile(t)
  if target.wasm() && src.has("// native only") {  // e.g. the host builtins (exec, files), which wasm lacks
    return Job(name, fn(rs) { return nil }, fn(rs) { return [name + " (native only)", true, ""] })
  }
  var want = marked(src, "// expect:")
  var errs = marked(src, "// error:")
  var exact = readFile(t.slice(0, len(t) - 4) + ".stderr")
  return one(name, step(target.runner() + [t]), fn(r) {
    var got = lines(r.out)
    if exact != nil {
      var gotErr = strings.replace(r.err, t, baseOf(t))
      return [name, json(got) == json(want) && r.code == 1 && gotErr == exact,
              "want stdout: {json(want)}\n  got: {json(got)} (exit {r.code})\n  want stderr: {exact}\n  got: {gotErr}"]
    }
    var ok = json(got) == json(want)
    if len(errs) > 0 {
      for e in errs { if !r.err.has(e) { ok = false } }
      ok = ok && r.code != 0
    } else {
      ok = ok && r.code == 0
    }
    return [name, ok, "want: {json(want)}\n  got:  {json(got)}\n  stderr: {r.err.trim()}"]
  })
}

// natively: the program compiled into a patch (fut --save-patch), which fut-run runs without its source
fn patched(t: str, exe: str): Job {
  var want = marked(readFile(t), "// expect:")
  var out = "{ROOT}/build/patch/{strings.replace(baseOf(t), ".fut", ".patch")}"
  var run = dirOf(exe) + "/" + strings.replace(baseOf(exe), "fut", "fut-run")
  return Job("patch: " + baseOf(t), fn(rs) {
    if len(rs) == 0 { return step([exe, "--save-patch", out, t]) }
    if len(rs) == 1 && rs[0].code == 0 { return step([run, out]) }  // by fut-run (src/run.cpp), which has no compiler
    return nil
  }, fn(rs) {
    var r = rs[len(rs) - 1]
    var got = lines(r.out)
    return ["patch: " + baseOf(t), json(got) == json(want) && r.code == 0, "want: {json(want)}\n  got:  {json(got)}\n  stderr: {r.err.trim()}"]
  })
}

// specs written with test blocks (and the standard library's tests): where names the group ("specs", "std", ...)
fn spec(t: str, where: str, target: Target, prefix: str): Job {
  var label = "{prefix}{where}/{baseOf(t)}"
  if has(GPU_SPECS, baseOf(t)) && !exists(ROOT + "/build/libfutgpu.dylib") {
    return Job(label, fn(rs) { return nil }, fn(rs) { return ["{label} (skipped: python3 build.py gpu builds std/gpu's library)", true, ""] })
  }
  var slow = where == "cli" || where == "commands"  // (each test runs fut again, several times)
  var args = ["test"]
  if slow { args = args + ["--timeout", "300"] }
  if where == "cli" { args = args + ["--jobs", "4"] }
  return one(label, step(target.runner() + args + [t], slow ? 600 : 60), fn(r) { return specResult(label, r) })
}

// tests/web: native fut test drives Node's tools (web/site.mjs, web/worker.mjs, tools/wasm-reloc) on build/fut.wasm
fn web(t: str): Job {
  var label = "web/" + baseOf(t)
  return one(label, step([OUT, "test", "--timeout", "300", t], 600), fn(r) { return specResult(label, r) })
}

// tests/hot: native fut test runs each program with -w on the target (FUT_HOT), split when it is
fn hot(target: Target, prefix: str): Job {
  var label = prefix + "hot/hot_test.fut"
  var harness = target.wasm() ? OUT : target.path
  return one(label, step([harness, "test", "--timeout", "300", "--jobs", "8", ROOT + "/tests/hot/hot_test.fut"], 600,
                         {FUT_HOT: target.path, FUT_HOT_SPLIT: target.split ? "1" : "0"}), fn(r) { return specResult(label, r) })
}

// a spec run in n isolates at once in one process: it must pass in every one, and under tsan the sanitizer must
// report nothing; time isn't measured there (FUT_UNTIMED), since TSan and n isolates per core bend it
fn isolated(t: str, exe: str, n: num): Job {
  var label = "isolates: specs/" + baseOf(t)
  var env = {TSAN_OPTIONS: "halt_on_error=1 second_deadlock_stack=1"}
  if baseOf(exe).has("tsan") { env.FUT_UNTIMED = "1" }
  return one(label, step([exe, "test", "--isolates", str(n), t], 600, env), fn(r) {
    var said = r.out.slice(len(r.out) > 2000 ? len(r.out) - 2000 : 0, len(r.out)) + r.err.slice(len(r.err) > 6000 ? len(r.err) - 6000 : 0, len(r.err))
    return [label, r.code == 0 && !r.err.has("WARNING: ThreadSanitizer"), indent(said)]
  })
}

fn isolateJobs(exe: str, n: num): list {
  var out = []
  for t in files(ROOT + "/tests/specs", ".fut") { if !has(WASM_SPECS, baseOf(t)) { out.push(isolated(t, exe, n)) } }
  return out
}

// tools/ts, the TypeScript translator (fut code): its tests, then each tools/ts/tests/run/*.ts translated and run prints
// what Node prints for it (a .out file stands in for Node where the TypeScript isn't erasable). Native only.
fn tsJob(target: Target): Job {
  var name = "tools/ts: the TypeScript translator's tests, and its output against Node's"
  var ts = ROOT + "/tools/ts"
  return Job(name, fn(rs) {
    if target.wasm() { return nil }
    if len(rs) == 0 { return step(target.runner() + ["test", ts + "/ts_test.fut"], 120) }
    if len(rs) == 1 { return step(target.runner() + [ts + "/diff.fut", ts + "/tests/run"], 300, {FUT_TS: ts}) }
    return nil
  }, fn(rs) {
    var bad = []
    for r in rs { if r.code != 0 { bad.push(r.out + r.err) } }
    return [name, len(bad) == 0, bad.join("\n  ")]
  })
}

// std/math's functions (src/fmath.cpp) against the platform's libm: within 1 ulp over random arguments in every range,
// exact where exact is representable (tools/fmathcheck.cpp). Native only (determinism.fut checks wasm's bits).
fn fmathJob(target: Target): Job {
  var name = "std/math: within 1 ulp of libm, exact cases exact"
  var out = ROOT + "/build/fmathcheck"
  return Job(name, fn(rs) {
    if target.wasm() { return nil }
    if len(rs) == 0 {
      return step(["clang++", "-O2", "-ffp-contract=off", "-DFMATH_ONLY", "-std=c++23", "-o", out, ROOT + "/tools/fmathcheck.cpp", ROOT + "/src/fmath.cpp"], 300)
    }
    if len(rs) == 1 && rs[0].code == 0 { return step([out, "200000"], 120) }
    return nil
  }, fn(rs) {
    if len(rs) == 0 { return [name, true, ""] }
    var r = rs[len(rs) - 1]
    return [name, r.code == 0, len(rs) == 1 ? r.err : r.out]
  })
}

// ---- error codes: every "@code" in the source is registered in errors.cpp, every registered one is used, and each is
// raised by tests/specs/codes.fut unless exempt below; every error the source raises states its code; fut explain
// prints a code's rule and fix ----
fn isCode(b: num): bool { return (b >= 97 && b <= 122) || b == 45 }  // a-z and -
fn isWord(b: num): bool { return (b >= 97 && b <= 122) || (b >= 65 && b <= 90) || (b >= 48 && b <= 57) || b == 95 }

// the codes in text after each open (made of a-z and -, at least one), followed by close
fn codesIn(text: str, open: str, close: str, first?): list {
  var out = []
  var at = 0
  while true {
    var i = text.slice(at, len(text)).find(open)
    if i < 0 { return out }
    var s = at + i + len(open)
    var e = s
    while e < len(text) && isCode(text.byte(e)) { e += 1 }
    if e > s && text.slice(e, e + len(close)) == close { out.push((first ?? "") + text.slice(s, e)) }
    at = s
  }
}

// a C string literal at i (its quote): [its contents, where it ends], or nil
fn literalAt(t: str, i: num): list? {
  if t.slice(i, i + 1) != "\"" { return nil }
  var j = i + 1
  while j < len(t) {
    var b = t.byte(j)
    if b == 92 { j += 2 }  // a backslash and what it escapes
    else if b == 34 { return [t.slice(i + 1, j), j + 1] }
    else { j += 1 }
  }
  return nil
}

// errors raised without a code: a format string passed to ERR, rtError(ra, fail or failAt(..., not starting "@code "
fn uncoded(file: str, t: str): list {
  var out = []
  for call in ["ERR(", "rtError(ra,", "fail(", "failAt("] {
    var at = 0
    while true {
      var i = t.slice(at, len(t)).find(call)
      if i < 0 { break }
      var start = at + i
      at = start + len(call)
      if start > 0 && isWord(t.byte(start - 1)) { continue }
      var j = at
      if call == "failAt(" {  // its arguments up to the last comma before the literal: no quote or parenthesis in them
        var comma = -1
        while j < len(t) && t[j] != "\"" && t[j] != "(" && t[j] != ")" {
          if t[j] == "," { comma = j }
          j += 1
        }
        if comma < 0 { continue }
        j = comma + 1
      }
      while j < len(t) && (t[j] == " " || t[j] == "\n" || t[j] == "\t") { j += 1 }
      var lit = literalAt(t, j)
      if lit == nil { continue }
      var s = lit[0]
      if !startsWith(s, "@") && s != "%s" && s != "c" && !startsWith(s, "internal") && !startsWith(s, "param order") {
        var line = len(t.slice(0, start).split("\n"))
        out.push("{baseOf(file)}:{line}: {s.slice(0, 60)}")
      }
    }
  }
  return out
}

fn codesJob(target: Target): Job {
  var name = "error codes: registered, used, raised, explained"
  return Job(name, fn(rs) {
    if len(rs) == 0 { return step(target.runner() + ["explain", "index"]) }
    if len(rs) == 1 { return step(target.runner() + ["explain", "nope"]) }
    return nil
  }, fn(rs) {
    var e = rs[0]
    var u = rs[1]
    var srcs = []
    for f in lists.sort(listDir(ROOT + "/src")) {
      if endsWith(f, ".cpp") || endsWith(f, ".h") || endsWith(f, ".c") { srcs.push(ROOT + "/src/" + f) }
    }
    var used = ["manifest"]  // pkg.cpp appends [manifest] itself
    var unc = []
    for f in srcs {
      var t = readFile(f)
      if baseOf(f) != "errors.cpp" { used = used + codesIn(t, "\"@", " ") }
      unc = unc + uncoded(f, t)
    }
    used = used + codesIn(readFile(ROOT + "/src/gpu_flow.cpp"), "\"gpu-", "\"", "gpu-")  // warnings and notes
    var compiler = readFile(ROOT + "/src/compile.cpp") + readFile(ROOT + "/src/wgsl.cpp")
    used = used + codesIn(compiler, "\"slow-", "\"", "slow-") + codesIn(compiler, "\"gpu-", "\"", "gpu-")
    used = used + codesIn(readFile(ROOT + "/std/tools/perf.fut"), "\"hot-", "\"", "hot-")  // fut perf's findings
    var registered = codesIn(readFile(ROOT + "/src/errors.cpp"), "\{\"", "\", \"")
    var tested = codesIn(readFile(ROOT + "/tests/specs/codes.fut") + readFile(ROOT + "/tests/specs/codes_isolates.fut"), "[", "]")
    var exempt = {"not-in-interface": "needs packages: tests/commands/api_test.fut checks it", manifest: "needs a fut.pkg",
                  "stale-call": "needs a hot reload", memory: "needs memory to run out", js: "needs JavaScript modules",
                  isolate: "needs one isolate to fail while another runs", replay: "needs fut --replay: tests/cli/commands_test.fut checks it"}
    for c in ["hot-alloc", "hot-generic", "hot-deopt", "hot-unoptimized"] { exempt[c] = "fut perf's finding: tests/cli/profile_test.fut checks it" }
    exempt["gpu-cpu"] = "tests/cli/lsp_test.fut checks the diagnostic"
    var unregistered = []
    for c in lists.unique(used) { if !has(registered, c) { unregistered.push(c) } }
    var unused = []
    var untested = []
    for c in lists.unique(registered) {
      if !has(used, c) { unused.push(c) }
      if !has(tested, c) && exempt[c] == nil { untested.push(c) }
    }
    var dup = len(registered) != len(lists.unique(registered))
    var missing = {unregistered: lists.sort(unregistered), unused: lists.sort(unused), untested: lists.sort(untested), dup: dup, uncoded: unc}
    var ok = len(unregistered) == 0 && len(unused) == 0 && len(untested) == 0 && !dup && len(unc) == 0 &&
      e.code == 0 && startsWith(e.out, "index: ") && e.out.has("\nfix: ") && u.code == 1
    return [name, ok, "{json(missing)}\n  explain: {json(e.out)} {json(e.err)} / {u.code}"]
  })
}

// the fut programs in tools/ and bench/, which nothing else runs: each compiles (fut check), and agent-eval's report
// prints what it printed for a fixture and validate passes a task. Native only. Left out: templates another program
// completes (bench/ts/harness.fut, bench/mandelbrot_par.fut: bench/run.fut adds their kernel and THREADS), agent-eval's
// projects and tasks (validate's), and wasm-reloc's cases (tests/web/reloc_test.fut's).
fn toolSources(dir: str, out: list): list {
  for f in lists.sort(listDir(dir) ?? []) {
    var p = dir + "/" + f
    if fileInfo(p).kind == "dir" {
      if !has(["projects", "tasks", "cases"], f) { toolSources(p, out) }
    } else if endsWith(f, ".fut") && !has(["harness.fut", "mandelbrot_par.fut"], f) {
      out.push(p)
    }
  }
  return out
}

fn toolsJob(target: Target): Job {
  var name = "tools: tools/ and bench/ compile; agent-eval's report and validate run"
  var srcs = target.wasm() ? [] : toolSources(ROOT + "/bench", toolSources(ROOT + "/tools", []))
  var eval = ROOT + "/tools/agent-eval"
  var fixture = ROOT + "/tests/fixtures/agent-eval"
  return Job(name, fn(rs) {
    if target.wasm() { return nil }
    var i = len(rs)
    if i < len(srcs) { return step([target.path, "check", srcs[i]]) }
    if i == len(srcs) { return step([target.path, eval + "/report.fut", fixture, "--by-task"]) }
    if i == len(srcs) + 1 { return step([target.path, eval + "/validate.fut", "--old", ROOT, "--new", ROOT, "B4c-refund"], 120) }
    return nil
  }, fn(rs) {
    if len(rs) == 0 { return [name, true, ""] }
    var bad = []
    for i in 0..len(srcs) { if rs[i].code != 0 { bad.push(rs[i].out + rs[i].err) } }
    var report = rs[len(srcs)]
    if report.code != 0 || report.out != readFile(fixture + "/report.txt") { bad.push("report.fut: {report.out}{report.err}") }
    var validate = rs[len(srcs) + 1]
    if validate.code != 0 || validate.out != "ok   B4c-refund\n" { bad.push("validate.fut: {validate.out}{validate.err}") }
    return [name, len(bad) == 0, indent(bad.join("\n"))]
  })
}

// ---- running them: each job's process watched by one loop (a readOutput and a waitProcess each, in the background) ----
class Running {
  var job
  var results = []  // each step's {code, out, err, signal, timedOut}
  var pid = nil
  var out = ""
  var err = ""
  var reading = nil
  var deadline = 0
  var limit = 0
  var node = false
  var quiet = false  // a step past its time is only killed: no hang report
  fn init(job) { self.job = job }
}

var BASE_ENV = environment()

// starts r's next step: false when there is none
fn startNext(r: Running): bool {
  var nx = r.job.next
  var s = nx(r.results)
  if s == nil { return false }
  var e = {}
  for k in BASE_ENV { e[k] = BASE_ENV[k] }
  for k in s.env ?? {} { e[k] = s.env[k] }
  r.node = has(s.cmd, "node")
  r.quiet = s.quiet == true
  if r.node {  // (a hang leaves Node's diagnostic report)
    e.NODE_OPTIONS = ((BASE_ENV.NODE_OPTIONS ?? "") + " --report-on-signal --report-signal=SIGUSR2 --report-directory={HANG}").trim()
  }
  r.out = ""
  r.err = ""
  r.limit = s.timeout
  r.deadline = clock() + s.timeout
  try {
    r.pid = startProcess({cmd: s.cmd, env: e})
  } catch x {
    r.pid = nil
    r.results.push({code: 127, out: "", err: str(x)})
    return startNext(r)
  }
  r.reading = spawn readOutput(r.pid)
  return true
}

// r's step ran past its time: where it was (Node's report, a sample of its threads), then killed
fn timedOut(r: Running) {
  if r.quiet {
    killProcess(r.pid, "SIGKILL")
    return
  }
  makeDir(HANG)
  var left = []
  if r.node {
    var before = listDir(HANG) ?? []
    killProcess(r.pid, "SIGUSR2")
    sleep(2)
    for f in listDir(HANG) ?? [] {
      if startsWith(f, "report.") && endsWith(f, ".json") && !has(before, f) { left.push(HANG + "/" + f) }
    }
  }
  if exec(["which", "sample"]).code == 0 {
    var f = "{HANG}/sample-{r.pid}.txt"
    exec({cmd: ["sample", str(r.pid), "2", "-file", f], timeout: 30})
    if exists(f) { left.push(f) }
  }
  killProcess(r.pid, "SIGKILL")
  r.err += "\ntimed out after {r.limit} s" + (len(left) > 0 ? "; where it was: " + left.join(", ") : "") + "\n"
}

// a step's process has closed its output: its status, then the next step (false when the job is done)
fn ended(r: Running, killed: bool): bool {
  if r.reading != nil {  // (killed: what it wrote last)
    var o = r.reading.join()
    while o != nil {
      r.out += o.out
      r.err += o.err
      o = readOutput(r.pid)
    }
  }
  var st = waitProcess(r.pid)
  var code = killed ? -9 : st.code ?? -1
  r.results.push({code: code, out: r.out, err: r.err, signal: killed ? nil : st.signal, timedOut: killed})
  r.reading = nil
  return startNext(r)
}

// each job's [name, ok, detail], in their order, running at most n at once
fn runAll(jobs: list, n: num): list {
  var results = []
  for j in jobs { results.push(nil) }
  var running = []  // [index, Running]
  var next = 0
  while next < len(jobs) || len(running) > 0 {
    while len(running) < n && next < len(jobs) {
      var r = Running(jobs[next])
      if startNext(r) { running.push([next, r]) } else { results[next] = finish(r) }
      next += 1
    }
    if len(running) == 0 { continue }
    var soonest = running[0][1].deadline
    for x in running { if x[1].deadline < soonest { soonest = x[1].deadline } }
    var tasks = []
    for x in running { tasks.push(x[1].reading) }
    var left = soonest - clock()
    var done = waitAny(tasks, left > 0 ? left : 0)
    var still = []
    for x in running {
      var r = x[1]
      var going = true
      if r.reading == done && done != nil {
        var o = done.join()
        if o == nil {
          r.reading = nil
          going = ended(r, false)
        } else {
          r.out += o.out
          r.err += o.err
          r.reading = spawn readOutput(r.pid)
        }
      } else if clock() >= r.deadline {
        timedOut(r)
        going = ended(r, true)
      }
      if going { still.push(x) } else { results[x[0]] = finish(r) }
    }
    running = still
  }
  return results
}

fn finish(r: Running): list {
  var f = r.job.finish
  try { return f(r.results) } catch e { return [r.job.name, false, "raised: {e}"] }
}

fn report(results: list, start: num, retried: list): num {
  var failed = 0
  for x in results {
    print("{x[1] ? "ok  " : "FAIL"} {x[0]}")
    if !x[1] {
      failed += 1
      print("  " + x[2])
    }
  }
  var secs = int((clock() - start) * 10 + 0.5) / 10
  print((failed == 0 ? "all tests passed" : "{failed} failed") + " in {secs}{secs == int(secs) ? ".0" : ""}s" +
        (len(retried) > 0 ? " (rerun alone: {retried.join(", ")})" : ""))
  return failed
}

fn wanted(jobs: list, words: list): list {
  if len(words) == 0 { return jobs }
  var out = []
  for j in jobs {
    var hit = false
    for w in words { if j.name.has(w) { hit = true } }
    if hit { out.push(j) }
  }
  return out
}

fn testJobs(exe: str): list {
  var target = Target(exe)
  var wasm = target.wasm()
  var name = target.name()
  // programs, hot reloads and specs again, through patches; in fut-mt.wasm (whose reloads stop isolates on other
  // threads), the hot reloads and the specs that start isolates
  var split = name == "fut.wasm" || name == "fut-mt.wasm" ? Target(exe, true) : nil
  var threaded = fn(t) { return name != "fut-mt.wasm" || has(THREAD_SPECS, baseOf(t)) }
  // the specs and std's tests interpreted too (src/interp.cpp, the interpreting Worker's; not the slowest), unless all of
  // it is already (FUT_INTERP=1): nothing else runs the interpreter, which a new helper or instruction can break
  var interp = name == "fut.wasm" && env("FUT_INTERP") == nil ? Target(exe, false, true) : nil
  var programs = files(ROOT + "/tests", ".fut")
  var specs = files(ROOT + "/tests/specs", ".fut")
  var stdTests = []
  for d in lists.sort(listDir(ROOT + "/std")) {
    if fileInfo(ROOT + "/std/" + d).kind == "dir" { stdTests = stdTests + files(ROOT + "/std/" + d, "_test.fut") }
  }
  var jobs = [hot(target, "")]  // the slowest (they sleep) start first
  for t in programs { jobs.push(program(t, target, "")) }
  for t in specs {
    var b = baseOf(t)
    if !(wasm && has(NATIVE_SPECS, b)) && !(!wasm && has(WASM_SPECS, b)) { jobs.push(spec(t, "specs", target, "")) }
  }
  for t in stdTests {
    var b = baseOf(t)
    if !(!wasm && has(WASM_SPECS, b)) && !(wasm && has(NATIVE_SPECS, b)) { jobs.push(spec(t, "std", target, "")) }
  }
  if !wasm { for t in files(ROOT + "/tests/cli", "_test.fut") { jobs.push(spec(t, "cli", target, "")) } }  // fut's commands, in fut (they run fut again)
  for t in files(ROOT + "/examples", ".fut") {  // examples with test blocks
    if readFile(t).has("test \"") && !(wasm && has(NATIVE_SPECS, baseOf(t))) { jobs.push(spec(t, "examples", target, "")) }
  }
  for t in files(ROOT + "/tests/commands", "_test.fut") { jobs.push(spec(t, "commands", target, "")) }  // through run(): native and wasm
  if name == "fut.wasm" { for t in files(ROOT + "/tests/web", "_test.fut") { jobs.push(web(t)) } }  // the Node tools around fut.wasm
  jobs = jobs + [fmathJob(target), tsJob(target), codesJob(target), toolsJob(target)]
  if !wasm {
    var name = "numeric conformance: typed expressions across backends"
    jobs.push(one(name, step(["python3", ROOT + "/tests/conformance.py", exe]), fn(r) {
      return [name, r.code == 0, indent(r.out + r.err)]
    }))
  }
  // the plain native build: wasm runs one isolate (docs/isolates.md, phase 5), and the sanitizer builds are slow
  // enough that more load makes timed tests (expect grows) flaky
  if exe == OUT { jobs = jobs + isolateJobs(exe, 4) }
  if !wasm {
    for t in programs {
      var src = readFile(t)
      if !exists(t.slice(0, len(t) - 4) + ".stderr") && !src.has("// error:") { jobs.push(patched(t, exe)) }
    }
  }
  if split != nil {
    jobs.push(hot(split, "split: "))
    for t in programs { if threaded(t) { jobs.push(program(t, split, "split: ")) } }
    for t in specs {
      if !has(NATIVE_SPECS, baseOf(t)) && !has(OPT_SPECS, baseOf(t)) && threaded(t) { jobs.push(spec(t, "specs", split, "split: ")) }
    }
    for t in stdTests { if !has(NATIVE_SPECS, baseOf(t)) && threaded(t) { jobs.push(spec(t, "std", split, "split: ")) } }
  }
  if interp != nil {
    for t in specs {
      var b = baseOf(t)
      if !has(NATIVE_SPECS, b) && !has(INTERP_SLOW, b) && !has(OPT_SPECS, b) { jobs.push(spec(t, "specs", interp, "interpreted: ")) }
    }
    for t in stdTests {
      var b = baseOf(t)
      if !has(NATIVE_SPECS, b) && !has(INTERP_SLOW, b) { jobs.push(spec(t, "std", interp, "interpreted: ")) }
    }
  }
  return jobs
}

// ---- fuzz: the test programs mutated and run under ASan and UBSan (python3 build.py fuzz [N], the debug build).
// Errors are fine; crashes and sanitizer reports are not. One past 3 s is left alone. ----
var TOKS = ["(", ")", "\{", "}", "[", "]", ",", ".", ":", "=", "+=", "-", "*", "/", "%", "==", "<", "&&", "!", "..", "\"",
            "\"\{x}\"", "fn", "var", "class", "if", "else", "while", "for", "in", "return", "break", "self", "super", "nil",
            "1", "0", "-1", "x", "f", "fn(a) \{ return a }", "\{a: 1}", "\n"]

fn below(n: num): num { return int(random() * n) }  // 0..n-1

fn walkFut(dir: str, out: list): list {  // dir's .fut files at any depth, sorted
  for f in lists.sort(listDir(dir) ?? []) {
    var p = dir + "/" + f
    if fileInfo(p).kind == "dir" { walkFut(p, out) } else if endsWith(f, ".fut") { out.push(p) }
  }
  return out
}

fn mutate(src: str): str {
  for k in 0..1 + below(4) {
    var i = below(len(src) + 1)
    var j = below(len(src) + 1)
    if i > j {
      var t = i
      i = j
      j = t
    }
    var pick = below(3)
    if pick == 0 { src = src.slice(0, i) + src.slice(j, j + (j - i) % 40) }
    else if pick == 1 { src = src.slice(0, i) + TOKS[below(len(TOKS))] + src.slice(i, len(src)) }
    else { src = src.slice(0, i) + src.slice(i, j).slice(0, j - i < 60 ? j - i : 60) + src.slice(i, len(src)) }
  }
  return src
}

var RUNTIME_ERROR = regex.compile("\\.(cpp|h):\\d+:\\d+: runtime error")

fn fuzzJob(exe: str, k: num, src: str, crashes: str): Job {
  var file = "{ROOT}/build/fuzz{k % 64}.fut"
  var spec = src.has("test \"")  // a spec's test bodies only compile under `fut test` (each test in its own process)
  return Job("fuzz {k}", fn(rs) {
    if len(rs) > 0 { return nil }
    writeFile(file, src)
    var s = step([exe] + (spec ? ["test", "--timeout", "1"] : []) + [file], 3, {ASAN_OPTIONS: "detect_leaks=0", UBSAN_OPTIONS: "print_stacktrace=1"})
    s.quiet = true
    return s
  }, fn(rs) {
    var r = rs[0]
    var bad = !r.timedOut && (r.signal != nil || r.err.has("Sanitizer") || RUNTIME_ERROR.test(r.err) || r.out.has("the test process crashed"))
    if bad { writeFile("{crashes}/crash{k}.fut", src) }
    var tail = r.err.slice(len(r.err) > 1500 ? len(r.err) - 1500 : 0, len(r.err))
    return ["fuzz {k}", !bad, "case {k}: {r.signal ?? r.code}\n{tail}"]
  })
}

fn fuzz(exe: str, n: num, seedWith: num): num {
  seed(seedWith)
  var avoid = ["window(", "extern", "run(", "exec", "writeFile", "fetch"]  // no windows; C calls are unchecked; no child processes, files or network
  var corpus = []
  for f in files(ROOT + "/tests", ".fut") + walkFut(ROOT + "/tests/specs", []) + files(ROOT + "/examples", ".fut") {
    var c = readFile(f)
    if !lists.any(avoid, fn(w) { return c.has(w) }) { corpus.push(c) }
  }
  var crashes = ROOT + "/build/crashes"
  makeDir(crashes)
  var jobs = []
  for k in 0..n { jobs.push(fuzzJob(exe, k, mutate(corpus[below(len(corpus))]), crashes)) }
  var bad = lists.filter(runAll(jobs, cores()), fn(x) { return !x[1] })
  for b in bad.slice(0, len(bad) < 3 ? len(bad) : 3) { print(b[2]) }
  print("fuzz: {n} cases, {len(bad)} crashes (seed {seedWith})" + (len(bad) > 0 ? " (saved to {crashes})" : ""))
  return len(bad)
}

fn main() {
  var a = args()
  if len(a) < 2 || !has(["test", "isolates", "fuzz"], a[0]) {
    printErr("usage: fut tools/run-tests.fut test <exe> [word...] | isolates <exe> <n> [word...] | fuzz <exe> [n] [seed]")
    exit(2)
  }
  var exe = realPath(a[1]) ?? a[1]
  var start = clock()
  makeDir(ROOT + "/build/patch")
  if a[0] == "fuzz" {
    var n = len(a) > 2 ? parseNum(a[2]) ?? 300 : 300
    var s = len(a) > 3 ? parseNum(a[3]) ?? 1 : int(clock() * 1000000) % 1000000007
    exit(fuzz(exe, n, s) > 0 ? 1 : 0)
  }
  if a[0] == "isolates" {
    var n = parseNum(a[2]) ?? 4
    var results = runAll(wanted(isolateJobs(exe, n), a.slice(3, len(a))), cores())
    var failed = 0
    for x in results {
      print("{x[1] ? "ok  " : "FAIL"} {x[0]}")
      if !x[1] {
        failed += 1
        print("  " + x[2])
      }
    }
    print("isolates: {failed} failed (each spec in {n} isolates)")
    exit(failed > 0 ? 1 : 0)
  }
  var jobs = wanted(testJobs(exe), a.slice(2, len(a)))
  var results = runAll(jobs, cores())
  // Timed tests can miss their targets under the whole run's load. Retry them alone.
  var timed = ["hot/hot_test.fut", "split: hot/hot_test.fut", "cli/causal_test.fut", "commands/profile_test.fut"]
  var retried = []
  for i in 0..len(jobs) {
    if !results[i][1] && has(timed, jobs[i].name) {
      retried.push(results[i][0])
      results[i] = runAll([jobs[i]], 1)[0]
    }
  }
  exit(report(results, start, retried) > 0 ? 1 : 0)
}
