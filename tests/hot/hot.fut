// What tests/hot's tests share: a program run with -w (fut's live reload) while files change under it, by
// programs/live.fut. The build under test: FUT_HOT (a native fut, or fut.wasm / fut-mt.wasm, run under Node), and
// FUT_HOT_SPLIT=1 to run it split (a client applying patches another instance compiles); this fut when unset.
import "../cli/cli.fut" as cli

pub var TARGET = env("FUT_HOT") ?? futPath()
pub var SPLIT = env("FUT_HOT_SPLIT") == "1"
pub var WASM = cli.endsWith(TARGET, ".wasm")

var n = 0

// files[0][0] run with -w, files ([[name, text]...]) beside it, and edits ([name, text, until?]: see programs/live.fut)
// made as it runs -> {out, err}. o: {ready, settle (s, 0.4), timeout (s to end after the last edit, 6), flags}
pub fn live(files: list, edits: list, o?): map {
  n += 1
  var d = cli.scratch("hot-{n}")
  var spec = {dir: d, root: cli.ROOT, files: files, target: TARGET, split: SPLIT, edits: edits, ready: o?.ready,
              settle: o?.settle ?? 0.4, timeout: o?.timeout ?? 6, flags: o?.flags ?? []}
  writeFile(d + "/spec.json", json(spec))
  var r = exec({cmd: [futPath(), cli.HERE + "/programs/live.fut", d + "/spec.json"], timeout: 600})
  if r.code != 0 { return {out: "", err: "live.fut failed: {r.code}\n{r.out}{r.err}"} }
  var got = parseJson(r.out)
  cli.removeTree(d)
  return got
}

// s's words (split on spaces and line breaks), as Python's split()
pub fn words(s: str): list {
  var out = []
  for l in s.split("\n") {
    for w in l.split(" ") { if w != "" { out.push(w) } }
  }
  return out
}

// text's lines, without the empty one after a last newline
pub fn lines(text: str): list { return cli.lines(text) }

pub fn startsWith(s: str, p: str): bool { return cli.startsWith(s, p) }

// s with each old made new
pub fn replaced(s: str, old: str, new: str): str { return cli.replaced(s, old, new) }

// programs/name.tmpl with each @KEY@ made subs[KEY]
pub fn program(name: str, subs?): str {
  var s = readFile(cli.HERE + "/programs/{name}.tmpl")
  for k in subs ?? {} { s = cli.replaced(s, "@{k}@", str(subs[k])) }
  return s
}
