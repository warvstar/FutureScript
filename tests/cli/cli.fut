// What tests/cli's tests share: fut run again (futPath()) on the programs beside them (programs/), each test's files
// in a directory of its own, and the JSON lines fut's commands write.

fn dirOf(p: str): str {
  var i = len(p) - 1
  while i > 0 && p[i] != "/" { i -= 1 }
  return p.slice(0, i)
}

pub var HERE = dirOf(programPath())

// programs/name, beside these tests
pub fn program(name: str): str { return HERE + "/programs/" + name }

// a directory of name's own, empty: /tmp/fut-cli-<pid>/name
pub fn scratch(name: str): str {
  var d = "/tmp/fut-cli-{processId()}/{name}"
  removeTree(d)
  makeDir(d)
  return d
}

// d and all in it (nothing there: nothing done)
pub fn removeTree(d: str) {
  var info = fileInfo(d)
  if info == nil { return }
  if info.kind == "dir" {
    for e in listDir(d) ?? [] { removeTree(d + "/" + e) }
  }
  removeFile(d)
}

// fut with args -> {code, out, err, timedOut}; o: {env: {NAME: value} added to this program's, input, cwd}
pub fn fut(args: list, o?): map {
  var cmd = {cmd: [futPath()] + args, timeout: 300}
  if o != nil {
    if o.env != nil {
      var e = environment()
      for k in o.env { e[k] = o.env[k] }
      cmd.env = e
    }
    if o.input != nil { cmd.input = o.input }
    if o.cwd != nil { cmd.cwd = o.cwd }
  }
  return exec(cmd)
}

// text's lines that are JSON objects, parsed
pub fn jsonLines(text: str): list {
  var out = []
  for l in text.split("\n") { if l.slice(0, 1) == "\{" { out.push(parseJson(l)) } }
  return out
}

// a file's JSON lines ([]: no file)
pub fn records(path: str): list { return jsonLines(readFile(path) ?? "") }

// the first of recs whose type is t ({}: none)
pub fn first(recs: list, t: str): map {
  for r in recs { if r.type == t { return r } }
  return {}
}

// recs whose type is t
pub fn all(recs: list, t: str): list {
  var out = []
  for r in recs { if r.type == t { out.push(r) } }
  return out
}

pub fn exists(path: str): bool { return fileInfo(path) != nil }

// the repository (tests/cli's parent's parent)
pub var ROOT = dirOf(dirOf(HERE))

// fut-run, beside fut: what runs a patch without the compiler
pub fn futRun(): str { return dirOf(futPath()) + "/fut-run" }

// from's files and directories copied into to (made)
pub fn copyTree(from: str, to: str) {
  if fileInfo(from)?.kind != "dir" {
    writeFile(to, readFile(from))
    return
  }
  makeDir(to)
  for e in listDir(from) ?? [] { copyTree(from + "/" + e, to + "/" + e) }
}

// s with each old made new
pub fn replaced(s: str, old: str, new: str): str { return s.split(old).join(new) }

// text's lines, without the empty one after a last newline
pub fn lines(text: str): list {
  var l = text.split("\n")
  if len(l) > 0 && l[len(l) - 1] == "" { l.pop() }
  return l
}

pub fn startsWith(s: str, p: str): bool { return s.slice(0, len(p)) == p }
pub fn endsWith(s: str, e: str): bool { return len(s) >= len(e) && s.slice(len(s) - len(e), len(s)) == e }
