// The TypeScript translator's command line.
//   fut tools/ts/ts.fut build <src dir or .ts file> <out dir>   each .ts (not .d.ts) under src -> out/<same path>.fut
//   fut tools/ts/ts.fut run <file.ts> [out dir]                  translate its directory, then run the file's fut
//   fut tools/ts/ts.fut show <file.ts> [--convert]               print the fut text of one file (its directory translated)
//   fut tools/ts/ts.fut convert <src dir or .ts file> <out dir> as build, but idiomatic fut to keep and edit: TS types
//                                                                as fut types, comments kept, and a // js: marker
//                                                                wherever fut's meaning may differ from JS's
// Errors: file:line: message [ts-code], exit code 1.

import "std/strings"
import "./parser.fut" as ps
import "./emit.fut" as em

// The .ts files under dir (relative paths, sorted).
fn tsFiles(dir: str, rel: str, out: list) {
  var names = listDir(rel == "" ? dir : dir + "/" + rel)
  if names == nil { return }
  for n in names {
    if n == "node_modules" || n[0] == "." { continue }
    var r = rel == "" ? n : rel + "/" + n
    if strings.endsWith(n, ".ts") && !strings.endsWith(n, ".d.ts") { out.push(r) }
    else if listDir(dir + "/" + r) != nil { tsFiles(dir, r, out) }
  }
}

// Translates src (a directory: every .ts under it; a .ts file: it and the modules it imports) into out; the paths
// written.
pub fn build(src: str, out: str, convert?: bool, keepLog?: bool): list {
  var files = []
  var root = src
  if strings.endsWith(src, ".ts") {
    var parts = src.split("/")
    var name = parts.pop()
    root = len(parts) == 0 ? "." : parts.join("/")
    files.push(name)
  } else { tsFiles(root, "", files) }
  var proj = em.Project()
  var mods = []
  var seen = {}
  var i = 0
  while i < len(files) {
    var f = files[i]
    i += 1
    if seen.has(f) { continue }
    seen[f] = true
    var text = readFile(root + "/" + f)
    if text == nil { throw "{root}/{f}: no such file [ts-import]" }
    var tree = ps.parse(text, root + "/" + f)
    mods.push([f, em.index(proj, f.slice(0, f.len() - 3), tree)])
    for dep in imported(tree, f, convert == true) { if !seen.has(dep) { files.push(dep) } }
  }
  var written = []
  for pair in mods {
    var f = pair[0]
    var fut = em.emit(proj, pair[1], root + "/" + f, convert == true, keepLog == true)
    var path = out + "/" + f.slice(0, f.len() - 3) + ".fut"
    writeFile(path, fut)
    written.push(path)
  }
  // the shims the modules import (known once they're emitted)
  for name in proj.shims.keys() {
    var text = readFile(shimDir() + "/" + name + ".fut")
    var path = out + "/_shims/" + name + ".fut"
    writeFile(path, text)
    written.push(path)
  }
  return written
}

// Where the shims for npm packages are: $FUT_TS/shims, else tools/ts/shims under the working directory.
fn shimDir(): str {
  var home = env("FUT_TS")
  for d in [home == nil ? nil : home + "/shims", "tools/ts/shims", "shims"] {
    if d != nil && readFile(d + "/zod.fut") != nil { return d }
  }
  throw "can't find the translator's shims (tools/ts/shims): run from the fut repository, or set FUT_TS to tools/ts [ts-import]"
}

// The .ts files (relative to the root) that tree, the module at path f, imports.
fn imported(tree: map, f: str, types: bool): list {
  var out = []
  for st in tree.body {
    if st.k == "Import" && typesOnly(st) && !types { continue }  // (convert mode reads them: it writes the types)
    var from = st.k == "Import" ? st.from : (st.k == "ExportNamed" || st.k == "ExportAll") && st.from != nil ? st.from : nil
    if from == nil || !(strings.startsWith(from, "./") || strings.startsWith(from, "../")) || strings.endsWith(from, ".fut") { continue }
    var p = from
    for ext in [".ts", ".js", ".mjs"] { if strings.endsWith(p, ext) { p = p.slice(0, p.len() - ext.len()) } }
    var dir = f.split("/")
    dir.pop()
    for part in p.split("/") {
      if part == "." || part == "" { continue }
      if part == ".." { if len(dir) > 0 { dir.pop() } } else { dir.push(part) }
    }
    out.push(dir.join("/") + ".ts")
  }
  return out
}

// Does import st bring in only types (import type, or every name marked type)? Then nothing is loaded for it.
pub fn typesOnly(st: map): bool {
  if st.typeOnly { return true }
  if st.def != nil || st.ns != nil || len(st.specs) == 0 { return false }
  for sp in st.specs { if !sp.typeOnly { return false } }
  return true
}

fn usage() {
  print("usage: fut tools/ts/ts.fut build <src> <out> | convert <src> <out> | run <file.ts> [out] | show <file.ts> [--convert]")
}

fn main() {
  var a = args()
  if len(a) < 2 { usage() return }
  var cmd = a[0]
  try {
    if (cmd == "build" || cmd == "convert") && len(a) == 3 {
      var w = build(a[1], a[2], cmd == "convert")
      print("wrote {len(w)} file{len(w) == 1 ? "" : "s"} to {a[2]}")
    } else if cmd == "run" || cmd == "show" {
      var file = a[1]
      var conv = listHas(a, "--convert")
      var rest = []
      for x in a { if x != "--convert" { rest.push(x) } }
      var out = len(rest) > 2 ? rest[2] : "/tmp/fut-ts-out"
      build(file, out, conv)
      var parts = file.split("/")
      var name = parts[len(parts) - 1]
      var fut = out + "/" + name.slice(0, name.len() - 3) + ".fut"
      if cmd == "show" { print(readFile(fut)) return }
      var r = run(fut)
      if r.out != "" { exec(["printf", "%s", r.out]) }
      if r.err != "" { print(r.err) }
    } else { usage() }
  } catch e {
    print(e)
    exec(["sh", "-c", "exit 1"])
  }
}
pub fn listHas(l: list, x: any): bool { for y in l { if y == x { return true } } return false }
