// hot.fut's harness, run as a program of its own (under fut test, a background call is made at spawn, and this
// needs reads that time out). args()[0]: a JSON scenario,
//   {dir, files: [[name, text]...], target, split, flags, edits, ready, settle, timeout}
// files[0] runs with -w in dir (target: a native fut, or a .wasm under Node, FUT_SPLIT=1 when split); ready, when
// given, is waited for in its output first. Each edit [name, text, until?] comes settle seconds after the last
// (output read meanwhile); name "<stdin>" types text into its live REPL, "<wait>" only waits; until, when given, is
// waited for (up to 60 s) in what the program writes from then on. Then it has timeout seconds to end, and is killed.
// Prints {out, err} as JSON.
var spec = parseJson(readFile(args()[0]))

class Run {
  var pid
  var out = ""
  var err = ""
  var task = nil
  var done = false
  fn init(pid) { self.pid = pid }
  // what it writes in the next secs at most (one chunk); false once there's none to wait for
  fn read(secs): bool {
    if self.done { return false }
    if self.task == nil { self.task = spawn readOutput(self.pid) }
    if waitAny([self.task], secs) == nil { return true }
    var r = self.task.join()
    self.task = nil
    if r == nil {
      self.done = true
      return false
    }
    self.out += r.out
    self.err += r.err
    return true
  }
  fn settle(secs) {
    var end = clock() + secs
    while clock() < end && self.read(end - clock()) { }
  }
  // until s is in what it writes after out and err were from and ef long, or secs pass
  fn until(s, from, ef, secs) {
    var end = clock() + secs
    while !self.out.slice(from, len(self.out)).has(s) && !self.err.slice(ef, len(self.err)).has(s) && clock() < end {
      if !self.read(end - clock()) { return }
    }
  }
}

for f in spec.files { writeFile(spec.dir + "/" + f[0], f[1]) }
var main = spec.dir + "/" + spec.files[0][0]
var cmd = [spec.target]
var e = environment()
if spec.target.slice(len(spec.target) - 5, len(spec.target)) == ".wasm" {
  cmd = ["node", spec.root + "/web/run.mjs"]
  e.FUT_WASM = spec.target
  if spec.split { e.FUT_SPLIT = "1" }
}
var p = Run(startProcess({cmd: cmd + spec.flags + ["-w", main], env: e, pipeInput: true}))
if spec.ready != nil { p.until(spec.ready, 0, 0, 60) }
for ed in spec.edits {
  p.settle(spec.settle)
  var from = len(p.out)
  var ef = len(p.err)
  if ed[0] == "<stdin>" {
    if ed[1] != "" { writeInput(p.pid, ed[1]) }
  } else if ed[0] != "<wait>" {
    writeFile(spec.dir + "/" + ed[0], ed[1])
  }
  if len(ed) > 2 && ed[2] != nil { p.until(ed[2], from, ef, 60) }
}
p.settle(spec.timeout)
if !p.done { killProcess(p.pid, "SIGKILL") }
while p.read(10) { }
waitProcess(p.pid)
print(json({out: p.out, err: p.err}))
