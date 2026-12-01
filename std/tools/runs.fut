// fut's profiling runs, in fut: the program run again under fut --profile, once per pass or per what-if, and the
// runs' reports put together. fut --passes, --ablate, --causal, --evidence, --gpu-ablate and fut perf run this,
// with FUT_EXE set to the fut binary; it starts that binary for each run, so it runs natively only.

// buf's whole lines printed (to stderr: err), what's after the last kept for the next chunk
fn flushLines(buf: str, err: bool): str {
  var parts = buf.split("\n")
  for i in 0..len(parts) - 1 {
    if err { printErr(parts[i]) } else { print(parts[i]) }
  }
  return parts[len(parts) - 1]
}

// exe run with ["--profile", out + ".pass", ...args], its stderr passed on and its stdout too unless quiet; ->
// {status: its exit status (-1: a signal ended it), text: the profile it wrote ("": none)}
pub fn child(exe: str, args: list, out: str, quiet: bool): map {
  var tmp = out + ".pass"
  var cmd = [exe, "--profile", tmp]
  for a in args { cmd.push(a) }
  var pid = startProcess(cmd)
  var held = ["", ""]
  while true {
    var o = readOutput(pid)
    if o == nil { break }
    if !quiet { held[0] = flushLines(held[0] + (o.out ?? ""), false) }
    held[1] = flushLines(held[1] + (o.err ?? ""), true)
  }
  if held[0] != "" { print(held[0]) }
  if held[1] != "" { printErr(held[1]) }
  var w = waitProcess(pid)
  var text = readFile(tmp) ?? ""
  removeFile(tmp)
  return {status: w == nil || w.code == nil ? -1 : w.code, text: text}
}

// child's, its status as fut's main.cpp had it: 1 when the run wrote no profile (said on stderr), else its exit status
fn profiled(exe: str, args: list, out: str, quiet: bool, what: str): map {
  var r = child(exe, args, out, quiet)
  if r.text == "" {
    printErr("{what}: a run wrote no profile (exit status {r.status})")
    return {code: 1, text: ""}
  }
  return {code: r.status < 0 ? 1 : r.status, text: r.text}
}

// x to d decimals (as main.cpp's %.<d>f wrote them)
fn dec(x: num, d: num): num {
  var k = 10 ** d
  return floor(x * k + 0.5) / k
}
fn decs(l: list, d: num): list {
  var o = []
  for x in l { o.push(dec(x, d)) }
  return o
}

fn records(text: str): list {
  var out = []
  for l in text.split("\n") { if l != "" { out.push(parseJson(l)) } }
  return out
}

var SUMS = {samples: true, outside: true, compile: true, gc: true, dropped: true, "self": true, native: true, total: true, n: true, seconds: true}

// n samples reports as one: the counts summed, by function, line and stack (frames: the first run's); the header's
// runs: n
pub fn mergeSamples(reports: list): str {
  var head = nil
  var order = []
  var recs = {}
  var frames = ""
  for ri in 0..len(reports) {
    for l in reports[ri].split("\n") {
      if l == "" { continue }
      var f = parseJson(l)
      var t = f.type
      if t == "frames" || t == "frame" {
        if ri == 0 { frames += l + "\n" }
        continue
      }
      var key = t == "profile" ? "" : json([t, f.file, f.name, f.line, f.stack])
      var into = t == "profile" ? head : recs[key]
      if into == nil {
        if t == "profile" { head = f } else { recs[key] = f  order.push(key) }
        continue
      }
      for k in into {
        if SUMS.has(k) {
          var s = into[k] + (f[k] ?? 0)
          into[k] = k == "seconds" ? dec(s, 6) : s
        }
      }
    }
  }
  if head == nil { head = {type: "profile"} }
  head.runs = len(reports)
  var o = json(head) + "\n"
  for k in order { o += json(recs[k]) + "\n" }
  return o + frames
}

// the passes' runs (samples: repeat of them, merged), their reports one after another in text; strict: runs that
// ended in other states are an error (code 1: a replay must do the same work each time), else a warning; quiet: no
// run's output (else the first run's). time: the functions a time pass times
pub fn passes(exe: str, list: list, repeat: num, time: str, rest: list, strict: bool, quiet: bool, what: str): map {
  var out = "/tmp/fut-passes-{processId()}"
  var all = ""
  var state0 = nil
  var code = 0
  var warned = false
  for p in list {
    var reports = []
    for k in 0..(p == "samples" ? repeat : 1) {
      var a = ["--pass", p]
      if p == "time" { a.push("--time")  a.push(time) }
      for x in rest { a.push(x) }
      var r = child(exe, a, out, quiet || all != "" || k > 0)
      if r.text == "" {
        printErr("{what}: the {p} pass wrote no profile (exit status {r.status})")
        return {code: 1, text: all}
      }
      reports.push(r.text)
    }
    var rep = len(reports) > 1 ? mergeSamples(reports) : reports[0]
    for r in reports {
      var state = parseJson(r.split("\n")[0]).state
      if state0 == nil { state0 = state }
      else if state != state0 && strict {
        printErr("{what}: the {p} pass ended in another state ({json(state)}, not {json(state0)}): it didn't do what the others did")
        code = 1
      } else if state != state0 && !warned {
        warned = true
        printErr("{what}: the runs didn't all do the same work (they ended in other states): give --replay log (fut --record log) for passes that agree")
      }
    }
    all += rep
  }
  return {code: code, text: all}
}

fn with(a: list, rest: list): list {
  var o = a.slice(0, len(a))
  for x in rest { o.push(x) }
  return o
}

// fut --replay log --profile out --evidence f file.fut: two runs of the replay, f's own results returned in one
// (each call's f32 translation's beside it: the evidence record) and the f32 ones in the other; the first's report,
// then {"type":"parted", frame: the first frame whose end state differs between them, or -1}
pub fn evidence(exe: str, out: str, name: str, rest: list): map {
  var reports = ["", ""]
  var left = false  // the f32 run left the recording (it asked for other input than the recording has)
  for k in 0..2 {
    var r = profiled(exe, with(["--pass", "wall", "--evidence", name, "--evidence-as", str(k)], rest), out, k > 0, "fut --evidence")
    reports[k] = r.text
    if r.code != 0 && (k == 0 || r.text == "") {
      printErr("fut --evidence: the run with {name}'s {k == 1 ? "f32" : "own"} results failed")
      return {code: r.code}
    }
    left = k == 1 && r.code != 0
  }
  var states = [[], []]
  var ends = [nil, nil]
  for k in 0..2 {
    for f in records(reports[k]) {
      if f.type == "frame" { states[k].push(f.state) }
      else if f.type == "profile" { ends[k] = f.state }
    }
  }
  var n = len(states[0]) < len(states[1]) ? len(states[0]) : len(states[1])
  var parted = -1
  for i in 0..n {
    if states[0][i] != states[1][i] { parted = i  break }
  }
  if parted < 0 && len(states[0]) != len(states[1]) { parted = n }
  var rec = {type: "parted", name: name, frame: parted, frames: len(states[0]), sameEnd: ends[0] == ends[1] && !left}
  if left { rec.leftRecording = true }
  return {code: 0, text: reports[0] + json(rec) + "\n"}
}

// fut --replay log --profile out --ablate f file.fut: the program as it is, then a run keeping f's results (f in
// tier 1, so not timed) and one returning them in place of running f; the first's report and the second's ablated
// records, then {"type":"ablation"}: what f's work cost, as wall time and frames, and whether the last run ended in
// the same state (f is pure: nothing but its result matters)
pub fn ablate(exe: str, out: str, name: str, rest: list): map {
  var kept = out + ".kept"
  var texts = []
  for k in -1..2 {
    var a = ["--pass", "wall"]
    if k >= 0 { for x in ["--ablate", name, "--ablate-as", str(k), "--ablate-file", kept] { a.push(x) } }
    var r = profiled(exe, with(a, rest), out, k >= 0, "fut --ablate")
    if r.code != 0 {
      removeFile(kept)
      if k == 1 {
        printErr("fut --ablate: the run returning {name}'s results failed: if it left the recording, {name} does more than return its result (it isn't pure), and can't be ablated")
      } else {
        printErr("fut --ablate: the run {k < 0 ? "as it is" : "keeping f's results"} failed")
      }
      return {code: r.code}
    }
    texts.push(r.text)
  }
  removeFile(kept)
  var keeping = texts[1]
  var at = keeping.find("\{\"type\":\"ablated\"")
  var reports = [texts[0] + (at < 0 ? "" : keeping.slice(at, len(keeping))), texts[2]]
  var secs = [0, 0]
  var p50 = [0, 0]
  var mx = [0, 0]
  var ends = [nil, nil]
  var calls = 0
  for k in 0..2 {
    for f in records(reports[k]) {
      if f.type == "profile" { secs[k] = f.seconds ?? 0  ends[k] = f.state }
      else if f.type == "frames" { p50[k] = (f.ms ?? {}).p50 ?? 0  mx[k] = (f.ms ?? {}).max ?? 0 }
      else if f.type == "ablated" && k == 0 && calls == 0 { calls = f.calls ?? 0 }
    }
  }
  var rec = {type: "ablation", name: name, calls: calls, seconds: decs(secs, 6), saved: dec(secs[0] - secs[1], 6),
             share: dec(secs[0] > 0 ? (secs[0] - secs[1]) / secs[0] : 0, 4), frameP50: decs(p50, 3), frameMax: decs(mx, 3), sameEnd: ends[0] == ends[1]}
  return {code: 0, text: reports[0] + json(rec) + "\n"}
}

// fut --profile out --causal f [--speedups 0,25,50,75,100] file.fut: a run for each speedup s, f's calls each making
// every other isolate wait s% of the call's time (Coz's virtual speedup); the first run's report, then a
// {"type":"causal"} record for each: its frames per second of virtual time, and the gain over s = 0
pub fn causal(exe: str, out: str, name: str, speedups: str, rest: list): map {
  var ss = []
  for x in speedups.split(",") {
    var s = parseNum(x)
    if s == nil || s < 0 || s > 100 { printErr("fut --speedups: each is a percent, 0 to 100")  return {code: 2} }
    ss.push(s / 100)
  }
  if len(ss) == 0 || ss[0] != 0 { ss = with([0], ss) }  // (the baseline: f timed, nothing delayed)
  var first = nil
  var recs = ""
  var fps0 = 0
  for s in ss {
    var r = profiled(exe, with(["--pass", "wall", "--causal", name, "--causal-as", str(s)], rest), out, true, "fut --causal")
    if r.code != 0 { printErr("fut --causal: the run at {s * 100}% failed")  return {code: r.code} }
    var secs = 0
    var owed = 0
    var frames = 0
    var calls = 0
    for f in records(r.text) {
      if f.type == "profile" { secs = f.seconds ?? 0 }
      else if f.type == "frames" { frames = f.n ?? 0 }
      else if f.type == "causal" { owed = f.owed ?? 0  calls = f.calls ?? 0 }
    }
    if first == nil {
      var at = r.text.find("\{\"type\":\"causal\"")
      first = at < 0 ? r.text : r.text.slice(0, at)
    }
    if frames == 0 {
      printErr("fut --causal: the program marked no frames (frameMark, or g.frame()): progress is counted in frames")
      return {code: 2}
    }
    var virt = secs - owed
    var fps = virt > 0 ? frames / virt : 0
    if s == 0 { fps0 = fps }
    recs += json({type: "causal", name: name, speedup: s * 100, calls: calls, frames: frames, seconds: dec(secs, 6), virtual: dec(virt, 6),
                  fps: dec(fps, 3), gain: dec(fps0 > 0 ? fps / fps0 - 1 : 0, 4)}) + "\n"
  }
  return {code: 0, text: first + recs}
}

// fut --profile out --gpu-ablate fragment,quarter f.fut: the program as it is, then with std/gpu's render pipelines
// shading nothing (fragment) or the frame's draws covering a quarter of it (quarter); the first run's report, then
// {"type":"gpuAblation"} for each: frame times (and the GPU's, where it times passes) with and without
pub fn gpuAblate(exe: str, out: str, modes: str, rest: list): map {
  var ms = [""]
  for m in modes.split(",") {
    if m != "fragment" && m != "quarter" { printErr("fut --gpu-ablate: fragment or quarter, not {m}")  return {code: 2} }
    ms.push(m)
  }
  var first = ""
  var recs = ""
  var secs = [0, 0]
  var p50 = [0, 0]
  var p95 = [0, 0]
  var gpu = [0, 0]
  for k in 0..len(ms) {
    var a = ["--pass", "wall"]
    if k > 0 { a.push("--gpu-ablate-as")  a.push(ms[k]) }
    var r = profiled(exe, with(a, rest), out, k > 0, "fut --gpu-ablate")
    if r.code != 0 { printErr("fut --gpu-ablate: the run {k > 0 ? ms[k] : "as it is"} failed")  return {code: r.code} }
    var i = k > 0 ? 1 : 0
    gpu[i] = -1
    for f in records(r.text) {
      if f.type == "profile" { secs[i] = f.seconds ?? 0 }
      else if f.type == "frames" { p50[i] = (f.ms ?? {}).p50 ?? 0  p95[i] = (f.ms ?? {}).p95 ?? 0 }
      else if f.type == "gpuFrames" { gpu[i] = ((f.us ?? {}).p50 ?? 0) / 1000 }
    }
    if k == 0 { first = r.text  continue }
    recs += json({type: "gpuAblation", mode: ms[k], seconds: decs(secs, 6), frameP50: decs(p50, 3), frameP95: decs(p95, 3),
                  gpuP50: decs(gpu, 3), saved: dec(p50[0] > 0 ? (p50[0] - p50[1]) / p50[0] : 0, 4)}) + "\n"
  }
  return {code: 0, text: first + recs}
}

// fut std/tools/runs.fut -- (passes | evidence | ablate | causal | gpu-ablate) --profile out [--name f] [--passes
// p,q] [--repeat n] [--time f,g] [--speedups s] [--modes m] -- program args... (passes: --quiet: no run's output;
// --lenient: runs ending in other states a warning, not status 1; --name: what its messages say they're from)
fn main() {
  var a = args()
  var exe = env("FUT_EXE")
  if exe == nil || len(a) == 0 {
    printErr("std/tools/runs.fut: fut --passes, --ablate, --causal, --evidence and --gpu-ablate run it (FUT_EXE: the fut binary)")
    exit(2)
  }
  var mode = a[0]
  var o = {profile: nil, name: "", passes: "", repeat: 1, time: "", speedups: "0,25,50,75,100", modes: ""}
  var quiet = false
  var lenient = false
  var rest = []
  var i = 1
  while i < len(a) {
    var x = a[i]
    if x == "--" { rest = a.slice(i + 1, len(a))  break }
    if x == "--quiet" || x == "--lenient" {
      if x == "--quiet" { quiet = true } else { lenient = true }
      i += 1
      continue
    }
    if i + 1 >= len(a) { printErr("runs.fut: {x} wants a value")  exit(2) }
    var k = x.slice(2, len(x))
    if !o.has(k) { printErr("runs.fut: unknown option {x}")  exit(2) }
    o[k] = k == "repeat" ? parseNum(a[i + 1]) : a[i + 1]
    i += 2
  }
  if o.profile == nil { printErr("runs.fut: give --profile out")  exit(2) }
  var r = nil
  if mode == "passes" { r = passes(exe, o.passes.split(","), o.repeat, o.time, rest, !lenient, quiet, o.name == "" ? "fut --passes" : o.name) }
  else if mode == "evidence" { r = evidence(exe, o.profile, o.name, rest) }
  else if mode == "ablate" { r = ablate(exe, o.profile, o.name, rest) }
  else if mode == "causal" { r = causal(exe, o.profile, o.name, o.speedups, rest) }
  else if mode == "gpu-ablate" { r = gpuAblate(exe, o.profile, o.modes, rest) }
  else { printErr("runs.fut: passes, evidence, ablate, causal or gpu-ablate, not {mode}")  exit(2) }
  if r.code > 1 || (r.text ?? "") == "" { exit(r.code > 0 ? r.code : 1) }
  writeFile(o.profile, r.text)
  exit(r.code)
}
