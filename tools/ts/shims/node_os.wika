// node:os for translated TypeScript: homedir, hostname, tmpdir, platform, EOL (from the environment, or asked of the
// system once).

import "std/js"

pub var EOL = "\n"

pub fn homedir(): str { return env("HOME") ?? "/" }

var host = nil
pub fn hostname(): str {
  if host == nil { var r = exec(["/bin/hostname"]) host = r.code == 0 ? r.out.trim() : "localhost" }
  return host
}

pub fn tmpdir(): str {
  var t = env("TMPDIR") ?? "/tmp"
  return t.len() > 1 && t[t.len() - 1] == "/" ? t.slice(0, t.len() - 1) : t
}

pub fn platform(): str { return "darwin" }
pub fn type(): str { return "Darwin" }
pub fn arch(): str { var r = exec(["/usr/bin/uname", "-m"]) return r.out.trim() == "arm64" ? "arm64" : "x64" }
pub fn release(): str { return exec(["/usr/bin/uname", "-r"]).out.trim() }
pub fn cpus(): list { var out = [] for i in 0..cores() { out.push({model: "", speed: 0}) } return out }
pub fn availableParallelism(): num { return cores() }
pub fn userInfo(): map {
  var name = env("USER") ?? exec(["/usr/bin/id", "-un"]).out.trim()
  return {username: name, homedir: homedir(), shell: env("SHELL"), uid: js.process.getuid(), gid: -1}
}
