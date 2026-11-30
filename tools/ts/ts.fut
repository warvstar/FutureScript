// The TypeScript translator's command line.
//   fut tools/ts/ts.fut build <src dir or .ts file> <out dir>   each .ts (not .d.ts) under src -> out/<same path>.fut
//   fut tools/ts/ts.fut run <file.ts> [out dir]                  translate its directory, then run the file's fut
//   fut tools/ts/ts.fut show <file.ts> [--convert]               print the fut text of one file (its directory translated)
//   fut tools/ts/ts.fut convert <src dir or .ts file> <out dir> as build, but idiomatic fut to keep and edit: TS types
//                                                                as fut types, comments kept, zod schemas as fut
//                                                                types and plain checks (zodgen.fut), and a // js:
//                                                                marker wherever fut's meaning may differ from JS's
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
  makeDir(out)
  proj.outDir = realPath(out)
  var mods = []
  var seen = {}
  var mounts = {}  // "_pkg/<name>/" -> the package's directory: its modules translate under out/_pkg/<name>
  var i = 0
  while i < len(files) {
    var f = files[i]
    i += 1
    if seen.has(f) { continue }
    seen[f] = true
    var path = sourceOf(root, mounts, f)
    var text = readFile(path)
    if text == nil { throw "{path}: no such file [ts-import]" }
    var tree = ps.parse(text, path)
    mods.push([f, em.index(proj, f.slice(0, f.len() - 3), tree)])
    for dep in imported(tree, f, convert == true) { proj.importedMods[dep.slice(0, dep.len() - 3)] = true if !seen.has(dep) { files.push(dep) } }
    for pkg in packageImports(tree, f, path, mounts, proj) { proj.importedMods[pkg.slice(0, pkg.len() - 3)] = true if !seen.has(pkg) { files.push(pkg) } }
  }
  var written = []
  for pair in mods {
    var f = pair[0]
    var fut = em.emit(proj, pair[1], sourceOf(root, mounts, f), convert == true, keepLog == true)
    var path = out + "/" + f.slice(0, f.len() - 3) + ".fut"
    writeFile(path, fut)
    written.push(path)
  }
  // the shims the modules import (known once they're emitted)
  var shimFiles = {}
  var todo = []
  for name in proj.shims.keys() { todo.push(em.shimFile(name)) }
  while len(todo) > 0 {  // each shim, and the shims it imports (mcp: zod)
    var file = todo.pop()
    if shimFiles.has(file) { continue }
    var text = readFile(em.shimDir() + "/" + file + ".fut")
    if text == nil { throw "the shim {file}.fut isn't in {em.shimDir()} [ts-import]" }
    shimFiles[file] = text
    for line in text.split("\n") {
      if strings.startsWith(line, "import \"./") { todo.push(line.slice(10, line.find(".fut"))) }
    }
  }
  for file in shimFiles.keys() {
    var text = shimFiles[file]
    var path = out + "/_shims/" + file + ".fut"
    writeFile(path, text)
    written.push(path)
  }
  return written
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

// Where module f (a path relative to the root, or under a package's _pkg/<name>/) is read from.
fn sourceOf(root: str, mounts: map, f: str): str {
  for prefix in mounts.keys() { if strings.startsWith(f, prefix) { return mounts[prefix] + "/" + f.slice(prefix.len(), f.len()) } }
  return root + "/" + f
}

// The modules (_pkg/<name>/<file>.ts) of the packages tree imports by name that have TypeScript source and no shim,
// found as Node finds them: node_modules/<name> in the importing file's directory or one above it, its
// package.json's exports (or main) naming a .ts file. Records each in proj.packages for the emitter.
fn packageImports(tree: map, f: str, path: str, mounts: map, proj: any): list {
  var out = []
  for st in tree.body {
    var from = st.k == "Import" ? st.from : (st.k == "ExportNamed" || st.k == "ExportAll") && st.from != nil ? st.from : nil
    if from == nil || strings.startsWith(from, ".") || strings.startsWith(from, "/") || em.isShim(from) || (st.k == "Import" && typesOnly(st)) { continue }
    var parts = from.split("/")
    var n = strings.startsWith(from, "@") && len(parts) > 1 ? 2 : 1
    var name = parts.slice(0, n).join("/")
    var sub = len(parts) > n ? "./" + parts.slice(n, len(parts)).join("/") : "."
    var dir = packageDir(path, name)
    if dir == nil { continue }
    var file = packageEntry(dir, sub)
    if file == nil { continue }
    var prefix = "_pkg/" + name + "/"
    mounts[prefix] = dir
    var mod = prefix + file
    proj.packages[f.slice(0, f.len() - 3) + "|" + from] = mod.slice(0, mod.len() - 3)
    out.push(mod)
  }
  return out
}
fn packageDir(path: str, name: str): any {
  var dir = path.split("/")
  dir.pop()
  while len(dir) > 0 {
    var d = dir.join("/") + "/node_modules/" + name
    if readFile(d + "/package.json") != nil { return realPath(d) ?? d }
    dir.pop()
  }
  return nil
}
// The .ts file (relative to the package's directory, without ./) that subpath sub of the package in dir names.
fn packageEntry(dir: str, sub: str): any {
  var pkg = parseJson(readFile(dir + "/package.json"))
  var target = nil
  var ex = pkg.has("exports") ? pkg.exports : nil
  if typeOf(ex) == "string" && sub == "." { target = ex }
  else if typeOf(ex) == "map" {
    var e = ex.has(sub) ? ex[sub] : nil
    if e == nil && sub == "." && !ex.has(".") && !strings.startsWith(ex.keys()[0] ?? ".", ".") { e = ex }  // conditions only
    while typeOf(e) == "map" {
      var next = nil
      for c in ["import", "default", "types", "node"] { if next == nil && e.has(c) { next = e[c] } }
      e = next
    }
    target = e
  } else if sub == "." { target = pkg.has("main") ? pkg.main : pkg.has("types") ? pkg.types : nil }
  if typeOf(target) != "string" || !strings.endsWith(target, ".ts") || strings.endsWith(target, ".d.ts") { return nil }
  return strings.startsWith(target, "./") ? target.slice(2, target.len()) : target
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
      var o = r.out
      if o != "" { print(o.len() > 0 && o.byte(o.len() - 1) == 10 ? o.slice(0, o.len() - 1) : o) }
      if r.err != "" { printErr(r.err.byte(r.err.len() - 1) == 10 ? r.err.slice(0, r.err.len() - 1) : r.err) }
      if r.code != 0 { exit(r.code) }
    } else { usage() }
  } catch e {
    print(e)
    exit(1)
  }
}
pub fn listHas(l: list, x: any): bool { for y in l { if y == x { return true } } return false }
