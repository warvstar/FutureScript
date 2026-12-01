// What tests/commands' tests share. They run fut's commands with run(), so they run natively and in wasm alike
// (tests/cli's run fut again with exec: natively only): each on a copy of the programs beside them (programs/), in
// a directory of its own under build/commands/<native or wasm>/.

fn dirOf(p: str): str {
  var i = len(p) - 1
  while i > 0 && p[i] != "/" { i -= 1 }
  return p.slice(0, i)
}

pub var HERE = dirOf(programPath())
pub var ROOT = dirOf(dirOf(HERE))
pub var WASM = futPath() == nil  // (the wasm build has no binary to name)

// programs/name, beside these tests
pub fn program(name: str): str { return HERE + "/programs/" + name }

// d and all in it (nothing there: nothing done)
pub fn removeTree(d: str) {
  var entries = listDir(d)
  if entries != nil {
    for e in entries { removeTree(d + "/" + e) }
  }
  removeFile(d)
}

// a directory of name's own, empty
pub fn scratch(name: str): str {
  var d = "{ROOT}/build/commands/{WASM ? "wasm" : "native"}/{name}"
  removeTree(d)
  return d
}

// from's files, copied into to
pub fn copyTree(from: str, to: str) {
  var entries = listDir(from)
  if entries == nil {
    writeFile(to, readFile(from))
    return
  }
  for e in entries { copyTree(from + "/" + e, to + "/" + e) }
}

// files {relative path: text} written under d
pub fn writeTree(d: str, files: map) {
  for f in files { writeFile(d + "/" + f, files[f]) }
}

// fut args... file programArgs... -> {code, out, err, timedOut}
pub fn fut(args: list, file: str, programArgs?): map {
  return run({file: file, args: args, programArgs: programArgs ?? [], timeout: 120})
}

// s with each old replaced by new
pub fn replaced(s: str, old: str, new: str): str { return s.split(old).join(new) }

// text's lines, without the last one's line break
pub fn lines(text: str): list {
  var ls = text.split("\n")
  if len(ls) > 0 && ls[len(ls) - 1] == "" { ls.pop() }
  return ls
}

// text's lines that are JSON objects, parsed
pub fn jsonLines(text: str): list {
  var out = []
  for l in text.split("\n") { if l.slice(0, 1) == "\{" { out.push(parseJson(l)) } }
  return out
}

pub fn startsWith(s: str, p: str): bool { return s.slice(0, len(p)) == p }
