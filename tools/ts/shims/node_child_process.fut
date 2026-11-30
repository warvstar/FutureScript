// node:child_process for translated TypeScript, over fut's exec: execFileSync and execSync wait; execFile and spawn
// run in the background (spawn exec(...)) while the event loop runs, their output delivered when the process ends
// (fut's exec gives it whole: no streaming). A child has no pid (fut doesn't give one); kill() ends it.
// spawn with detached and stdio "ignore", then unref(): the process is left running on its own (nohup).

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

// the command fut's exec runs: env (Node's: the whole environment) through env -i
fn argv(cmd: str, args: list, o: any): list {
  var e = opt(o, "env")
  if e == nil { return [cmd, ...args] }
  var out = ["/usr/bin/env", "-i"]
  for k in js.keys(e) { if e[k] != nil { out.push(k + "=" + js.string(e[k])) } }
  out.push(cmd)
  return [...out, ...args]
}
fn request(cmd: str, args: list, o: any, timeout: num): map {
  var r = {cmd: argv(cmd, args, o), timeout: timeout}
  var cwd = opt(o, "cwd")
  if cwd != nil { r.cwd = js.string(cwd) }
  var input = opt(o, "input")
  if input != nil { r.input = typeOf(input) == "u8s" ? js.bufferText(input, "utf8") : js.string(input) }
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

// A running child: stdout and stderr (each a Stream: on("data", f)), on("exit" | "close" | "error", f), kill().
pub class Stream {
  var fs: list = []
  fn on(ev: str, f: fn): any { if ev == "data" { self.fs.push(f) } return self }
  fn setEncoding(e: any): any { return self }
  fn emit(chunk: any) { for f in self.fs { js.fcall(f, chunk) } }
}
pub class ChildProcess {
  var pid: any = nil
  var stdout: any = nil
  var stderr: any = nil
  var exitCode: any = nil
  var killed: bool = false
  var task: any = nil
  var entry: any = nil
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
    if self.task == nil || self.exitCode != nil { return false }
    self.killed = true
    js.backgroundDrop(self.task)
    self.task = nil
    var me = self
    js.queueMicrotask(fn() { me.emit("exit", nil, sig ?? "SIGTERM") me.emit("close", nil, sig ?? "SIGTERM") })
    return true
  }
  fn unref(): any { if self.entry != nil { self.entry.refed = false } return self }
  fn ref(): any { if self.entry != nil { self.entry.refed = true } return self }
}

pub fn spawn_(cmd: str, args?: any, opts?: any): ChildProcess {  // (spawn is fut's word: the translator writes spawn_)
  var a = js.isArray(args) ? args : []
  var o = js.isArray(args) ? opts : args
  var c = ChildProcess()
  if opt(o, "detached") == true && opt(o, "stdio") == "ignore" {
    // on its own: started now, not waited for
    var r = exec(request("/bin/sh", ["-c", "nohup \"$0\" \"$@\" >/dev/null 2>&1 &", ...argv(cmd, a, o)], o, 10))
    c.exitCode = nil
    return c
  }
  c.task = spawn exec(request(cmd, a, o, secs(o, 1e9)))
  c.entry = js.backgroundCall(c.task, fn(r) {
    c.task = nil
    if r.code == 127 && r.out == "" && r.err.has("could not start") {
      var e = ExecError("spawn " + cmd + " ENOENT")
      e.code = "ENOENT"
      c.emit("error", e, nil)
      c.emit("close", -2, nil)
      return
    }
    if r.out != "" { c.stdout.emit(js.bufferFrom(r.out)) }
    if r.err != "" { c.stderr.emit(js.bufferFrom(r.err)) }
    c.exitCode = r.code
    c.emit("exit", r.code, nil)
    c.emit("close", r.code, nil)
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
