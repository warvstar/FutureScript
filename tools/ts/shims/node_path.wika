// node:path (POSIX) for translated TypeScript: `import { join } from "node:path"` becomes this module. Node's
// behavior, not its code: normalize, join, resolve, relative, dirname, basename, extname, isAbsolute, parse, format.

import "std/js"

pub var sep = "/"
pub var delimiter = ":"

fn starts(s: str, p: str): bool ! { return s.len() >= p.len() && s.slice(0, p.len()) == p }

// . and .. resolved, slashes collapsed; abs: whether .. stops at the root (else it stays at the front)
fn segments(path: str, abs: bool): list ! {
  var out = []
  for part in path.split("/") {
    if part == "" || part == "." { continue }
    if part == ".." {
      if len(out) > 0 && out[len(out) - 1] != ".." { out.pop() }
      else if !abs { out.push("..") }
      continue
    }
    out.push(part)
  }
  return out
}

pub fn isAbsolute(p: str): bool ! { return starts(p, "/") }

pub fn normalize(p: str): str ! {
  if p == "" { return "." }
  var abs = isAbsolute(p)
  var trailing = p[p.len() - 1] == "/"
  var s = segments(p, abs).join("/")
  if s == "" && !abs { s = "." }
  if s != "" && s != "." && trailing { s = s + "/" }
  else if s == "." && trailing { s = "./" }
  return abs ? "/" + s : s
}

pub fn join(...parts): str ! {
  var kept = []
  for p in parts {
    if js.typeof(p) != "string" { throw js.TypeError("The \"path\" argument must be of type string. Received " + js.inspect(p, 1)) }
    if p != "" { kept.push(p) }
  }
  return len(kept) == 0 ? "." : normalize(kept.join("/"))
}

pub fn resolve(...parts): str {
  var path = ""
  var i = len(parts) - 1
  while i >= 0 && !isAbsolute(path) {
    var p = parts[i]
    if js.typeof(p) != "string" { throw js.TypeError("The \"paths[" + str(i) + "]\" argument must be of type string. Received " + js.inspect(p, 1)) }
    if p != "" { path = path == "" ? p : p + "/" + path }
    i -= 1
  }
  if !isAbsolute(path) { path = cwd() + (path == "" ? "" : "/" + path) }
  return "/" + segments(path, true).join("/")
}

pub fn relative(from: str, to: str): str {
  var a = segments(resolve(from), true)
  var b = segments(resolve(to), true)
  var same = 0
  while same < len(a) && same < len(b) && a[same] == b[same] { same += 1 }
  var out = []
  for i in same..len(a) { out.push("..") }
  for i in same..len(b) { out.push(b[i]) }
  return out.join("/")
}

pub fn dirname(p: str): str ! {
  if p == "" { return "." }
  var end = p.len()
  while end > 1 && p[end - 1] == "/" { end -= 1 }
  var i = end - 1
  while i >= 0 && p[i] != "/" { i -= 1 }
  if i < 0 { return "." }
  while i > 0 && p[i - 1] == "/" { i -= 1 }
  return i == 0 ? "/" : p.slice(0, i)
}

pub fn basename(p: str, ext?: str): str ! {
  var end = p.len()
  while end > 0 && p[end - 1] == "/" { end -= 1 }
  if end == 0 { return "" }
  var i = end - 1
  while i >= 0 && p[i] != "/" { i -= 1 }
  var b = p.slice(i + 1, end)
  if ext != nil && ext != b && b.len() >= ext.len() && b.slice(b.len() - ext.len(), b.len()) == ext { b = b.slice(0, b.len() - ext.len()) }
  return b
}

pub fn extname(p: str): str ! {
  var b = basename(p)
  var i = b.len() - 1
  while i > 0 && b[i] != "." { i -= 1 }
  if i <= 0 { return "" }
  var k = 0
  while k < b.len() && b[k] == "." { k += 1 }
  return i < k ? "" : b.slice(i, b.len())
}

pub fn parse(p: str): map ! {
  var base = basename(p)
  var ext = extname(p)
  var dir = dirname(p)
  if dir == "." && !starts(p, ".") { dir = "" }
  return {root: isAbsolute(p) ? "/" : "", dir: dir, base: base, ext: ext, name: base.slice(0, base.len() - ext.len())}
}

pub fn format(o: map): str ! {
  var dir = o["dir"] ?? o["root"] ?? ""
  var base = o["base"] ?? (o["name"] ?? "") + (o["ext"] ?? "")
  if dir == "" { return base }
  return dir == o["root"] ? dir + base : dir + "/" + base
}

pub var posix = {sep: sep, delimiter: delimiter, join: join, resolve: resolve, relative: relative, dirname: dirname,
  basename: basename, extname: extname, isAbsolute: isAbsolute, normalize: normalize, parse: parse, format: format}
