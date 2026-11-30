// Differential check: each .ts file given (or each in a directory) runs under Node (the reference) and, translated,
// under fut; their outputs must match line for line. Node runs TypeScript by stripping its types, so a file using
// syntax that isn't erasable (enum, constructor parameter properties) keeps Node's output in <file>.out instead.
//   fut tools/ts/diff.fut <file.ts | dir> [-v] [--convert]   (--convert: the convert-mode translation; where it
//   differs at a marked site, <file>.convert.out holds what it gives)
// Exit code 1 if any differs.

import "std/strings"
import "./ts.fut" as ts

fn lines(s: str): list {
  var l = s.split("\n")
  if len(l) > 0 && l[len(l) - 1] == "" { l.pop() }
  return l
}

// "" if a and b match, else what differs.
fn compare(want: str, got: str): str {
  var a = lines(want)
  var b = lines(got)
  var n = len(a) > len(b) ? len(a) : len(b)
  for i in 0..n {
    var x = i < len(a) ? a[i] : "<no line>"
    var y = i < len(b) ? b[i] : "<no line>"
    if x != y { return "  line {i + 1}:\n    node: {x}\n    fut:  {y}" }
  }
  return ""
}

fn check(file: str, verbose: bool, convert: bool): bool {
  // convert mode may differ where it marks a // js: site: <file>.convert.out pins what it gives there
  var expected = (convert ? readFile(file.slice(0, file.len() - 3) + ".convert.out") : nil) ?? readFile(file.slice(0, file.len() - 3) + ".out")
  var node = expected != nil ? {out: expected, code: 0, err: ""} : exec({cmd: ["node", file], timeout: 60})
  if node.code != 0 {
    print("FAIL {file}\n  node failed: {node.err.slice(0, 400)}")
    return false
  }
  var parts = file.split("/")
  var name = parts[len(parts) - 1]
  var out = "/tmp/fut-ts-diff"
  var fut = nil
  try {
    ts.build(file, out, convert, convert)
    fut = run(out + "/" + name.slice(0, name.len() - 3) + ".fut")
  } catch e {
    print("FAIL {file}\n  translate: {e}")
    return false
  }
  var want = node.out + (node.code != 0 ? "<exit {node.code}>\n" : "")
  var got = fut.out + (fut.code != 0 ? "<exit {fut.code}>\n" : "")
  var d = compare(want, got)
  if d == "" { print("ok   {file}") return true }
  print("FAIL {file}\n{d}")
  if fut.err != "" { print("  fut stderr: {fut.err.slice(0, 600)}") }
  if verbose { print("  --- fut output ---\n{fut.out}") }
  return false
}

fn main() {
  var a = args()
  if len(a) == 0 { print("usage: fut tools/ts/diff.fut <file.ts | dir> [-v]") return }
  var verbose = ts.listHas(a, "-v")
  var convert = ts.listHas(a, "--convert")
  var files = []
  if strings.endsWith(a[0], ".ts") { files.push(a[0]) }
  else { for n in listDir(a[0]) ?? [] { if strings.endsWith(n, ".ts") { files.push(a[0] + "/" + n) } } }
  var bad = 0
  for f in files { if !check(f, verbose, convert) { bad += 1 } }
  print("{len(files) - bad}/{len(files)} match")
  if bad > 0 { exec(["sh", "-c", "exit 1"]) }
}
