// What tests/web's tests share. They check the Node tools around the wasm build (web/site.mjs, web/worker.mjs,
// tools/wasm-reloc), so they run natively and drive Node on build/fut.wasm: python3 build.py test --wasm runs them.
import "../cli/cli.fut" as cli

pub var ROOT = cli.ROOT

// node with args -> {code, out, err, timedOut}; o: {cwd, timeout}
pub fn node(args: list, o?): map {
  var cmd = {cmd: ["node"] + args, timeout: o?.timeout ?? 300}
  if o?.cwd != nil { cmd.cwd = o.cwd }
  return exec(cmd)
}

// "" when r's command succeeded, else what it said (expect w.failed(r) == "" shows it)
pub fn failed(r: map): str { return r.code == 0 ? "" : "code {r.code}\n{r.out}{r.err}" }

// a directory of name's own, empty
pub fn scratch(name: str): str { return cli.scratch("web/" + name) }

// path's files under dir, each relative to it
pub fn files(dir: str): list {
  var out = []
  for e in listDir(dir) ?? [] {
    var p = dir + "/" + e
    if fileInfo(p).kind == "dir" {
      for f in files(p) { out.push(e + "/" + f) }
    } else {
      out.push(e)
    }
  }
  return out
}

pub fn endsWith(s: str, e: str): bool { return cli.endsWith(s, e) }
pub fn startsWith(s: str, p: str): bool { return cli.startsWith(s, p) }
