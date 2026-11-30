// node:child_process for translated TypeScript: execFileSync and execSync wait (fut's exec); execFile runs exec in
// the background, its output given when it ends; spawn is fut's startProcess: a pid, output as it comes (readOutput in
// the background), exit and close events (waitProcess), kill(signal), detached: a process group of its own.

import "std/js"

// The error of a command that failed: status (its exit code), stdout, stderr; code ENOENT if it couldn't start.
pub class ExecError : js.Error {
  var status: any = nil
  var signal: any = nil
  var stdout: any = ""
  var stderr: any = ""
  var code: any = nil
  var killed: bool = false
}

fn opt(o: any, k: str): any { return js.typeof(o) == "object" && o != nil ? o[k] : nil }

fn request(cmd: str, args: list, o: any, timeout: num): map {
  var r = {cmd: [cmd, ...args], timeout: timeout}
  var cwd = opt(o, "cwd")
  if cwd != nil { r.cwd = js.string(cwd) }
  var e = opt(o, "env")
  if e != nil {  // (Node's env is the whole environment, as fut's)
    var env = {}
    for k in js.keys(e) { if e[k] != nil { env[k] = js.string(e[k]) } }
    r.env = env
  }
  var input = opt(o, "input")
  if input != nil { r.input = typeOf(input) == "u8s" ? input : js.string(input) }
  return r
}
fn secs(o: any, fallback: num): num { var t = opt(o, "timeout") return t == nil || t <= 0 ? fallback : t / 1000 }
fn out(text: str, o: any): any {
  var enc = opt(o, "encoding") ?? (js.typeof(o) == "string" ? o : nil)
  return enc == nil || enc == "buffer" ? js.bufferFrom(text) : text
}
fn failure(cmd: str, args: list, r: map, o: any): ExecError {
  var line = [cmd, ...args].join(" ")
  if r.code == 127 && r.out == "" && r.err.has("could not start") {
    var e = ExecError("spawnSync " + cmd + " ENOENT")
    e.code = "ENOENT"
    e.status = nil
    return e
  }
  var e = ExecError("Command failed: " + line + (r.err != "" ? "\n" + r.err : ""))
  e.status = r.timedOut ? nil : r.code
  e.signal = r.timedOut ? "SIGTERM" : nil
  e.killed = r.timedOut
  e.code = r.timedOut ? "ETIMEDOUT" : r.code
  e.stdout = out(r.out, o)
  e.stderr = out(r.err, o)
  return e
}

pub fn execFileSync(cmd: str, args?: any, opts?: any): any {
  var a = js.isArray(args) ? args : []
  var o = js.isArray(args) ? opts : args
  var r = exec(request(cmd, a, o, secs(o, 1e9)))
  if r.code != 0 || r.timedOut { throw failure(cmd, a, r, o) }
  var stdio = opt(o, "stdio")
  if stdio == "inherit" { if r.out != "" { js.process.stdout.write(r.out) } return nil }
  if r.err != "" && (stdio == nil || (js.isArray(stdio) && len(stdio) > 2 && stdio[2] == "inherit")) { js.process.stderr.write(r.err) }
  return out(r.out, o)
}
pub fn execSync(command: str, opts?: any): any { return execFileSync("/bin/sh", ["-c", command], opts) }

// A running child (spawn): its pid, stdout and stderr (each a Stream: on("data", f) as it writes), on("exit" | "close" |
// "error", f), kill(signal). Its stdin is nothing (fut can't write to a running process yet).
pub class Stream {
  var fs: list = []
  var enc: any = nil
  fn on(ev: str, f: fn): any { if ev == "data" { self.fs.push(f) } return self }
  fn once(ev: str, f: fn): any { return self.on(ev, f) }
  fn setEncoding(e: any): any { self.enc = e return self }
  fn emit(text: str) {
    var chunk = self.enc == nil ? js.bufferFrom(text) : text
    for f in self.fs { js.fcall(f, chunk) }
  }
}
pub class ChildProcess {
  var pid: any = nil
  var stdin: any = nil
  var stdout: any = nil
  var stderr: any = nil
  var exitCode: any = nil
  var signalCode: any = nil
  var killed: bool = false
  var task: any = nil
  var entry: any = nil
  var reading: any = nil
  var exited: bool = false
  var drained: bool = false
  var listeners: map = {}
  fn init() {
    self.stdout = Stream()
    self.stderr = Stream()
  }
  fn on(ev: str, f: fn): any {
    if !self.listeners.has(ev) { self.listeners[ev] = [] }
    self.listeners[ev].push(f)
    return self
  }
  fn once(ev: str, f: fn): any { return self.on(ev, f) }
  fn emit(ev: str, a: any, b: any) { if self.listeners.has(ev) { for f in self.listeners[ev] { js.fcall(f, a, b) } } }
  fn kill(sig?: any): bool {
    if self.pid != nil {
      if self.exited { return false }
      var ok = killProcess(self.pid, sig ?? "SIGTERM")
      if ok { self.killed = true }
      return ok
    }
    // execFile's: a background exec
    if self.task == nil || self.exitCode != nil { return false }
    self.killed = true
    js.backgroundDrop(self.task)
    self.task = nil
    var me = self
    js.queueMicrotask(fn() { me.emit("exit", nil, sig ?? "SIGTERM") me.emit("close", nil, sig ?? "SIGTERM") })
    return true
  }
  fn unref(): any {
    if self.entry != nil { self.entry.refed = false }
    if self.reading != nil { self.reading.refed = false }
    return self
  }
  fn ref(): any {
    if self.entry != nil { self.entry.refed = true }
    if self.reading != nil { self.reading.refed = true }
    return self
  }
  // its output as it comes; "close" once it has ended and both streams have
  fn read(out: str, err: str) {
    var me = self
    var refed = self.reading == nil || self.reading.refed
    self.reading = js.backgroundCall(spawn readOutput(self.pid), fn(o) {
      if o == nil { me.reading = nil me.drained = true me.closeIfDone() return }
      if o.out != "" { if out == "pipe" { me.stdout.emit(o.out) } else if out == "inherit" { js.process.stdout.write(o.out) } }
      if o.err != "" { if err == "pipe" { me.stderr.emit(o.err) } else if err == "inherit" { js.process.stderr.write(o.err) } }
      me.read(out, err)
    })
    self.reading.refed = refed
  }
  fn closeIfDone() { if self.exited && self.drained { self.emit("close", self.exitCode, self.signalCode) } }
}

fn stdioOf(o: any, i: num): str {
  var s = opt(o, "stdio")
  if s == nil { return "pipe" }
  if js.typeof(s) == "string" { return s }
  return js.isArray(s) && i < len(s) && s[i] != nil ? js.string(s[i]) : "pipe"
}

pub fn spawn_(cmd: str, args?: any, opts?: any): ChildProcess {  // (spawn is fut's word: the translator writes spawn_)
  var a = js.isArray(args) ? args : []
  var o = js.isArray(args) ? opts : args
  var c = ChildProcess()
  var out = stdioOf(o, 1)
  var err = stdioOf(o, 2)
  var argv = [cmd, ...a]
  if out == "ignore" || err == "ignore" {  // (to /dev/null: a pipe nobody reads would stop it, or end it with the program)
    var redirect = (out == "ignore" ? " >/dev/null" : "") + (err == "ignore" ? " 2>/dev/null" : "")
    argv = ["/bin/sh", "-c", "exec \"$0\" \"$@\"" + redirect, ...argv]
  }
  var req = {cmd: argv, group: opt(o, "detached") == true}
  var cwd = opt(o, "cwd")
  if cwd != nil { req.cwd = js.string(cwd) }
  var e = opt(o, "env")
  if e != nil {
    var env = {}
    for k in js.keys(e) { if e[k] != nil { env[k] = js.string(e[k]) } }
    req.env = env
  }
  try { c.pid = startProcess(req) } catch x {
    var error = ExecError("spawn " + cmd + " ENOENT")
    error.code = "ENOENT"
    js.queueMicrotask(fn() { c.emit("error", error, nil) c.emit("close", -2, nil) })
    return c
  }
  c.read(out, err)
  c.entry = js.backgroundCall(spawn waitProcess(c.pid), fn(r) {
    c.exited = true
    c.exitCode = r == nil ? nil : r.code
    c.signalCode = r == nil ? nil : r.signal
    c.emit("exit", c.exitCode, c.signalCode)
    c.closeIfDone()
  })
  return c
}

// execFile(cmd, args, opts, (err, stdout, stderr) => ...): in the background; signal (an AbortSignal) ends it
pub fn execFile(cmd: str, ...rest): ChildProcess {
  var a = []
  var o = nil
  var cb = nil
  for x in rest {
    if js.isArray(x) { a = x }
    else if js.typeof(x) == "function" { cb = x }
    else if js.typeof(x) == "object" { o = x }
  }
  var c = ChildProcess()
  c.task = spawn exec(request(cmd, a, o, secs(o, 1e9)))
  var t = c.task
  c.entry = js.backgroundCall(t, fn(r) {
    c.task = nil
    c.exitCode = r.code
    var err = r.code != 0 || r.timedOut ? failure(cmd, a, r, o) : nil
    if err != nil { err.code = r.timedOut ? nil : r.code }
    if cb != nil { cb(err, out(r.out, o), out(r.err, o)) }
    c.emit("exit", r.code, nil)
    c.emit("close", r.code, nil)
  })
  var sig = opt(o, "signal")
  if sig != nil {
    sig.addEventListener("abort", fn() {
      if js.backgroundDrop(t) {
        c.task = nil
        var e = ExecError("The operation was aborted")
        e.name = "AbortError"
        e.code = "ABORT_ERR"
        if cb != nil { cb(e, out("", o), out("", o)) }
      }
    }, {once: true})
  }
  return c
}
