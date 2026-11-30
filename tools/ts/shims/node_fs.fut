// node:fs (the Sync functions) for translated TypeScript: `import { readFileSync } from "node:fs"` becomes this
// module. Node's behavior over fut's file builtins (readFile, writeFile, appendFile, fileInfo, makeDir, removeFile,
// realPath, listDir), with Node's errors: a SystemError with code ENOENT and the rest, and Node's message.
// A Buffer is fut's u8s. Writing bytes that aren't UTF-8 text isn't supported (fut has no str of raw bytes from
// u8s yet); reading them is.

import "std/js"
import "./node_path.fut" as path

// Node's error for a failed system call: err.code is ENOENT, EEXIST and the rest.
pub class SystemError : js.Error {
  var code: str = ""
  var errno: num = 0
  var syscall: str = ""
  var path: any = nil
}
var CODES = {ENOENT: [-2, "no such file or directory"], EEXIST: [-17, "file already exists"], EISDIR: [-21, "illegal operation on a directory"],
  ENOTDIR: [-20, "not a directory"], ENOTEMPTY: [-66, "directory not empty"], EACCES: [-13, "permission denied"], EBADF: [-9, "bad file descriptor"]}
fn fail(code: str, syscall: str, p: any) {
  var e = SystemError("{code}: {CODES[code][1]}, {syscall}" + (p == nil ? "" : " '{p}'"))
  e.code = code
  e.errno = CODES[code][0]
  e.syscall = syscall
  e.path = p
  throw e
}

fn encodingOf(opts: any): any {
  if js.typeof(opts) == "string" { return opts }
  if js.typeof(opts) == "object" && opts != nil { return opts["encoding"] }
  return nil
}
fn text(data: any): str {
  if js.typeof(data) == "string" { return data }
  if typeOf(data) == "u8s" { return js.bufferText(data, "utf8") }
  return js.string(data)
}
fn chmod(p: str, mode: any) {
  if mode == nil { return }
  exec(["/bin/chmod", js.toString(mode, 8), p])
}
fn parentDir(p: str, syscall: str) {
  var d = path.dirname(p)
  var i = fileInfo(d)
  if i == nil { fail("ENOENT", syscall, p) }
  if i.kind != "dir" { fail("ENOTDIR", syscall, p) }
}

pub fn existsSync(p: any): bool { return js.typeof(p) == "string" && fileInfo(p) != nil }

pub fn readFileSync(p: str, opts?: any): any {
  var i = fileInfo(p)
  if i == nil { fail("ENOENT", "open", p) }
  if i.kind == "dir" { fail("EISDIR", "read", nil) }
  var t = readFile(p)
  if t == nil { fail("EACCES", "open", p) }
  var enc = encodingOf(opts)
  if enc == nil { return js.bufferFrom(t) }
  return enc == "utf8" || enc == "utf-8" ? t : js.bufferText(js.bufferFrom(t), enc)
}

pub fn writeFileSync(p: str, data: any, opts?: any) {
  parentDir(p, "open")
  if fileInfo(p) != nil && fileInfo(p).kind == "dir" { fail("EISDIR", "open", p) }
  var flag = js.typeof(opts) == "object" && opts != nil ? opts["flag"] : nil
  if flag == "a" { appendFile(p, text(data)) } else { writeFile(p, text(data)) }
  chmod(p, js.typeof(opts) == "object" && opts != nil ? opts["mode"] : nil)
}

pub fn appendFileSync(p: str, data: any, opts?: any) {
  parentDir(p, "open")
  appendFile(p, text(data))
}

pub fn mkdirSync(p: str, opts?: any): any {
  var o = js.typeof(opts) == "object" && opts != nil ? opts : {}
  var mode = js.typeof(opts) == "number" ? opts : o["mode"]
  var i = fileInfo(p)
  if o["recursive"] == true {
    if i != nil {
      if i.kind != "dir" { fail("EEXIST", "mkdir", p) }
      return nil
    }
    // the first directory it makes (Node returns it), each made with the mode
    var first = p
    var d = path.dirname(p)
    while fileInfo(d) == nil && d != "/" && d != "." { first = d d = path.dirname(d) }
    makeDir(p)
    if mode != nil {
      var x = p
      while x.len() >= first.len() { chmod(x, mode) if x == first { break } x = path.dirname(x) }
    }
    return path.resolve(first)
  }
  if i != nil { fail("EEXIST", "mkdir", p) }
  parentDir(p, "mkdir")
  makeDir(p)
  chmod(p, mode)
  return nil
}

// fs.Stats: size, mtimeMs, isFile(), isDirectory() (links followed)
pub class Stats {
  var size: num = 0
  var mtimeMs: num = 0
  var mtime: any = nil
  var kind: str = ""
  fn init(i: map) {
    self.size = i.size
    self.mtimeMs = i.modified * 1000
    self.mtime = js.Date(self.mtimeMs)
    self.kind = i.kind
  }
  fn isFile(): bool { return self.kind == "file" }
  fn isDirectory(): bool { return self.kind == "dir" }
  fn isSymbolicLink(): bool { return false }
}
pub fn statSync(p: str, opts?: any): any {
  var i = fileInfo(p)
  if i == nil {
    if js.typeof(opts) == "object" && opts != nil && opts["throwIfNoEntry"] == false { return nil }
    fail("ENOENT", "stat", p)
  }
  return Stats(i)
}
pub fn lstatSync(p: str, opts?: any): any { return statSync(p, opts) }

pub fn realpathSync(p: str): str {
  var r = realPath(p)
  if r == nil { fail("ENOENT", "realpath", p) }
  return r
}

pub fn rmSync(p: str, opts?: any) {
  var o = js.typeof(opts) == "object" && opts != nil ? opts : {}
  var i = fileInfo(p)
  if i == nil {
    if o["force"] == true { return }
    fail("ENOENT", "rm", p)
  }
  if i.kind == "dir" {
    if o["recursive"] != true { var e = SystemError("Path is a directory: rm returned EISDIR (is a directory) " + p) e.code = "ERR_FS_EISDIR" throw e }
    removeTree(p)
    return
  }
  removeFile(p)
}
fn removeTree(p: str) {  // (rm -r: a link inside is removed, not followed)
  var r = exec(["/bin/rm", "-rf", "--", p])
  if r.code != 0 { fail("EACCES", "rm", p) }
}
pub fn unlinkSync(p: str) {
  var i = fileInfo(p)
  if i == nil { fail("ENOENT", "unlink", p) }
  if i.kind == "dir" { fail("EISDIR", "unlink", p) }
  removeFile(p)
}

// a directory's entry, with withFileTypes
pub class Dirent {
  var name: str = ""
  var parentPath: str = ""
  var kind: str = ""
  fn init(dir: str, name: str) {
    self.name = name
    self.parentPath = dir
    var i = fileInfo(dir + "/" + name)
    self.kind = i == nil ? "other" : i.kind
  }
  fn isFile(): bool { return self.kind == "file" }
  fn isDirectory(): bool { return self.kind == "dir" }
  fn isSymbolicLink(): bool { return false }
}
pub fn readdirSync(p: str, opts?: any): list {
  var names = listDir(p)
  if names == nil { fail(fileInfo(p) == nil ? "ENOENT" : "ENOTDIR", "scandir", p) }
  if js.typeof(opts) == "object" && opts != nil && opts["withFileTypes"] == true {
    var out = []
    for n in names { out.push(Dirent(p, n)) }
    return out
  }
  return names
}

pub fn copyFileSync(from: str, to: str) {
  var t = readFile(from)
  if t == nil { fail("ENOENT", "copyfile", from) }
  parentDir(to, "copyfile")
  writeFile(to, t)
}

pub fn renameSync(from: str, to: str) {
  if fileInfo(from) == nil { fail("ENOENT", "rename", from) }
  var r = exec(["/bin/mv", "-f", from, to])
  if r.code != 0 { fail("ENOENT", "rename", from) }
}

// openSync/readSync/closeSync: the file is read whole at open (enough for reading part of one)
var open = {}
var nextFd = 20
pub fn openSync(p: str, flags?: any): num {
  var t = readFile(p)
  if t == nil { fail("ENOENT", "open", p) }
  var fd = nextFd
  nextFd += 1
  open[str(fd)] = t
  return fd
}
// reads up to n bytes from position at (nil: 0) into buf from offset off; the count read
pub fn readSync(fd: num, buf: any, off?: num, n?: num, at?: any): num {
  var t = open[str(fd)]
  if t == nil { fail("EBADF", "read", nil) }
  var o = off ?? 0
  var k = n ?? len(buf) - o
  var from = at ?? 0
  var count = 0
  while count < k && from + count < t.len() && o + count < len(buf) {
    buf[o + count] = t.byte(from + count)
    count += 1
  }
  return count
}
pub fn closeSync(fd: num) {
  if !open.has(str(fd)) { fail("EBADF", "close", nil) }
  open.remove(str(fd))
}

pub var constants = {F_OK: 0, R_OK: 4, W_OK: 2, X_OK: 1}
