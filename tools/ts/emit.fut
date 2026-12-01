// TypeScript tree -> fut source, line for line: each statement goes on its TS line, so fut's errors and stack
// traces point at the .ts line. Where JS and fut semantics may differ and the types don't prove they don't, the
// output calls std/js (imported as js). What fut can't express is an error ending in a [ts-...] code.

import "./parser.fut" as ps
import "./zodgen.fut" as zg
import "std/strings"

// ---- types: {t} with t one of num str bool nil any list map fn inst obj; opt: nil allowed too; el: a list's
// items; name: an inst's class or an obj's interface; ret: a fn's result.
var ANY = {t: "any"}
var NUM = {t: "num"}
var STR = {t: "str"}
var BOOL = {t: "bool"}
var NIL = {t: "nil"}
var FN = {t: "fn"}
var MAP = {t: "map"}
fn listOf(el: map): map ! { return {t: "list", el: el} }
fn instOf(name: str): map ! { return {t: "inst", name: name} }
fn optional(t: map): map ! {
  var r = {}
  for k in t.keys() { r[k] = t[k] }
  r.opt = true
  return r
}
// A type that may be undefined, not only null: fut's nil is both, but JSON.stringify leaves out an object's undefined
// field and writes a null one, so an object literal's fields of this type are named to js.defined (objectLit).
var UNDEF = {t: "nil", undef: true}
fn undefinedOr(t: map): map ! {
  if t.t == "nil" { return UNDEF }
  var r = optional(t)
  r.undef = true
  return r
}
// Is a value of type t truthy exactly when fut thinks so (only nil and false falsy)?
fn plainTruth(t: map): bool ! {
  if t.t == "bool" { return !t.has("opt") }
  return t.t == "list" || t.t == "map" || t.t == "fn" || t.t == "inst" || t.t == "obj" || t.t == "nil"
}

// Words fut reserves, and its builtins: a TS name that is one gets a _ after it.
// fut's words that can't name a field or method (after a dot either), and those that also can't name a global.
var reserved = {"if": true, "else": true, "while": true, "for": true, "in": true, "return": true, "throw": true, "try": true,
  "catch": true, "break": true, "continue": true, "var": true, "fn": true, "class": true, "import": true, "true": true,
  "false": true, "nil": true, "self": true, "super": true, "extern": true, "yield": true}
var futWords = {"fn": true, "nil": true, "self": true, "extern": true, "js": true, "main": true, "reload": true, "catch": true,
  "try": true, "yield": true, "super": true, "class": true, "import": true, "in": true}
var builtins = {"args": true, "arity": true, "channel": true, "char": true, "circle": true, "clear": true, "clock": true,
  "cores": true, "env": true, "exec": true, "execAll": true, "fetch": true, "fetchAll": true, "waitAny": true, "fiber": true, "floor": true,
  "json": true, "key": true, "len": true, "listDir": true, "mousedown": true, "mousex": true, "mousey": true,
  "parseJson": true, "parseNum": true, "present": true, "print": true, "readFile": true, "rect": true, "screensize": true,
  "sleep": true, "sqrt": true, "str": true, "time": true, "touches": true, "typeOf": true, "window": true, "writeFile": true,
  "int": true, "isa": true, "random": true, "seed": true, "budget": true, "stepCount": true, "frameMark": true, "profileCount": true, "profileRecord": true, "profileSite": true, "todo": true, "run": true,
  "freeze": true, "thaw": true, "isFrozen": true, "frozenCount": true, "f64s": true, "f32s": true, "u32s": true,
  "i32s": true, "u8s": true, "vec2f": true, "vec3f": true, "vec4f": true, "wgsl": true, "spawn": true,
  "appendFile": true, "cwd": true, "exit": true, "fileInfo": true, "makeDir": true, "readLine": true, "realPath": true,
  "removeFile": true, "printErr": true, "startProcess": true, "readOutput": true, "writeInput": true, "closeInput": true, "waitProcess": true, "killProcess": true,
  "processId": true, "waitSignal": true}
fn futName(n: str): str ! {
  var s = n
  if s[0] == "#" { s = "priv_" + s.slice(1, s.len()) }
  if s.has("$") { s = strings.replace(s, "$", "_S") }
  if futWords.has(s) || builtins.has(s) { s = s + "_" }
  return s
}

// A field's or method's name: after a dot fut's builtins (len, exec, print...) don't clash; its keywords still do.
fn fieldName(n: str): str ! {
  var s = n
  if s[0] == "#" { s = "priv_" + s.slice(1, s.len()) }
  if s.has("$") { s = strings.replace(s, "$", "_S") }
  if reserved.has(s) { s = s + "_" }
  return s
}

// A string literal in fut's syntax.
pub fn quote(s: str): str ! {
  var out = ["\""]
  var a = 0
  for i in 0..s.len() {
    var c = s.byte(i)
    var e = c == 34 ? "\\\"" : c == 92 ? "\\\\" : c == 123 ? "\\\{" : c == 125 ? "\\\}" : c == 10 ? "\\n" : c == 9 ? "\\t" : c == 13 ? "\\r" : c == 0 ? "\\0" : c < 32 ? "\\u\{" + hex(c) + "\}" : ""
    if e != "" { out.push(s.slice(a, i)) out.push(e) a = i + 1 }
  }
  out.push(s.slice(a, s.len()))
  out.push("\"")
  return out.join("")
}
fn hex(n: num): str ! {
  var ds = "0123456789abcdef"
  return n < 16 ? ds[n] : ds[int(n / 16)] + ds[n % 16]
}
fn numText(v: num): str ! {
  if v != v { return "(0 / 0)" }
  if v == 1 / 0 { return "(1 / 0)" }
  return str(v)
}

// ---- scopes: which locals closures capture and change (those live in a one-item list, as fut closures copy)

class Binding {
  var name: str = ""      // in the fut output
  var depth: num = 0      // its function's nesting (0: the module's top level, a fut global)
  var captured: bool = false
  var assigned: bool = false
  var type: any = nil
  var kind: str = ""      // var let const param fn class import
  var hoisted: bool = false  // a var declared at its function's start (its declarations are assignments)
  var over: any = nil        // a for-range counter over this list's indexes (its name)
  var ready: bool = true     // false while a let/const's declaration hasn't run yet
  var early: bool = false    // a closure made before the declaration ran uses it: its box is made at the block's start
  var fnLit: any = nil       // a const's value when that is a function literal (its parameters known)
  fn init(name: str, depth: num, kind: str) { self.name = futName(name) self.depth = depth self.kind = kind }
  fn boxed(): bool { return self.depth > 0 && self.captured && self.assigned }
}

class Scope {
  var names: map = {}
  var parent: any = nil
  var depth: num = 0
  var isFn: bool = false
  fn init(parent: any, depth: num, isFn: bool) { self.parent = parent self.depth = depth self.isFn = isFn }
  fn find(n: str): any {
    var s = self
    while s != nil {
      if s.names.has(n) { return s.names[n] }
      s = s.parent
    }
    return nil
  }
}

// Does the function literal take n arguments (none of them left over)?
fn fits(f: map, n: num): bool {
  for p in f.params { if p.rest { return true } }
  return len(f.params) >= n
}
fn setReady(p: map, v: bool) {
  if p.k == "Ident" { if p.has("binding") && p.binding != nil { p.binding.ready = v } return }
  if p.k == "Default" || p.k == "Rest" { setReady(p.target, v) return }
  if p.k == "ArrPat" { for x in p.items { if x != nil { setReady(x, v) } } return }
  if p.k == "ObjPat" { for pr in p.props { setReady(pr.value, v) } if p.rest != nil { setReady(p.rest, v) } }
}
fn earlyNames(p: map, out: list) {
  if p.k == "Ident" { if p.has("binding") && p.binding != nil && p.binding.early { out.push(p.binding.name) } return }
  if p.k == "Default" || p.k == "Rest" { earlyNames(p.target, out) return }
  if p.k == "ArrPat" { for x in p.items { if x != nil { earlyNames(x, out) } } return }
  if p.k == "ObjPat" { for pr in p.props { earlyNames(pr.value, out) } if p.rest != nil { earlyNames(p.rest, out) } }
}

// The web platform's classes and functions std/js has (as js.Name).
var webClasses = ["Date", "URL", "URLSearchParams", "Headers", "Response", "AbortController", "AbortSignal", "DOMException", "EventTarget", "URIError"]
var webFns = ["setTimeout", "setInterval", "clearTimeout", "clearInterval", "queueMicrotask", "fetch", "encodeURIComponent",
  "encodeURI", "decodeURIComponent", "decodeURI", "structuredClone"]

// Walks a module's tree once before emitting: makes a Binding per declaration (node.binding) and points each
// name use at its Binding (node.ref).
class Resolver {
  var scope: any = nil
  fn init(top: Scope) { self.scope = top }
  fn declare(n: str, kind: str): Binding {
    var b = Binding(n, self.scope.depth, kind)
    self.scope.names[n] = b
    return b
  }
  fn push(isFn: bool) { self.scope = Scope(self.scope, self.scope.depth + (isFn ? 1 : 0), isFn) }
  fn pop() { self.scope = self.scope.parent }
  fn fnScope(): Scope {
    var s = self.scope
    while !s.isFn && s.parent != nil { s = s.parent }
    return s
  }
  // let/const/class/function names of a block are visible in all of it; var names in all of the function.
  fn hoist(body: list) {
    for st in body {
      var s = st.k == "Export" || st.k == "ExportDefault" ? st.d : st
      if s.k == "Var" && s.kind != "var" { for d in s.decls { self.patternNames(d.target, s.kind) } }
      if s.k == "FnDecl" { s.binding = self.declare(s.name, "fn") }
      if s.k == "ClassDecl" { s.binding = self.declare(s.name, "class") }
      if s.k == "Enum" { s.binding = self.declare(s.name, "const") }
    }
    var fs = self.fnScope()
    var save = self.scope
    self.scope = fs
    for st in body { self.hoistVars(st) }
    self.scope = save
  }
  fn hoistVars(s: any) {
    if s == nil || typeOf(s) != "map" { return }
    if s.k == "Export" { self.hoistVars(s.d) return }
    if s.k == "Var" && s.kind == "var" { for d in s.decls { self.patternNames(d.target, "var") } return }
    if s.k == "If" { self.hoistVars(s.then) self.hoistVars(s.else) }
    if s.k == "Block" { for x in s.body { self.hoistVars(x) } }
    if s.k == "For" { self.hoistVars(s.init) self.hoistVars(s.body) }
    if s.k == "ForOf" || s.k == "ForIn" { self.hoistVars(s.left) self.hoistVars(s.body) }
    if s.k == "While" || s.k == "DoWhile" || s.k == "Labeled" { self.hoistVars(s.body) }
    if s.k == "Try" { self.hoistVars(s.body) self.hoistVars(s.handler) self.hoistVars(s.fin) }
    if s.k == "Switch" { for c in s.cases { for x in c.body { self.hoistVars(x) } } }
  }
  fn patternNames(p: map, kind: str) {
    if p.k == "Ident" { if !self.scope.names.has(p.name) || kind != "var" { p.binding = self.declare(p.name, kind) } else { p.binding = self.scope.names[p.name] } return }
    if p.k == "Default" { self.patternNames(p.target, kind) return }
    if p.k == "Rest" { self.patternNames(p.target, kind) return }
    if p.k == "ArrPat" { for x in p.items { if x != nil { self.patternNames(x, kind) } } return }
    if p.k == "ObjPat" { for pr in p.props { self.patternNames(pr.value, kind) } if p.rest != nil { self.patternNames(p.rest, kind) } }
  }
  fn ref(n: map, assigning: bool) {
    var b = self.scope.find(n.name)
    if b == nil { return }
    n.ref = b
    if b.depth < self.scope.depth { b.captured = true if !b.ready && b.depth > 0 { b.early = true b.assigned = true } }
    if assigning { b.assigned = true }
  }
  fn statements(body: list) {
    self.hoist(body)
    for s in body { if s.k == "Var" && s.kind != "var" { for d in s.decls { setReady(d.target, false) } } }
    for s in body { self.stmt(s) }
  }
  fn stmt(s: any) {
    if s == nil { return }
    var k = s.k
    if k == "Export" || k == "Declare" { self.stmt(s.d) return }
    if k == "ExportDefault" { if s.d.k == "FnDecl" || s.d.k == "ClassDecl" { self.stmt(s.d) } else { self.expr(s.d) } return }
    if k == "Var" {
      for d in s.decls {
        if d.init != nil { self.expr(d.init) }
        setReady(d.target, true)
        self.patternUses(d.target)
        if s.kind == "var" && d.init != nil { self.patternAssign(d.target) }
      }
      return
    }
    if k == "Expr" { self.expr(s.e) return }
    if k == "Return" || k == "Throw" { if s.e != nil { self.expr(s.e) } return }
    if k == "If" { self.expr(s.test) self.block(s.then) self.block(s.else) return }
    if k == "Block" { self.push(false) self.statements(s.body) self.pop() return }
    if k == "While" { self.expr(s.test) self.block(s.body) return }
    if k == "DoWhile" { self.block(s.body) self.expr(s.test) return }
    if k == "Labeled" { self.stmt(s.body) return }
    if k == "For" {
      self.push(false)
      if s.init != nil {
        if s.init.k == "Var" { self.hoist([s.init]) }
        self.stmt(s.init)
      }
      if s.test != nil { self.expr(s.test) }
      if s.update != nil { self.expr(s.update) }
      self.block(s.body)
      self.pop()
      return
    }
    if k == "ForOf" || k == "ForIn" {
      self.expr(s.right)
      self.push(false)
      if s.left.k == "Var" { self.hoist([s.left]) self.patternUses(s.left.decls[0].target) if s.left.kind == "var" { self.patternAssign(s.left.decls[0].target) } }
      else { self.assignTarget(s.left.e) }
      self.block(s.body)
      self.pop()
      return
    }
    if k == "Try" {
      self.block(s.body)
      if s.handler != nil {
        self.push(false)
        if s.param != nil { self.patternNames(s.param, "let") }
        self.statements(s.handler.body)
        self.pop()
      }
      self.block(s.fin)
      return
    }
    if k == "Switch" {
      self.expr(s.disc)
      self.push(false)
      var all = []
      for c in s.cases { for x in c.body { all.push(x) } }
      self.hoist(all)
      for c in s.cases { if c.test != nil { self.expr(c.test) } for x in c.body { self.stmt(x) } }
      self.pop()
      return
    }
    if k == "FnDecl" { self.function(s) return }
    if k == "ClassDecl" { self.classBody(s) return }
    if k == "Enum" { for m in s.members { if m.init != nil { self.expr(m.init) } } return }
  }
  fn block(s: any) {
    if s == nil { return }
    if s.k == "Block" { self.push(false) self.statements(s.body) self.pop() } else { self.push(false) self.statements([s]) self.pop() }
  }
  fn patternUses(p: map) {  // defaults inside a pattern are expressions
    if p.k == "Default" { self.expr(p.e) self.patternUses(p.target) return }
    if p.k == "ArrPat" { for x in p.items { if x != nil { self.patternUses(x) } } return }
    if p.k == "ObjPat" { for pr in p.props { if pr.key.k == "Computed" { self.expr(pr.key.e) } self.patternUses(pr.value) } return }
    if p.k == "Rest" { self.patternUses(p.target) }
  }
  fn patternAssign(p: map) {
    if p.k == "Ident" { self.ref(p, true) return }
    if p.k == "Default" { self.patternAssign(p.target) return }
    if p.k == "Rest" { self.patternAssign(p.target) return }
    if p.k == "ArrPat" { for x in p.items { if x != nil { self.patternAssign(x) } } return }
    if p.k == "ObjPat" { for pr in p.props { self.patternAssign(pr.value) } if p.rest != nil { self.patternAssign(p.rest) } }
  }
  fn assignTarget(t: map) {
    if t.k == "Ident" { self.ref(t, true) return }
    if t.k == "Member" { self.expr(t.e) return }
    if t.k == "Index" { self.expr(t.e) self.expr(t.index) return }
    if t.k == "Default" { self.expr(t.e) self.assignTarget(t.target) return }
    if t.k == "ArrPat" || t.k == "ObjPat" || t.k == "Rest" { self.patternUses(t) self.patternAssign(t) }
  }
  fn function(f: map) {
    self.push(true)
    f.scope = self.scope
    for p in f.params {
      self.patternNames(p.target, "param")
      if p.default != nil { self.expr(p.default) }
      self.patternUses(p.target)
    }
    var async = f.has("async") && f.async
    if async { self.push(true) f.bodyScope = self.scope }
    self.statements(f.body.body)
    if async { self.pop() }
    self.pop()
  }
  fn classBody(c: map) {
    if c.super != nil { self.expr(c.super) }
    for m in c.members {
      if m.k == "Field" { if m.value != nil { self.push(true) self.expr(m.value) self.pop() } }
      else if m.k != "Abstract" { self.function(m) }
      if m.key.k == "Computed" { self.expr(m.key.e) }
    }
  }
  fn expr(e: any) {
    if e == nil { return }
    var k = e.k
    if k == "Ident" { self.ref(e, false) return }
    if k == "Num" || k == "Str" || k == "Bool" || k == "Null" || k == "This" || k == "Super" || k == "Regex" { return }
    if k == "Tpl" { for x in e.exprs { self.expr(x) } return }
    if k == "Arr" { for x in e.items { if x != nil { self.expr(x) } } return }
    if k == "Obj" { for pr in e.props { if pr.has("key") && pr.key.k == "Computed" { self.expr(pr.key.e) } self.expr(pr.value) } return }
    if k == "Fn" { self.function(e) return }
    if k == "ClassExpr" { self.classBody(e) return }
    if k == "Assign" {
      self.expr(e.e)
      if e.op != "=" && e.target.k == "Ident" { self.ref(e.target, false) }
      self.assignTarget(e.target)
      return
    }
    if k == "Update" { self.assignTarget(e.e) return }
    if k == "Member" { self.expr(e.e) return }
    if k == "Index" { self.expr(e.e) self.expr(e.index) return }
    if k == "Call" || k == "New" { self.expr(e.callee) for a in e.args { self.expr(a) } return }
    if k == "Spread" || k == "Paren" || k == "Unary" || k == "Await" || k == "NonNull" || k == "As" || k == "Yield" { self.expr(e.e) return }
    if k == "Bin" || k == "Logic" { self.expr(e.a) self.expr(e.b) return }
    if k == "Cond" { self.expr(e.test) self.expr(e.then) self.expr(e.else) return }
    if k == "Seq" { for x in e.items { self.expr(x) } return }
  }
}

// ---- the project: every module's exports and classes, read before any is emitted

pub class Project {
  var modules: map = {}   // path (no extension) -> Module info
  var classes: map = {}   // class name -> its declaration (a later one with the same name wins)
  var outDir: any = nil   // where the .fut files go (absolute), if known: process.argv[1] is the entry's
  var importedMods: map = {}  // the module paths something translated imports (the rest are entries)
  var packages: map = {}  // "<module path>|<package specifier>" -> the module path of the package's TS source (ts.fut)
  var shims: map = {}     // packages imported, done by tools/ts/shims/<name>.fut (copied to out/_shims)
  var zod: map = {}       // convert mode: "mod:name" -> the zod schema const name is (zodgen's node), or false
  var zodUses: any = nil  // convert mode: "mod:name" -> how the schema is used: {parse, safeParse, json, value}
  var zodHelpers: any = nil  // shims/zodchecks.fut's functions: name -> text
  fn init() {}
}

pub class Module {
  var path: str = ""       // relative, no extension: "a/b"
  var tree: any = nil
  var exports: map = {}    // exported name -> its local name, or {from, name} (export {name} from "from")
  var stars: list = []     // export * from these
  var values: map = {}     // names declared as values (a const and a type can share a name)
  var defaultName: any = nil
  var types: map = {}      // interface/alias name -> its TS type node
  fn init(path: str, tree: map) { self.path = path self.tree = tree }
}

// Records what tree's module exports, and its classes, into the project.
pub fn index(proj: Project, path: str, tree: map): Module {
  var m = Module(path, tree)
  for st in tree.body {
    var s = st
    var exported = false
    if s.k == "Export" { s = s.d exported = true }
    if s.k == "Declare" { continue }
    if s.k == "ClassDecl" { proj.classes[s.name] = s s.module = path }
    if s.k == "Var" || s.k == "FnDecl" || s.k == "ClassDecl" || s.k == "Enum" { for n in declNames(s) { m.values[n] = true } }
    if s.k == "Interface" { m.types[s.name] = len(s.extends) == 0 ? s.body : {k: "TInter", types: s.extends + [s.body]} }
    if s.k == "TypeAlias" { m.types[s.name] = s.type }
    if exported {
      var names = declNames(s)
      for n in names { m.exports[n] = n }
    }
    if st.k == "ExportDefault" {
      var d = st.d
      if (d.k == "FnDecl" || d.k == "ClassDecl") && d.name != nil { m.defaultName = d.name if d.k == "ClassDecl" { proj.classes[d.name] = d d.module = path } }
      else if d.k == "Ident" { m.defaultName = d.name }
      else { m.defaultName = "default_" }
    }
    if st.k == "ExportNamed" && st.from != nil {
      for sp in st.specs { if !sp.typeOnly { m.exports[sp.exported] = {from: st.from, name: sp.local} } }
    }
    if st.k == "ExportAll" && st.ns == nil { m.stars.push(st.from) }
    if st.k == "ExportNamed" && st.from == nil {
      for sp in st.specs {
        if sp.exported == "default" { m.defaultName = sp.local } else { m.exports[sp.exported] = sp.local }
      }
    }
  }
  proj.modules[path] = m
  return m
}
// The module path (relative, no extension) a module at path means by the import specifier from; nil if not one.
fn resolveRel(proj: Project, path: str, from: str): any {
  if !(strings.startsWith(from, "./") || strings.startsWith(from, "../")) { return nil }
  var p = from
  for ext in [".ts", ".tsx", ".js", ".mjs"] { if strings.endsWith(p, ext) { p = p.slice(0, p.len() - ext.len()) } }
  var dir = path.split("/")
  dir.pop()
  for part in p.split("/") {
    if part == "." || part == "" { continue }
    if part == ".." { if len(dir) > 0 { dir.pop() } } else { dir.push(part) }
  }
  var r = dir.join("/")
  if !proj.modules.has(r) && proj.modules.has(r + "/index") { r = r + "/index" }
  return proj.modules.has(r) ? r : nil
}
// Where module m's export name is declared, following export {...} from and export * from: {path, name}; nil if m
// doesn't export it.
pub fn origin(proj: Project, m: Module, name: str, depth: num): any {
  if depth > 32 { return nil }
  var e = m.exports[name]
  if typeOf(e) == "string" { return {path: m.path, name: e} }
  if e != nil {
    var p = resolveRel(proj, m.path, e.from)
    if p == nil { return nil }
    var t = proj.modules[p]
    if e.name == "default" { return t.defaultName == nil ? nil : {path: p, name: t.defaultName} }
    if t.types.has(e.name) && !t.values.has(e.name) { return {path: p, name: e.name} }
    return origin(proj, t, e.name, depth + 1)
  }
  for f in m.stars {
    var p = resolveRel(proj, m.path, f)
    if p != nil { var o = origin(proj, proj.modules[p], name, depth + 1) if o != nil { return o } }
  }
  return nil
}
// The import path from the module at a to the one at b: "./x", "../y/z".
fn relPath(a: str, b: str): str {
  var from = a.split("/")
  from.pop()
  var to = b.split("/")
  var same = 0
  while same < len(from) && same < len(to) - 1 && from[same] == to[same] { same += 1 }
  var parts = []
  for i in same..len(from) { parts.push("..") }
  if len(parts) == 0 { parts.push(".") }
  for i in same..len(to) { parts.push(to[i]) }
  return parts.join("/")
}
fn lowerFirst(s: str): str { return s == "" ? s : strings.lower(s[0]) + s.slice(1, s.len()) }
fn capFirst(s: str): str { return s == "" ? s : strings.upper(s[0]) + s.slice(1, s.len()) }
// Where the shims for npm packages are: $FUT_TS/shims, else tools/ts/shims under the working directory.
pub fn shimDir(): str {
  var home = env("FUT_TS")
  for d in [home == nil ? nil : home + "/shims", "tools/ts/shims", "shims"] {
    if d != nil && readFile(d + "/zod.fut") != nil { return d }
  }
  throw "can't find the translator's shims (tools/ts/shims): run from the fut repository, or set FUT_TS to tools/ts [ts-import]"
}
fn declNames(s: map): list {
  if s.k == "FnDecl" || s.k == "ClassDecl" || s.k == "Enum" || s.k == "Interface" || s.k == "TypeAlias" { return [s.name] }
  if s.k == "Var" {
    var out = []
    for d in s.decls { if d.target.k == "Ident" { out.push(d.target.name) } }
    return out
  }
  return []
}

// ---- the emitter

pub class Emitter {
  var proj: any = nil
  var mod: any = nil
  var file: str = ""
  var out: list = []
  var cur: num = 1         // the output's current line
  var fresh: bool = true   // at the start of a line or a block: no ; needed before a statement
  var open: bool = false   // just after a {
  var inClass: bool = false  // between a class body's members (no ; there)
  var tmp: num = 0
  var cls: any = nil       // the class whose method this is
  var localNames: map = {} // every name a variable of this module has (an import's alias takes another)
  var inString: num = 0    // inside a template's {...}: a fut string can't break a line there
  var objThis: any = nil   // in an object literal's methods: the variable their this is (js.withThis)
  var labels: list = []    // enclosing loops/switches: {label, kind, fut, cont}
  var fnInfo: any = nil    // the function being emitted: {method, arrow, result}
  var imports: map = {}    // local name -> fut text ("b.f")
  var importLines: list = []
  var typesInScope: map = {}
  var warnings: list = []
  var shimAliases: map = {}  // shim package -> its import alias here
  var dynImports: list = []  // the imports import("a shim") needs, added to the head line after the body
  var pre: any = nil       // while a condition is lowered: statements its assignments become (nil: none allowed)
  // convert mode: idiomatic fut, each site where it may differ from JS marked // js: (see note)
  var convert: bool = false
  var keepLog: bool = false  // convert mode, checked against Node (diff.fut): console.log stays JS's, so output compares
  var notes: map = {}      // line -> what to check there
  var typeImports: map = {}  // a type's local name -> {path, name}: imported for its type only
  var needed: map = {}     // module path -> alias: imports convert mode adds for the types it writes
  var modAlias: map = {}   // module path -> the alias this module imports it as
  var stdUsed: map = {}    // convert mode: the std packages its rewrites call (lists, strings, math)
  var typeMod: str = ""    // the module whose names the type being read uses (its own, or an imported type's)
  var zodHere: list = []   // convert mode: this module's zod schemas, {c, ir}, in order
  var zodPatterns: map = {}  // their regexes: "source/flags" -> the var it's compiled into
  var zodTaken: map = {}   // the names written for them
  fn init(proj: Project, mod: Module, file: str) {
    self.proj = proj
    self.mod = mod
    self.file = file
    self.typeMod = mod.path
  }
  fn fail(line: num, msg: str, code: str) { throw "{self.file}:{line}: {msg} [{code}]" }
  // Writes s. Its line breaks were counted where they were made (at, brk), so s's aren't counted again.
  fn w(s: str) {
    if s == "" { return }
    self.out.push(s)
    var c = s[s.len() - 1]
    self.fresh = c == "\n" || c == "\{"
    self.open = c == "\{"
  }
  // What f writes, as text (not written).
  fn capture(f: fn): str {
    var save = self.out
    var saveFresh = self.fresh
    self.out = []
    f()
    var text = self.out.join("")
    self.out = save
    self.fresh = saveFresh
    return text
  }
  // Moves the output to line (if it is behind), else separates the next statement with ;.
  fn at(line: any) {
    if line != nil && self.cur < line {
      var parts = []
      while self.cur < line { parts.push("\n") self.cur += 1 }
      self.out.push(parts.join(""))
      self.fresh = true
      return
    }
    if !self.fresh { self.out.push(self.inClass ? " " : "; ") self.fresh = true }
    else if self.open { self.out.push(" ") self.open = false }
  }
  // Inside brackets: newlines to reach line, as text to put before the next item.
  fn brk(line: any): str {
    if line == nil || self.cur >= line || self.inString > 0 { return "" }
    var parts = []
    while self.cur < line { parts.push("\n") self.cur += 1 }
    return parts.join("")
  }
  fn temp(): str { self.tmp += 1 return "_t{self.tmp}" }
  // convert mode: a // js: marker on line (what a person should check there: where fut's meaning may differ)
  fn note(line: any, text: str) {
    if !self.convert || line == nil { return }
    if !self.notes.has(line) { self.notes[line] = [] }
    if !listHas(self.notes[line], text) { self.notes[line].push(text) }
  }

  // ---- convert mode: TS types as fut types
  // A type declaration: interface I { } or type T = ..., as fut's type T = ....
  fn typeDecl(s: map, pub: bool) {
    self.at(s.line)
    var text = ""
    if s.k == "Interface" {
      var items = []
      for e in s.extends { var ms = self.objMembers(e) if ms == nil { items = nil break } for m in ms { items.push({m: m, multi: false}) } }
      for m in s.body.members { if items != nil { items.push({m: m, multi: true}) } }
      text = items == nil ? "map" : self.shapeText(items)
    } else {
      var zr = s.type.k == "TRef" ? self.zodRef(s.type) : nil
      if zr == nil { text = self.typeText(s.type, true) }
      else {
        // z.infer<typeof X>: X's type, written where X is (unless this is another name for it)
        var c = self.zodConstIn(zr.name, zr.mod)
        if c != nil && self.zodInput(c) == zr.input {
          if zr.name == s.name && zr.mod == self.mod.path { return }
          text = self.zodQual(zr.mod) + futName(zr.name)
        } else { text = self.typeText(self.zodNode(zr), true) }
      }
    }
    self.w((pub ? "pub " : "") + "type " + self.typeName(s.name, self.mod) + " = " + text)
  }
  // A type's fut name: a TS type may share its name with a value, which fut doesn't allow (it gets Type after it).
  fn typeName(name: str, m: Module): str { return m.values.has(name) && self.zodConstIn(name, m.path) == nil ? futName(name) + "Type" : futName(name) }
  // The members of an object type, or of the interface or alias it names; nil if it isn't one.
  fn objMembers(n: any): any {
    if n == nil { return nil }
    if n.k == "TObj" { return n.members }
    if n.k == "TScoped" { return self.objMembers(n.node) }
    if n.k == "TZod" { return self.zodMembers(n) }
    if n.k == "TRef" && self.zodOf(n) != nil { return self.objMembers(self.zodOf(n)) }
    if n.k == "TInter" {
      var all = []
      for x in n.types { var ms = self.objMembers(x) if ms == nil { return nil } for m in ms { all.push(m) } }
      return all
    }
    if n.k == "TRef" && len(n.args) == 0 && self.typesInScope.has(n.name) {
      var d = self.typesInScope[n.name]
      if d.has("resolving") { return nil }
      d.resolving = true
      var r = d.k == "TScoped" ? nil : self.objMembers(d)
      d.remove("resolving")
      return r
    }
    return nil
  }
  // {a: T, b: U?}; items: {m, multi}: a multi one goes on its own line (a declaration's own members).
  fn shapeText(items: list): str {
    var parts = []
    var seen = {}
    for it in items {
      var m = it.m
      if m.has("index") || m.has("call") || m.name == nil || seen.has(m.name) { continue }
      seen[m.name] = true
      var t = m.has("method") ? "fn" : self.typeText(m.type, false)
      if m.optional && t != "any" && t != "nil" && !strings.endsWith(t, "?") && !t.has("| nil") && !strings.startsWith(t, "nil |") { t = t.has(" | ") ? t + " | nil" : t + "?" }
      var key = validKey(m.name) ? m.name : quote(m.name)
      parts.push((it.multi ? self.brk(m.line) : "") + key + ": " + t)
    }
    return "\{" + parts.join(", ") + "\}"
  }
  // A TS type as fut type text ("any" where fut can't say it).
  fn typeText(n: any, multi: bool): str {
    if n == nil { return "any" }
    var k = n.k
    if k == "TKey" {
      var v = n.v
      if v == "number" { return "num" }
      if v == "string" { return "str" }
      if v == "boolean" { return "bool" }
      if v == "undefined" || v == "null" || v == "void" { return "nil" }
      if v == "object" { return "map" }
      return "any"
    }
    if k == "TLit" { var t = typeOf(n.v) return t == "string" ? quote(n.v) : t == "number" ? numText(n.v) : n.v ? "true" : "false" }
    if k == "TArr" { var el = self.typeText(n.el, false) return el == "any" ? "list" : "list<" + el + ">" }
    if k == "TTuple" { return "list" }
    if k == "TFn" { return "fn" }
    if k == "TRecord" { var v = self.typeText(n.value, false) return v == "any" ? "map" : "map<str, " + v + ">" }
    if k == "TObj" {
      for m in n.members { if m.has("index") && m.index { var v = self.typeText(m.type, false) return v == "any" ? "map" : "map<str, " + v + ">" } }
      var items = []
      for m in n.members { items.push({m: m, multi: multi}) }
      return self.shapeText(items)
    }
    if k == "TUnion" {
      var parts = []
      self.unionParts(n, parts)
      var texts = []
      for x in parts {
        var t = self.typeText(x, false)
        if t == "any" { return "any" }
        if !listHas(texts, t) { texts.push(t) }
      }
      // T | nil, with T one name, is T?
      if len(texts) == 2 && texts[1] == "nil" && !texts[0].has(" ") { return texts[0] + "?" }
      if len(texts) == 2 && texts[0] == "nil" && !texts[1].has(" ") { return texts[1] + "?" }
      return texts.join(" | ")
    }
    if k == "TInter" {
      var ms = self.objMembers(n)
      if ms == nil { return "map" }
      var items = []
      for m in ms { items.push({m: m, multi: false}) }
      return self.shapeText(items)
    }
    if k == "TScoped" {
      var save = [self.typesInScope, self.typeMod]
      self.typesInScope = n.types
      if n.has("mod") { self.typeMod = n.mod }
      var t = self.typeText(n.node, multi)
      self.typesInScope = save[0]
      self.typeMod = save[1]
      return t
    }
    if k == "TZod" {  // another schema: the type that names it, if there is one
      var alias = self.zodAlias(n)
      if alias != nil { return alias }
      return self.typeText(self.zodNode(n), false)
    }
    if k == "TRef" {
      var name = n.name
      var zr = self.zodRef(n)
      if zr != nil { return self.typeText(zr, multi) }
      var a0 = len(n.args) > 0 ? self.typeText(n.args[0], false) : "any"
      if name == "Array" || name == "ReadonlyArray" { return a0 == "any" ? "list" : "list<" + a0 + ">" }
      if name == "Record" { var v = len(n.args) > 1 ? self.typeText(n.args[1], false) : "any" return v == "any" ? "map" : "map<str, " + v + ">" }
      if name == "Readonly" || name == "Required" || name == "NonNullable" { return a0 }
      if name == "Partial" || name == "Pick" || name == "Omit" { return "map" }
      if self.proj.classes.has(name) {
        if self.imports.has(name) { return self.imports[name] }
        var c = self.proj.classes[name]
        if c.module == self.mod.path { return c.binding != nil ? c.binding.name : futName(name) }
        return "any"
      }
      if self.typeImports.has(name) {
        var ti = self.typeImports[name]
        return self.moduleAlias(ti.path) + "." + self.typeName(ti.name, self.proj.modules[ti.path])
      }
      if self.mod.types.has(name) { return self.typeName(name, self.mod) }
      return "any"
    }
    return "any"
  }
  // ---- zod schemas as types: z.infer<typeof X> (z.output, z.input) is the type X checks for
  // The TS type node for z.infer<typeof X> (n), or nil if n isn't one or X isn't a schema we can read.
  fn zodOf(n: map): any {
    var zr = self.zodRef(n)
    return zr == nil ? nil : self.zodNode(zr)
  }
  // z.infer<typeof X> as {k: "TZod", name, mod, input}: the schema const it names; nil if it isn't one.
  fn zodRef(n: map): any {
    var name = n.name
    var dot = name.find(".")
    var last = dot >= 0 ? name.slice(dot + 1, name.len()) : name
    if !(last == "infer" || last == "output" || last == "input" || last == "TypeOf") || len(n.args) != 1 || n.args[0].k != "TQuery" { return nil }
    var q = n.args[0].name
    if q.has(".") { return nil }
    var found = self.schemaConst(q, self.typeMod, 0)
    if found == nil { return nil }
    return {k: "TZod", name: found.name, mod: found.mod, input: last == "input"}
  }
  // Where const name, as module path sees it, is declared: {name, mod, init}; nil if it isn't a const there.
  fn schemaConst(name: str, path: str, depth: num): any {
    if depth > 16 || !self.proj.modules.has(path) { return nil }
    var m = self.proj.modules[path]
    for st in m.tree.body {
      var s = st.k == "Export" ? st.d : st
      if s.k == "Var" { for d in s.decls { if d.target.k == "Ident" && d.target.name == name && d.init != nil { return {name: name, mod: path, init: d.init} } } }
      if s.k == "Import" {
        for sp in s.specs {
          if sp.local != name { continue }
          var p = resolveRel(self.proj, path, s.from)
          if p == nil { return nil }
          var o = origin(self.proj, self.proj.modules[p], sp.imported, 0)
          return o == nil ? nil : self.schemaConst(o.name, o.path, depth + 1)
        }
      }
    }
    return nil
  }
  // The TS type node a TZod {name, mod, input} stands for (cached on it).
  fn zodNode(z: map): map {
    if z.has("node") { return z.node }
    var c = self.schemaConst(z.name, z.mod, 0)
    z.node = {k: "TKey", v: "any", line: 0}  // (while reading: a schema that contains itself)
    if c != nil {
      var r = self.zodTs(c.init, c.mod, z.input)
      if r != nil { z.node = r.t }
    }
    return z.node
  }
  // The type alias that names schema z (type A = z.infer<typeof X>), as fut text here; nil if none.
  fn zodAlias(z: map): any {
    var c = self.zodConstIn(z.name, z.mod)
    if c != nil && self.zodInput(c) == z.input { return self.zodQual(z.mod) + futName(z.name) }
    if z.input || !self.proj.modules.has(z.mod) { return nil }
    var m = self.proj.modules[z.mod]
    for k in m.types.keys() {
      var t = m.types[k]
      if t.k == "TRef" && len(t.args) == 1 && t.args[0].k == "TQuery" && t.args[0].name == z.name && (strings.endsWith(t.name, "infer") || strings.endsWith(t.name, "output")) {
        if z.mod == self.mod.path { return self.typeName(k, m) }
        return self.moduleAlias(z.mod) + "." + self.typeName(k, m)
      }
    }
    return nil
  }
  // A zod schema expression (in module mod) as {t: a TS type node, opt: may it be left out}; nil if it isn't one.
  // input: the type it accepts (a default makes a field optional) rather than what it gives back.
  fn zodTs(e: map, mod: str, input: bool): any {
    var l = e.line ?? 0
    fn key(v: str): map { return {k: "TKey", v: v, line: l} }
    if e.k == "Paren" { return self.zodTs(e.e, mod, input) }
    if e.k == "Ident" {
      var c = self.schemaConst(e.name, mod, 0)
      if c == nil { return nil }
      var inner = self.zodTs(c.init, c.mod, input)  // (for its optionality; the type is the named one)
      return {t: {k: "TZod", name: c.name, mod: c.mod, input: input}, opt: inner != nil && inner.opt}
    }
    if e.k != "Call" || e.callee.k != "Member" { return nil }
    var name = e.callee.name
    var recv = e.callee.e
    var args = e.args
    if recv.k == "Ident" && recv.name == "z" {
      if name == "string" || name == "url" || name == "email" || name == "uuid" || name == "cuid" || name == "iso" || name == "datetime" { return {t: key("string"), opt: false} }
      if name == "number" || name == "int" { return {t: key("number"), opt: false} }
      if name == "boolean" { return {t: key("boolean"), opt: false} }
      if name == "any" || name == "unknown" || name == "custom" || name == "lazy" { return {t: key("any"), opt: true} }
      if name == "null" { return {t: key("null"), opt: false} }
      if name == "undefined" { return {t: key("undefined"), opt: true} }
      if name == "literal" && len(args) == 1 && (args[0].k == "Str" || args[0].k == "Num" || args[0].k == "Bool") { return {t: {k: "TLit", v: args[0].v, line: l}, opt: false} }
      if name == "enum" && len(args) >= 1 && args[0].k == "Arr" {
        var ts = []
        for x in args[0].items { if x == nil || x.k != "Str" { return nil } ts.push({k: "TLit", v: x.v, line: l}) }
        return {t: {k: "TUnion", types: ts, line: l}, opt: false}
      }
      if name == "array" && len(args) >= 1 {
        var el = self.zodTs(args[0], mod, input)
        return el == nil ? nil : {t: {k: "TArr", el: el.t, line: l}, opt: false}
      }
      if name == "record" && len(args) >= 1 {
        var v = self.zodTs(args[len(args) - 1], mod, input)
        return v == nil ? nil : {t: {k: "TRecord", value: v.t, line: l}, opt: false}
      }
      if (name == "union" || name == "discriminatedUnion") && len(args) >= 1 && args[len(args) - 1].k == "Arr" {
        var ts = []
        for x in args[len(args) - 1].items { var r = x == nil ? nil : self.zodTs(x, mod, input) if r == nil { return nil } ts.push(r.t) }
        return {t: {k: "TUnion", types: ts, line: l}, opt: false}
      }
      if name == "object" && len(args) >= 1 { return self.zodObject(args[0], mod, input, l) }
      if name == "tuple" { return {t: {k: "TTuple", els: [], line: l}, opt: false} }
      return nil
    }
    var base = self.zodTs(recv, mod, input)
    if base == nil { return nil }
    if name == "optional" { return {t: base.t, opt: true, optional: true} }
    if name == "nullable" { return {t: {k: "TUnion", types: [base.t, key("null")], line: l}, opt: base.opt} }
    if name == "nullish" { return {t: {k: "TUnion", types: [base.t, key("null")], line: l}, opt: true} }
    if name == "default" || name == "catch" || name == "prefault" { return {t: base.t, opt: input} }
    if name == "array" { return {t: {k: "TArr", el: base.t, line: l}, opt: false} }
    if name == "or" && len(args) == 1 { var o = self.zodTs(args[0], mod, input) return o == nil ? nil : {t: {k: "TUnion", types: [base.t, o.t], line: l}, opt: base.opt || o.opt} }
    if name == "transform" || name == "pipe" || name == "preprocess" { return {t: key("any"), opt: base.opt} }
    var members = base.t.k == "TObj" ? base.t.members : base.t.k == "TZod" ? self.zodMembers(base.t) : nil
    if (name == "extend" || name == "merge" || name == "safeExtend") && len(args) == 1 && members != nil {
      var more = args[0].k == "Obj" ? self.zodObject(args[0], mod, input, l) : self.zodTs(args[0], mod, input)
      var mm = more == nil ? nil : more.t.k == "TObj" ? more.t.members : more.t.k == "TZod" ? self.zodMembers(more.t) : nil
      if mm == nil { return nil }
      var out = []
      var names = {}
      for m in mm { names[m.name] = true }
      for m in members { if !names.has(m.name) { out.push(m) } }
      for m in mm { out.push(m) }
      return {t: {k: "TObj", members: out, line: l}, opt: false}
    }
    if (name == "omit" || name == "pick") && len(args) == 1 && args[0].k == "Obj" && members != nil {
      var ks = {}
      for pr in args[0].props { if pr.has("key") && pr.key != nil { ks[pr.key.v] = true } }
      var out = []
      for m in members { if ks.has(m.name) == (name == "pick") { out.push(m) } }
      return {t: {k: "TObj", members: out, line: l}, opt: false}
    }
    if (name == "partial" || name == "required") && len(args) == 0 && members != nil {
      var out = []
      for m in members { out.push({name: m.name, optional: name == "partial", type: m.type, line: m.line}) }
      return {t: {k: "TObj", members: out, line: l}, opt: false}
    }
    // checks and notes that don't change the type: min, max, int, regex, trim, describe, refine, ...
    return base
  }
  // z.object({...}) as a TObj: each field's schema, optional where it may be left out.
  fn zodObject(o: map, mod: str, input: bool, l: num): any {
    if o.k == "Ident" {  // z.object(Shape), Shape a const {field: schema, ...}
      var c = self.schemaConst(o.name, mod, 0)
      return c == nil ? nil : self.zodObject(c.init, c.mod, input, l)
    }
    if o.k != "Obj" { return nil }
    var members = []
    // a key given again (after a spread of another such object) keeps its place, as in a JS object
    fn put(m: map) {
      for i in 0..len(members) { if members[i].name == m.name { members[i] = m return } }
      members.push(m)
    }
    for pr in o.props {
      if pr.kind == "spread" {
        var more = self.zodObject(pr.value, mod, input, l)
        if more == nil { return nil }
        for m in more.t.members { put(m) }
        continue
      }
      if pr.kind != "init" || pr.key == nil || !(pr.key.k == "Name" || pr.key.k == "Str") { return nil }
      var r = self.zodTs(pr.value, mod, input)
      if r == nil { return nil }
      put({name: pr.key.v, optional: r.opt, type: r.t, line: pr.line})
    }
    return {t: {k: "TObj", members: members, line: l}, opt: false}
  }
  fn zodMembers(z: map): any {
    var n = self.zodNode(z)
    return n.k == "TObj" ? n.members : nil
  }
  // ---- convert mode: zod schemas as fut types and plain checks (zodgen.fut writes the checks)
  // Schema const c ({name, mod, init}) read as zodgen's data; nil if it isn't a schema zodgen reads (it then stays
  // on the zod shim).
  fn zodIR(c: map): any {
    if !self.convert { return nil }
    var key = c.mod + ":" + c.name
    var z = self.proj.zod
    if z.has(key) { return z[key] == false ? nil : z[key] }
    z[key] = false  // (while it's read: a schema that contains itself isn't read)
    var ir = zg.read(c.init, c.mod, self.zodCx())
    if ir != nil { z[key] = ir }
    return ir
  }
  fn zodCx(): map {
    return {resolve: fn(name: str, mod: str): any { return self.schemaConst(name, mod, 0) }, irOf: fn(c: map): any { return self.zodIR(c) }}
  }
  // The schema const name (as module path sees it) is, if zodgen reads it: {name, mod, init}; else nil.
  fn zodConst(name: str, path: str): any {
    if !self.convert { return nil }
    var c = self.schemaConst(name, path, 0)
    return c != nil && self.zodIR(c) != nil ? c : nil
  }
  // The same, for a schema declared in module path itself.
  fn zodConstIn(name: str, path: str): any {
    var c = self.zodConst(name, path)
    return c != nil && c.mod == path ? c : nil
  }
  // The schema identifier e names here (not a local of the same name); nil if none.
  fn zodConstHere(e: map): any {
    if e.k != "Ident" || (e.has("ref") && e.ref.depth > 0) { return nil }
    return self.zodConst(e.name, self.mod.path)
  }
  // Is schema c's type (the fut type named after it) what it accepts, rather than what it gives back? It is when the
  // module declares type X = z.input<typeof X>.
  fn zodInput(c: map): bool {
    var t = self.proj.modules[c.mod].types[c.name]
    return t != nil && t.k == "TRef" && strings.endsWith(t.name, "input") && len(t.args) == 1 && t.args[0].k == "TQuery" && t.args[0].name == c.name
  }
  // What names module path's things here: "" for this module, else its alias and a dot.
  fn zodQual(path: str): str { return path == self.mod.path ? "" : self.moduleAlias(path) + "." }
  // How schema c is used across the project: {parse, safeParse, json, value} (value: as a value, not one of those).
  fn zodUse(c: map): map {
    if self.proj.zodUses == nil {
      self.proj.zodUses = {}
      for path in self.proj.modules.keys() { self.zodScan(self.proj.modules[path].tree.body, path, 0) }
    }
    var u = self.proj.zodUses[c.mod + ":" + c.name]
    return u ?? {}
  }
  fn zodMark(e: map, path: str, what: str): bool {
    if e.k != "Ident" { return false }
    var c = self.zodConst(e.name, path)
    if c == nil { return false }
    var key = c.mod + ":" + c.name
    if !self.proj.zodUses.has(key) { self.proj.zodUses[key] = {} }
    self.proj.zodUses[key][what] = true
    return true
  }
  fn zodScan(n: any, path: str, depth: num) {
    if depth > 400 { return }
    var t = typeOf(n)
    if t == "list" { for x in n { self.zodScan(x, path, depth + 1) } return }
    if t != "map" { return }
    var k = n.k
    if k == "Var" {
      for d in n.decls {
        if d.init == nil { continue }
        // a schema's own expression, or an object of schemas: read as schemas, not uses
        if d.target.k == "Ident" {
          var c = self.zodConst(d.target.name, path)
          if c != nil && c.mod == path && c.init == d.init { continue }
          if d.init.k == "Obj" && zg.shapeOf(d.init, path, self.zodCx(), 0) != nil { continue }
        }
        self.zodScan(d.init, path, depth + 1)
      }
      return
    }
    if k == "Call" && n.callee.k == "Member" {
      var c = n.callee
      var m = c.name
      if (m == "parse" || m == "safeParse" || m == "parseAsync" || m == "safeParseAsync") && self.zodMark(c.e, path, m.has("safe") ? "safeParse" : "parse") { self.zodScan(n.args, path, depth + 1) return }
      if c.e.k == "Ident" && c.e.name == "z" && m == "toJSONSchema" && len(n.args) > 0 && self.zodMark(n.args[0], path, "json") { self.zodScan(n.args.slice(1, len(n.args)), path, depth + 1) return }
    }
    if k == "Ident" { self.zodMark(n, path, "value") return }
    for key in n.keys() {
      if key == "ref" || key == "binding" || key == "type" || key == "ret" || key == "params" || key == "param" || key == "typeArgs" { continue }
      var x = n[key]
      var tx = typeOf(x)
      if tx == "map" || tx == "list" { self.zodScan(x, path, depth + 1) }
    }
  }
  // A schema const's declaration: its type (X), the regexes and refine functions its checks use, and X as a value
  // (XSchema: its parse, safeParse and jsonSchema) if code uses it as one. "" for an object of schemas (z.object's
  // fields: nothing of its own); nil if it isn't a schema zodgen reads.
  fn zodDecl(name: str, init: map, pub: bool, line: num): any {
    var c = {name: name, mod: self.mod.path, init: init}
    var ir = self.zodIR(c)
    if ir == nil {
      if init.k == "Obj" && len(init.props) > 0 && zg.shapeOf(init, self.mod.path, self.zodCx(), 0) != nil {
        if !self.zodUse(c).has("value") { return "" }
        self.note(line, "zod: an object of schemas used as a value stays on the zod shim")
      }
      return nil
    }
    self.zodHere.push({c: c, ir: ir})
    var p = pub ? "pub " : ""
    var tnode = self.zodNode({k: "TZod", name: name, mod: self.mod.path, input: self.zodInput(c)})
    var multi = tnode.k == "TObj"
    if multi { for m in tnode.members { if m.line == nil || m.line < line { multi = false } } }
    var parts = [p + "type " + futName(name) + " = " + self.typeText(tnode, multi)]
    var ex = []
    zg.extras(ir, "", ex)
    for x in ex {
      if x.k == "regex" {
        var key = x.src + "/" + x.flags
        if self.zodPatterns.has(key) { continue }
        var builtin = x.src == zg.URL_SRC || x.src == zg.EMAIL_SRC || x.src == zg.BASE64_SRC
        var nm = self.zodName(builtin ? x.key + "Pattern" : lowerFirst(name) + capFirst(x.key) + "Pattern")
        self.zodPatterns[key] = nm
        self.stdUsed["regex"] = true
        parts.push("var " + nm + " = regex.compile(" + quote(x.src) + (x.flags == "" ? "" : ", " + quote(x.flags)) + ")")
      } else if !x.check.has("rule") {
        var nm = self.zodName(lowerFirst(name) + capFirst(x.key) + "Rule")
        x.check.rule = nm
        parts.push("fn " + nm + self.function(x.check.f, false))
      }
    }
    if self.zodUse(c).has("value") {
      var cap = capFirst(name)
      parts.push(p + "var " + futName(name) + "Schema = \{parse: parse" + cap + ", safeParse: safeParse" + cap + ", jsonSchema: jsonSchema" + cap + "\}")
    }
    return parts.join("; ")
  }
  // A name for something written for the schemas, unlike this module's own.
  fn zodName(base: str): str {
    var n = base
    var i = 2
    while self.zodTaken.has(n) || self.mod.values.has(n) || self.mod.types.has(n) { n = base + str(i) i += 1 }
    self.zodTaken[n] = true
    return n
  }
  // X.parse(v), X.safeParse(v) (X a schema), z.toJSONSchema(s, {io}), z.prettifyError(e): the plain fut for them;
  // nil if e isn't one.
  fn zodCall(e: map): any {
    var c = e.callee
    if c.k != "Member" || c.optional || self.hasSpread(e.args) { return nil }
    var o = c.e
    var m = c.name
    if (m == "parse" || m == "safeParse" || m == "parseAsync" || m == "safeParseAsync") && len(e.args) >= 1 {
      var zc = self.zodConstHere(o)
      if zc == nil { return nil }
      var safe = m.has("safe")
      self.note(e.line, safe ? "zod: the error's message is what prettifyError writes, not zod's JSON" : "zod: a failed parse throws \{name, message, issues\}; message is what prettifyError writes, not zod's JSON")
      return self.zodQual(zc.mod) + (safe ? "safeParse" : "parse") + capFirst(zc.name) + "(" + self.expr(e.args[0]) + ")"
    }
    if o.k != "Ident" || self.shimOf(o) != "zod" { return nil }
    if m == "prettifyError" && len(e.args) == 1 { return "zodPretty(" + self.zodParen(e.args[0]) + ".issues)" }
    if m == "toJSONSchema" && len(e.args) >= 1 {
      var io = "\"output\""
      if len(e.args) > 1 {
        var p = e.args[1]
        if p.k == "Obj" {
          for pr in p.props {
            if pr.kind == "init" && pr.key != nil && pr.key.v == "io" { io = pr.value.k == "Str" ? quote(pr.value.v) : "(" + self.expr(pr.value) + " ?? \"output\")" }
            else if pr.kind != "init" { io = "(" + self.expr(p) + ").io ?? \"output\"" }
          }
        } else { io = "(" + self.expr(p) + ").io ?? \"output\"" }
      }
      var zc = self.zodConstHere(e.args[0])
      if zc != nil { return self.zodQual(zc.mod) + "jsonSchema" + capFirst(zc.name) + "(" + io + ")" }
      return self.zodParen(e.args[0]) + ".jsonSchema(" + io + ")"
    }
    return nil
  }
  fn zodParen(e: map): str { var t = self.expr(e) return simpleText(t) ? t : "(" + t + ")" }
  // This module's schemas' functions, written after its own code: check<X>, and parse<X>, safeParse<X> and
  // jsonSchema<X> where they're used.
  fn zodTail(): str {
    if len(self.zodHere) == 0 { return "" }
    var reserved = {}
    for k in self.mod.values.keys() { reserved[k] = true }
    for k in self.zodTaken.keys() { reserved[k] = true }
    for k in self.imports.keys() { var a = self.imports[k] reserved[a.find(".") >= 0 ? a.slice(0, a.find(".")) : a] = true }
    var gcx = {
      checkFn: fn(n: map): str { return self.zodQual(n.mod) + "check" + capFirst(n.name) },
      pattern: fn(src: str, flags: str): str { return self.zodPatterns[src + "/" + flags] },
      rule: fn(ch: map): str { return ch.rule },
      std: fn(pkg: str) { self.stdUsed[pkg] = true }
    }
    var out = ["\n"]
    for h in self.zodHere {
      var name = h.c.name
      var cap = capFirst(name)
      var p = self.exported(name) ? "pub " : ""
      var use = self.zodUse(h.c)
      var tn = futName(name)
      var body = zg.Gen(gcx, reserved).body(h.ir)
      out.push("\n// " + name + "'s checks: v as the schema gives it back (defaults filled in, keys it doesn't name left out), what's\n// wrong with it pushed to ctx.issues. has: v is there at all; at: its path.\n")
      out.push(p + "fn check" + cap + "(v: any, has: bool, at: list, ctx: map): any \{\n" + body + "\n  return v\n\}\n")
      if use.has("parse") || use.has("value") {
        out.push("// v as " + name + " gives it back; throws \{name: \"ZodError\", message, issues\} where it doesn't fit.\n")
        out.push(p + "fn parse" + cap + "(v: any): " + tn + " \{\n  var ctx = \{issues: [], stops: 0, hard: 0\}\n  var out = check" + cap + "(v, v != nil, [], ctx)\n  if len(ctx.issues) > 0 \{ throw zodError(ctx.issues) \}\n  return out\n\}\n")
      }
      if use.has("safeParse") || use.has("value") {
        out.push("// \{success: true, data\}, or \{success: false, error: \{name: \"ZodError\", message, issues\}\}.\n")
        out.push(p + "fn safeParse" + cap + "(v: any): map \{\n  var ctx = \{issues: [], stops: 0, hard: 0\}\n  var out = check" + cap + "(v, v != nil, [], ctx)\n  if len(ctx.issues) > 0 \{ return \{success: false, error: zodError(ctx.issues)\} \}\n  return \{success: true, data: out\}\n\}\n")
      }
      if use.has("json") || use.has("value") {
        var jin = zg.literal(zg.jsonOf(h.ir, "input", true), "    ", 116)
        var jout = zg.literal(zg.jsonOf(h.ir, "output", true), "  ", 116)
        out.push("// " + name + "'s JSON Schema, as zod's toJSONSchema writes it. io \"input\": what it accepts (a field with a default may be\n// left out), \"output\": what it gives back.\n")
        if zg.literal(zg.jsonOf(h.ir, "input", true), "  ", 116) == jout { out.push(p + "fn jsonSchema" + cap + "(io: str): map \{\n  return " + jout + "\n\}\n") }
        else { out.push(p + "fn jsonSchema" + cap + "(io: str): map \{\n  if io == \"input\" \{\n    return " + jin + "\n  \}\n  return " + jout + "\n\}\n") }
      }
    }
    return out.join("")
  }
  // The functions of shims/zodchecks.fut that text calls (and they call), each once; "" if none.
  fn zodHelpersFor(text: str): str {
    if !text.has("zod") { return "" }
    var lib = self.zodLib()
    var want = {}
    var queue = [text]
    while len(queue) > 0 {
      var t = queue.pop()
      for name in lib.keys() { if !want.has(name) && t.has(name + "(") { want[name] = true queue.push(lib[name]) } }
    }
    var helpers = []
    for name in lib.keys() { if want.has(name) { helpers.push(lib[name]) } }
    if len(helpers) == 0 { return "" }
    return "\n// zod's issues and messages (from tools/ts/shims/zodchecks.fut)\n" + helpers.join("\n")
  }
  // shims/zodchecks.fut's functions: name -> its text (with the comment above it), in the file's order.
  fn zodLib(): map {
    if self.proj.zodHelpers != nil { return self.proj.zodHelpers }
    var lib = {}
    var text = readFile(shimDir() + "/zodchecks.fut")
    for chunk in text.split("\n\n") {
      var at = chunk.find("\nfn ")
      if at < 0 && strings.startsWith(chunk, "fn ") { at = -1 } else if at < 0 { continue }
      var rest = chunk.slice(at + 4, chunk.len())
      lib[rest.slice(0, rest.find("("))] = strings.endsWith(chunk, "\n") ? chunk : chunk + "\n"
    }
    self.proj.zodHelpers = lib
    return lib
  }
  fn unionParts(n: map, out: list) {
    for x in n.types { if x.k == "TUnion" { self.unionParts(x, out) } else { out.push(x) } }
  }
  // The alias the module at path is imported as here (an import is added for one imported for its types only).
  fn moduleAlias(path: str): str {
    if self.modAlias.has(path) { return self.modAlias[path] }
    var rel = relPath(self.mod.path, path)
    var a = self.alias(rel)
    self.importLines.push("import " + quote(rel + ".fut") + " as " + a)
    self.modAlias[path] = a
    self.needed[path] = a
    return a
  }

  // ---- the module
  fn module(tree: map): str {
    var top = Scope(nil, 0, true)
    Resolver(top).statements(tree.body)
    // the names the module's own variables have (in any function): an import's alias mustn't be one
    var names = self.localNames
    walk(tree.body, fn(x) { if x.k == "Ident" && (x.has("ref") || x.has("binding")) { names[futName(x.name)] = true } })
    self.typesInScope = self.mod.types
    var head = ["import \"std/js\""]
    for st in tree.body {
      if st.k == "Import" { var t = self.importDecl(st) if t != nil { head.push(t) } }
      if st.k == "ExportNamed" && st.from != nil { var t = self.reexport(st) if t != nil { head.push(t) } }
    }
    var entry = self.entryLine()
    if entry != nil { head.push(entry) }
    self.w(head.join("; "))
    var headAt = len(self.out) - 1
    self.fresh = false
    for st in tree.body { self.stmt(st) }
    for l in self.dynImports { head.push(l) }
    if len(self.dynImports) > 0 { self.out[headAt] = head.join("; ") }
    if self.convert {
      // the zod schemas' checks, and the helpers they (or z.prettifyError's rewrite) call; zod's import only if
      // something still uses it
      var checks = self.zodTail()
      if checks != "" { self.out.push(checks) }
      var helpers = self.zodHelpersFor(self.out.slice(headAt + 1, len(self.out)).join(""))
      if helpers != "" { self.out.push(helpers) }
      if self.shimAliases.has("zod") {
        var za = self.shimAliases["zod"]
        if !self.out.slice(headAt + 1, len(self.out)).join("").has(za + ".") {
          var kept = []
          for h in head { if !(h.has("_shims/zod.fut") && strings.endsWith(h, " as " + za)) { kept.push(h) } }
          head = kept
        }
      }
      // the imports added for types; std/js only if something uses it; main() only if the event loop has work
      for p in self.stdUsed.keys() { head.push("import \"std/" + p + "\"") }
      for path in self.needed.keys() { head.push("import " + quote(relPath(self.mod.path, path) + ".fut") + " as " + self.needed[path]) }
      var body = self.out.slice(headAt + 1, len(self.out)).join("")
      if !body.has("js.") { head = head.slice(1, len(head)) }
      self.out[headAt] = head.join("; ")
      if body.has("js.process") { self.out.push(self.mainFn()) }
      else if body.has("js.async(") || body.has("js.Promise") || body.has("js.setTimeout") || body.has("js.setInterval") || body.has("js.fetch_") || body.has("js.queueMicrotask") {
        self.out.push("\nfn main() \{ js.runEvents() \}\n")
      }
      return self.out.join("")
    }
    self.out.push(self.mainFn())
    return self.out.join("")
  }
  // fut runs the entry file's main() after its top level: the event loop then, as Node's, and the end with
  // process.exitCode (process.argv[1] is this file)
  fn mainFn(): str { return "\nfn main() \{ js.main() \}\n" }
  // An entry module (nothing translated imports it) says first that it's the program: process.argv[1]
  fn entryLine(): any {
    if self.proj.outDir == nil || self.proj.importedMods.has(self.mod.path) { return nil }
    return "js.entry(" + quote(self.proj.outDir + "/" + self.mod.path + ".fut") + ")"
  }
  fn modulePath(from: str, line: num): any {
    if shims.has(from) {
      self.proj.shims[from] = true
      return {fut: true, rel: relPath(self.mod.path, "_shims/" + shimFile(from)), shim: from}
    }
    var p = from
    if !(from.slice(0, 2) == "./" || from.slice(0, 3) == "../") {
      // a package whose TypeScript source is translated with the project (ts.fut found it under node_modules)
      var key = self.mod.path + "|" + from
      if !self.proj.packages.has(key) { self.fail(line, "no shim for the package \"{from}\", and its TypeScript source wasn't found under node_modules", "ts-import") }
      var target = self.proj.packages[key]
      return {fut: false, rel: relPath(self.mod.path, target), path: target}
    }
    for ext in [".ts", ".tsx", ".js", ".mjs"] { if strings.endsWith(p, ext) { p = p.slice(0, p.len() - ext.len()) } }
    if strings.endsWith(p, ".fut") { return {fut: true, rel: p} }
    // resolve against this module's directory
    var dir = self.mod.path.split("/")
    dir.pop()
    for part in p.split("/") {
      if part == "." || part == "" { continue }
      if part == ".." { if len(dir) > 0 { dir.pop() } } else { dir.push(part) }
    }
    var path = dir.join("/")
    if !self.proj.modules.has(path) && self.proj.modules.has(path + "/index") { path = path + "/index" p = p + "/index" }
    if !self.proj.modules.has(path) { self.fail(line, "no module {from} among the files translated", "ts-import") }
    return {fut: false, rel: p, path: path}
  }
  fn alias(rel: str): str {
    var parts = rel.split("/")
    var base = futName(parts[len(parts) - 1])
    var name = strings.replace(strings.replace(base, "-", "_"), ".", "_")
    var used = {}
    for k in self.imports.keys() { used[self.imports[k]] = true }
    var a = name
    var n = 2
    while self.aliasUsed(a) || self.mod.values.has(a) || self.mod.types.has(a) || self.localNames.has(a) { a = name + str(n) n += 1 }
    return a
  }
  fn aliasUsed(a: str): bool {
    for l in self.importLines { if strings.endsWith(l, " as " + a) { return true } }
    return false
  }
  fn importDecl(st: map): any {
    if st.typeOnly { self.importTypes(st, true) return nil }
    if st.def == nil && st.ns == nil && len(st.specs) > 0 {
      var types = true
      for sp in st.specs { if !sp.typeOnly { types = false } }
      if types { self.importTypes(st, true) return nil }
    }
    self.importTypes(st, false)
    var m = self.modulePath(st.from, st.line)
    var a = self.alias(m.rel)
    var line = "import " + quote(m.rel + ".fut") + " as " + a
    self.importLines.push(line)
    if !m.fut && m.has("path") { self.modAlias[m.path] = a }
    if st.ns != nil { self.imports[st.ns] = a }
    if st.def != nil && m.has("shim") { self.imports[st.def] = shims[m.shim].has("default") ? a + "." + shims[m.shim].default : a }
    else if st.def != nil {
      if m.fut { self.fail(st.line, "a fut module has no default export", "ts-import") }
      var target = self.proj.modules[m.path]
      if target.defaultName == nil { self.fail(st.line, "{st.from} has no default export", "ts-import") }
      self.imports[st.def] = a + "." + futName(target.defaultName)
    }
    var lines = [line]
    if m.has("shim") { self.shimAliases[m.shim] = a }
    for sp in st.specs {
      if sp.typeOnly { continue }
      var name = sp.imported
      var via = a
      if m.has("shim") && listHas(shims[m.shim].names, name) { self.imports[sp.local] = a continue }
      if !m.fut {
        var target = self.proj.modules[m.path]
        if target.types.has(name) && !target.exports.has(name) { continue }
        if target.types.has(name) && !target.values.has(name) { self.typesInScope[sp.local] = target.types[name] continue }
        var o = origin(self.proj, target, name, 0)
        if o == nil { self.fail(sp.line, "{st.from} doesn't export {name}", "ts-import") }
        var om = self.proj.modules[o.path]
        if om.types.has(o.name) { self.typesInScope[sp.local] = om.types[o.name] if !om.values.has(o.name) { continue } }
        name = o.name
        if o.path != m.path {
          // re-exported: import it from where it's declared
          var key = "@" + o.path
          if !self.imports.has(key) {
            var rel = relPath(self.mod.path, o.path)
            var a2 = self.alias(rel)
            var l2 = "import " + quote(rel + ".fut") + " as " + a2
            self.importLines.push(l2)
            lines.push(l2)
            self.imports[key] = a2
          }
          via = self.imports[key]
        }
      }
      self.imports[sp.local] = via + "." + futName(name)
    }
    return lines.join("; ")
  }
  // The types an import names (all of them, or only the specs marked type), in scope here: so a parameter typed with
  // an imported interface gives its fields' types.
  fn importTypes(st: map, all: bool) {
    var p = resolveRel(self.proj, self.mod.path, st.from)
    if p == nil { return }  // (a package, a fut module, or a file not translated: its types stay unknown)
    var target = self.proj.modules[p]
    for sp in st.specs {
      if !all && !sp.typeOnly { continue }
      var o = origin(self.proj, target, sp.imported, 0)
      var om = o == nil ? target : self.proj.modules[o.path]
      var name = o == nil ? sp.imported : o.name
      if om.types.has(name) {
        self.typesInScope[sp.local] = {k: "TScoped", node: om.types[name], types: om.types, mod: om.path}
        self.typeImports[sp.local] = {path: om.path, name: name}
      }
    }
  }
  // export {...} from: nothing here; importers import those names from where they're declared (see origin).
  fn reexport(st: map): any { return nil }

  // ---- statements
  fn stmt(s: any) {
    if s == nil { return }
    var k = s.k
    if self.convert && (k == "Interface" || k == "TypeAlias") { self.decl(s, false) return }
    if k == "Import" || k == "Interface" || k == "TypeAlias" || k == "Declare" || k == "Empty" || k == "Overload" { return }
    if k == "ExportNamed" || k == "ExportAll" {
      if k == "ExportAll" { if s.ns != nil { self.fail(s.line, "export * as {s.ns} isn't supported yet", "ts-export") } return }
      if s.from != nil { return }
      self.exportNamed(s)
      return
    }
    if k == "Export" { self.decl(s.d, true) return }
    if k == "ExportDefault" { self.exportDefault(s) return }
    self.decl(s, false)
  }
  fn exportNamed(s: map) {
    // export { a, b as c }: the names are made pub where they're declared (the module's top level)
    for sp in s.specs {
      if sp.local != sp.exported && sp.exported != "default" { self.fail(sp.line, "export {sp.local} as {sp.exported}: renaming an export isn't supported", "ts-export") }
    }
  }
  fn exported(name: str): bool { return self.mod.exports.has(name) && self.mod.exports[name] == name }
  fn exportDefault(s: map) {
    var d = s.d
    if d.k == "FnDecl" || d.k == "ClassDecl" { self.decl(d, true) return }
    if d.k == "Ident" { return }
    self.at(s.line)
    self.w("pub var default_ = " + self.expr(d))
  }
  fn decl(s: map, pub: bool) {
    var k = s.k
    if self.convert && (k == "Interface" || k == "TypeAlias") { self.typeDecl(s, pub || self.exported(s.name)) return }
    if k == "Interface" || k == "TypeAlias" || k == "Declare" { return }
    self.at(s.line)
    if k == "FnDecl" {
      var isPub = pub || self.exported(s.name) || self.mod.defaultName == s.name
      self.w((isPub ? "pub " : "") + "fn " + s.binding.name + self.function(s, false))
      return
    }
    if k == "ClassDecl" { self.classDecl(s, pub || self.exported(s.name) || self.mod.defaultName == s.name) return }
    if k == "Enum" { self.enumDecl(s, pub || self.exported(s.name)) return }
    if k == "Var" { self.varDecl(s, pub) return }
    self.statement(s)
  }
  // Emits a statement by f; an assignment inside its expressions (x ??= v as a value, say) is a statement put
  // before it (self.pre), its value then read from its target.
  fn hoisting(f: fn) {
    var save = self.pre
    self.pre = []
    var at = len(self.out)
    f()
    var pre = self.pre
    self.pre = save
    if len(pre) > 0 && at < len(self.out) {
      // (a brk at the front stays first, so the line breaks keep their places)
      var first = self.out[at]
      var lead = ""
      while first.len() > 0 && first[0] == "\n" { lead = lead + "\n" first = first.slice(1, first.len()) }
      self.out[at] = lead + pre.join("; ") + "; " + first
    }
  }
  fn statement(s: map) {
    var k = s.k
    if k == "Expr" {
      var em = self
      self.hoisting(fn() { em.exprStmt(s.e) })
      if s.has("after") { self.w("; " + s.after.join("; ")) }
      return
    }
    if k == "Var" { var em = self self.hoisting(fn() { em.varDecl(s, false) }) return }
    if k == "Return" && s.e != nil && self.pre == nil {
      var em = self
      self.hoisting(fn() { em.statement(s) })
      return
    }
    if k == "Return" {
      var info = self.fnInfo
      if info == nil { self.fail(s.line, "return outside a function", "ts-syntax") }
      // return (a, b): a, then return b
      var re = s.e
      while re != nil && re.k == "Paren" { re = re.e }
      // return x++: the update, then the value from before it (++x: after)
      if re != nil && re.k == "Update" {
        var target = self.expr(re.e)
        if re.prefix { self.exprStmt(re) self.w("; ") self.statement({k: "Return", e: {k: "Raw", text: target, type: NUM}, line: s.line}) return }
        var tmp = self.temp()
        self.w("var " + tmp + " = " + target + "; ")
        self.exprStmt(re)
        self.w("; ")
        self.statement({k: "Return", e: {k: "Raw", text: tmp, type: NUM}, line: s.line})
        return
      }
      if re != nil && re.k == "Seq" {
        var n = len(re.items)
        for i in 0..n - 1 { self.exprStmt(re.items[i]) self.w("; ") }
        self.statement({k: "Return", e: re.items[n - 1], line: s.line})
        return
      }
      if info.has("finally") && info.finally {
        self.w(s.e == nil ? "_ret = [nil]; break _fin" : "_ret = [" + self.expr(s.e) + "]; break _fin")
        return
      }
      self.w(s.e == nil ? "return" : "return " + self.expr(s.e))
      return
    }
    if k == "If" {
      var lc = hasAssign(s.test) ? self.lowerCond(s.test) : {pre: "", c: self.cond(s.test)}
      self.w(lc.pre + "if " + lc.c + " ")
      self.body(s.then)
      if s.else != nil {
        self.w(" else ")
        if s.else.k == "If" && hasAssign(s.else.test) { self.w("\{ ") self.statement(s.else) self.w(" \}") }
        else if s.else.k == "If" { self.statement(s.else) } else { self.body(s.else) }
      }
      return
    }
    if k == "Block" { self.w("if true ") self.body(s) return }
    if k == "While" { self.loop(s, nil) return }
    if k == "DoWhile" { self.loop(s, nil) return }
    if k == "For" { self.loop(s, nil) return }
    if k == "ForOf" || k == "ForIn" { self.loop(s, nil) return }
    if k == "Labeled" {
      var b = s.body
      if b.k == "While" || b.k == "DoWhile" || b.k == "For" || b.k == "ForOf" || b.k == "ForIn" { self.loop(b, s.label) return }
      // a labeled block: a loop that runs once
      var name = futName(s.label)
      self.labels.push({label: s.label, kind: "block", fut: name})
      self.w(name + ": for _ in 0..1 ")
      self.body(b)
      self.labels.pop()
      return
    }
    if k == "Break" || k == "Continue" { self.jump(s) return }
    if k == "Throw" { self.w("throw js.thrown(" + self.expr(s.e) + ")") return }
    if k == "Try" { self.tryStmt(s) return }
    if k == "Switch" { self.switchStmt(s) return }
    if k == "FnDecl" { self.w("fn " + s.binding.name + self.function(s, false)) return }
    if k == "ClassDecl" { self.fail(s.line, "a class inside a function isn't supported (move it to the top level)", "ts-class") }
    if k == "Enum" { self.fail(s.line, "an enum inside a function isn't supported", "ts-enum") }
    self.fail(s.line, "this statement isn't supported: " + k, "ts-unsupported")
  }
  // Statements each on its line; a nested function declaration used above it goes first (JS hoists them).
  fn statements(body: list) {
    var early = []
    for i in 0..len(body) {
      var st = body[i]
      if st.k == "FnDecl" && usedBefore(body, i, st.name) { early.push(st) st.early = true }
    }
    for st in early { self.at(nil) self.statement(st) }
    // let/const a closure uses before they're declared: their boxes first
    for st in body {
      if st.k == "Var" && st.kind != "var" {
        var names = []
        for d in st.decls { earlyNames(d.target, names) }
        for n in names { self.at(nil) self.w("var " + n + " = [nil]") }
      }
    }
    for x in body {
      if x.has("early") { continue }
      self.at(x.line)
      self.statement(x)
    }
  }
  // A block's statements in { }, each on its line; a single statement too.
  fn body(s: map) {
    self.w("\{")
    if s.k == "Block" {
      self.statements(s.body)
      self.close(s.end)
    } else {
      self.at(s.line)
      self.statement(s)
      self.w(" \}")
    }
  }
  fn close(end: any) {
    if end != nil && self.cur < end { self.at(end) self.w("\}") }
    else { self.w(self.fresh ? "\}" : " \}") }
  }
  fn jump(s: map) {
    var brk = s.k == "Break"
    // the target: the labeled one, or the innermost loop (or switch, for break)
    var i = len(self.labels) - 1
    while i >= 0 {
      var l = self.labels[i]
      if s.label != nil ? l.label == s.label : (l.kind == "loop" || (brk && l.kind == "switch")) { break }
      i -= 1
    }
    if i < 0 { self.fail(s.line, "{brk ? "break" : "continue"} outside a loop", "ts-syntax") }
    var t = self.labels[i]
    var inner = i == len(self.labels) - 1
    if self.fnInfo != nil && self.fnInfo.has("finally") && self.fnInfo.finally && self.fnInfo.finDepth > i {
      self.fail(s.line, "break or continue out of a try with finally isn't supported yet", "ts-finally")
    }
    if brk {
      if t.kind == "switch" && t.fut == nil { self.w("") return }  // a switch's last break: the if chain ends anyway
      self.w(inner && t.kind == "loop" ? "break" : "break " + t.fut)
      t.used = true
      return
    }
    if t.cont != nil { self.w("break " + t.cont) t.contUsed = true return }
    self.w(inner ? "continue" : "continue " + t.fut)
    t.used = true
  }

  // ---- loops
  // A loop whose continue must run an update first (for's, do-while's test) puts its body in a one-pass inner
  // loop, `continue` becoming a break out of it.
  fn needsInner(body: map, label: any): bool { return continues(body, label, 0) }
  fn loop(s: map, label: any) {
    var name = label != nil ? futName(label) : "_l" + str(self.tmp + 1)
    if label == nil { self.tmp += 1 }
    var entry = {label: label, kind: "loop", fut: name, cont: nil, used: false}
    var startFresh = self.fresh
    var text = self.capture(fn() { self.loopBody(s, entry) })
    var head = entry.used ? name + ": " : ""
    var at = text.find("@LABEL@")
    self.w(text.slice(0, at) + head + text.slice(at + 7, text.len()))
  }
  fn loopBody(s: map, entry: map) {
    var label = entry.label
    var name = entry.fut
    var k = s.k
    if k == "While" && hasAssign(s.test) {
      // while ((m = re.exec(s))) {...}: the assignments, then the test, at the top of each turn
      var lc = self.lowerCond(s.test)
      self.w("@LABEL@while true \{ " + lc.pre + "if !" + wrap(lc.c) + " \{ break \} ")
      self.fresh = true
      self.labels.push(entry)
      self.inner(s.body, entry)
      self.labels.pop()
      return
    }
    if k == "While" {
      self.w("@LABEL@while " + self.cond(s.test) + " ")
      self.labels.push(entry)
      self.body(s.body)
      self.labels.pop()
      return
    }
    if k == "ForOf" || k == "ForIn" {
      var src = k == "ForOf" ? (s.await ? "js.awaitEach(" + self.expr(s.right) + ")" : self.iterable(s.right)) : "js.keys(" + self.expr(s.right) + ")"
      if s.await { self.note(s.line, "for await: every value is awaited before the loop's first pass") }
      var target = s.left.k == "Var" ? s.left.decls[0].target : s.left.e
      var rt = self.ty(s.right)
      if target.k == "Ident" && target.has("binding") {
        if k == "ForIn" { target.binding.type = STR }
        else if rt.t == "list" && rt.has("el") && !rt.has("opt") { target.binding.type = rt.el }
        else if rt.t == "str" { target.binding.type = STR }
      }
      var simple = target.k == "Ident" && (s.left.k == "Var" ? !target.binding.boxed() : false)
      var v = simple ? target.binding.name : self.temp()
      self.w("@LABEL@for " + v + " in " + src + " ")
      self.labels.push(entry)
      self.w("\{")
      if !simple {
        if s.left.k == "Var" { self.w(" " + self.bindPattern(target, v, true) + ";") }
        else { self.w(" " + self.assignPattern(target, v) + ";") }
        self.fresh = false
      }
      self.inner(s.body, entry)
      self.labels.pop()
      return
    }
    if k == "DoWhile" {
      self.w("@LABEL@while true ")
      self.labels.push(entry)
      self.w("\{")
      var inner = self.needsInner(s.body, label)
      if inner { entry.cont = name + "_c" self.w(" " + entry.cont + ": for _ in 0..1 \{") }
      self.blockItems(s.body)
      if inner { self.w(" \}") }
      self.w(" if !(" + self.cond(s.test) + ") \{ break \}")
      self.close(nil)
      self.labels.pop()
      return
    }
    // for (init; test; update)
    var range = self.rangeFor(s)
    if range != nil {
      self.w("@LABEL@for " + range + " ")
      self.labels.push(entry)
      self.body(s.body)
      self.labels.pop()
      return
    }
    self.w("if true \{ ")
    if s.init != nil {
      if s.init.k == "Var" { self.varDecl(s.init, false) } else { self.exprStmt(s.init.e) }
      self.w("; ")
    }
    self.fresh = true
    self.w("@LABEL@while " + (s.test == nil ? "true" : self.cond(s.test)) + " \{")
    self.labels.push(entry)
    var inner = s.update != nil && self.needsInner(s.body, label)
    if inner { entry.cont = name + "_c" self.w(" " + entry.cont + ": for _ in 0..1 \{") }
    self.blockItems(s.body)
    if inner { self.w(" \}") }
    if s.update != nil {
      self.at(nil)
      self.exprStmt(s.update)
    }
    self.w(" \} \}")
    self.labels.pop()
  }
  // for (let i = a; i < b; i++) with i and b unchanged in the body: for i in a..b
  fn rangeFor(s: map): any {
    if s.init == nil || s.init.k != "Var" || len(s.init.decls) != 1 || s.test == nil || s.update == nil { return nil }
    var d = s.init.decls[0]
    if d.target.k != "Ident" || d.init == nil || d.target.binding.captured { return nil }
    var name = d.target.name
    var t = s.test
    if t.k != "Bin" || (t.op != "<" && t.op != "<=") || t.a.k != "Ident" || t.a.name != name { return nil }
    var u = s.update
    var step = (u.k == "Update" && u.op == "++" && u.e.k == "Ident" && u.e.name == name) ||
      (u.k == "Assign" && u.op == "+=" && u.target.k == "Ident" && u.target.name == name && u.e.k == "Num" && u.e.v == 1)
    if !step { return nil }
    if assigns(s.body, name) { return nil }
    if !self.isInt(d.init) { return nil }
    var bound = t.b
    var fixed = bound.k == "Num" || (bound.k == "Ident" && !assigns(s.body, bound.name) && bound.has("ref") && bound.ref.kind != "var" && !bound.ref.captured) ||
      (bound.k == "Member" && bound.name == "length" && bound.e.k == "Ident" && !mutates(s.body, bound.e.name) && self.isListOrStr(bound.e))
    if !fixed { return nil }
    if bound.k != "Member" && !self.isInt(bound) { return nil }
    d.target.binding.type = {t: "num", int: true}
    if bound.k == "Member" && d.init.k == "Num" && d.init.v >= 0 { d.target.binding.over = bound.e.name }
    var hi = self.expr(bound)
    if t.op == "<=" { hi = "(" + hi + ") + 1" }
    return d.target.binding.name + " in " + self.expr(d.init) + ".." + hi
  }
  fn isInt(e: map): bool {
    if e.k == "Num" { return e.v == int(e.v) }
    if e.k == "Member" && e.name == "length" { return true }
    if e.k == "Ident" && e.has("ref") && e.ref.type != nil && e.ref.type.has("int") { return true }
    return false
  }
  fn isListOrStr(e: map): bool { var t = self.ty(e) return (t.t == "list" || t.t == "str") && !t.has("opt") }
  fn blockItems(s: map) {
    if s.k == "Block" {
      self.statements(s.body)
      if s.end != nil && self.cur < s.end { self.at(s.end) }
    } else { self.at(s.line) self.statement(s) }
  }
  fn inner(b: map, entry: map) {
    self.blockItems(b)
    self.close(b.has("end") ? b.end : nil)
  }
  fn iterable(e: map): str {
    var t = self.ty(e)
    if t.t == "list" && !t.has("opt") { return self.expr(e) }
    if self.convert {  // (for x in a map gives its keys; JS's for-of over a Map gives [key, value] pairs)
      if t.t == "inst" && (t.name == "Map" || t.name == "Set") { return "js.iter(" + self.expr(e) + ")" }
      if t.t == "str" { self.note(e.line, "for c in a str: fut goes byte by byte (JS: character by character)") }
      return self.expr(e)
    }
    return "js.iter(" + self.expr(e) + ")"
  }

  // ---- try, switch
  fn tryStmt(s: map) {
    if s.fin == nil {
      self.w("try ")
      self.body(s.body)
      self.catchPart(s)
      return
    }
    // try { body } catch { h } finally { f }: the body (and catch) in a one-pass loop; a return inside records
    // its value and breaks out; then f; then the error (if any) is thrown again, or the value returned.
    if self.fnInfo != nil && self.fnInfo.has("finally") && self.fnInfo.finally { self.fail(s.line, "a try with finally inside another one isn't supported yet", "ts-finally") }
    var saveInfo = self.fnInfo
    var info = {}
    if saveInfo != nil { for k in saveInfo.keys() { info[k] = saveInfo[k] } }
    info.finally = true
    info.finDepth = len(self.labels)
    var inFn = saveInfo != nil
    self.fnInfo = info
    self.w("if true \{ var _err = nil; " + (inFn ? "var _ret = nil; " : "") + "_fin: for _ in 0..1 \{ try ")
    self.body(s.body)
    if s.handler != nil {
      self.w(" catch _e \{ try ")
      self.w("\{ ")
      self.fresh = true
      self.catchBody(s, "_e")
      self.w(" \} catch _e2 \{ _err = [_e2] \} \}")
    } else {
      self.w(" catch _e \{ _err = [_e] \}")
    }
    self.w(" \}")
    self.fnInfo = saveInfo
    self.fresh = false
    self.at(s.fin.line)
    self.w("if true ")
    self.body(s.fin)
    self.w("; if _err != nil \{ throw _err[0] \}" + (inFn ? "; if _ret != nil \{ return _ret[0] \}" : "") + " \}")
  }
  fn catchPart(s: map) {
    var v = "_e"
    self.w(" catch " + v + " ")
    self.w("\{")
    self.fresh = true
    self.catchBody(s, v)
    self.close(s.handler.end)
  }
  fn catchBody(s: map, v: str) {
    if s.param != nil {
      if s.param.k == "Ident" {
        var b = s.param.binding
        self.w(" var " + b.name + " = " + (b.boxed() ? "[js.caught(" + v + ")]" : "js.caught(" + v + ")") + ";")
      } else { self.w(" " + self.bindPattern(s.param, "js.caught(" + v + ")", true) + ";") }
      self.fresh = false
    }
    self.statements(s.handler.body)
  }
  fn switchStmt(s: map) {
    // a chain of ifs over the value, in a one-pass loop when a break is nested inside a case
    var name = "_s" + str(self.tmp + 1)
    self.tmp += 1
    var v = self.temp()
    var nested = false
    for c in s.cases {
      var body = c.body
      var n = len(body)
      for i in 0..n {
        var last = i == n - 1 && body[i].k == "Break" && body[i].label == nil
        if !last && breaks(body[i], 0) { nested = true }
      }
    }
    // fallthrough: a case with statements that doesn't end in break/return/throw/continue, before another case
    for i in 0..len(s.cases) - 1 {
      var b = s.cases[i].body
      if len(b) > 0 && !ends(b[len(b) - 1]) { self.fail(s.cases[i].line, "a case that falls through into the next isn't supported", "ts-switch") }
    }
    var entry = {label: nil, kind: "switch", fut: nested ? name : nil}
    self.w("if true \{ var " + v + " = " + self.expr(s.disc) + "; ")
    if nested { self.w(name + ": for _ in 0..1 \{ ") }
    self.labels.push(entry)
    var first = true
    var pending = []
    var deflt = nil
    var groups = []
    for c in s.cases {
      if c.test == nil { pending.push(nil) } else { pending.push(c.test) }
      if len(c.body) == 0 { continue }
      groups.push({tests: pending, body: c.body, line: c.line})
      pending = []
    }
    var elseGroup = nil
    var conds = []
    for g in groups {
      var isDefault = false
      for t in g.tests { if t == nil { isDefault = true } }
      if isDefault { elseGroup = g continue }
      conds.push(g)
    }
    var i = 0
    for g in conds {
      var tests = []
      for t in g.tests { tests.push(v + " == " + wrap(self.expr(t))) }
      self.at(g.line)
      self.w((i == 0 ? "if " : "else if ") + tests.join(" || ") + " \{")
      self.caseBody(g.body)
      self.w(" \} ")
      i += 1
    }
    if elseGroup != nil {
      self.at(elseGroup.line)
      self.w(i == 0 ? "if true \{" : "else \{")
      self.caseBody(elseGroup.body)
      self.w(" \}")
    }
    self.labels.pop()
    self.at(s.end)
    self.w(nested ? "\} \}" : "\}")
  }
  fn caseBody(body: list) {
    self.fresh = true
    var n = len(body)
    for i in 0..n {
      var x = body[i]
      if i == n - 1 && x.k == "Break" && x.label == nil { continue }
      self.at(x.line)
      self.statement(x)
    }
  }

  // ---- declarations
  fn varDecl(s: map, pub: bool) {
    var parts = []
    for d in s.decls {
      var t = d.target
      if t.k == "Ident" {
        var b = t.binding
        var isPub = (pub || self.exported(t.name)) && b.depth == 0
        if self.convert && b.depth == 0 && s.kind == "const" && d.init != nil {
          var zt = self.zodDecl(t.name, d.init, isPub, s.line)
          if zt != nil { if zt != "" { parts.push(zt) } continue }
        }
        b.type = d.type != nil ? self.tsType(d.type) : d.init != nil ? self.ty(d.init) : ANY
        if d.type == nil && d.init != nil && d.init.k == "Num" && d.init.v == int(d.init.v) && !b.assigned { b.type = {t: "num", int: true} }
        if s.kind == "const" && d.init != nil && d.init.k == "Fn" { b.fnLit = d.init }
        var init = d.init == nil ? "nil" : self.expr(d.init)
        if b.early || (b.boxed() && s.kind == "var" && b.depth > 0 && b.hoisted) { parts.push(b.name + "[0] = " + init) continue }
        if b.boxed() { init = "[" + init + "]" }
        if s.kind == "var" && b.depth > 0 && b.hoisted { parts.push(b.name + " = " + init) }
        else { parts.push((isPub ? "pub " : "") + "var " + b.name + " = " + init) }
      } else {
        if d.init == nil { self.fail(d.line, "a destructuring declaration needs a value", "ts-syntax") }
        parts.push(self.bindPattern(t, self.expr(d.init), s.kind != "var"))
      }
    }
    self.w(parts.join("; "))
  }
  // var declarations for a pattern's names, from the value text v (evaluated once).
  fn bindPattern(p: map, v: str, declare: bool): str {
    var parts = []
    var src = v
    if p.k != "Ident" && !simpleText(v) {
      src = self.temp()
      parts.push("var " + src + " = " + v)
    }
    self.patternParts(p, src, parts, declare)
    return parts.join("; ")
  }
  fn patternParts(p: map, v: str, parts: list, declare: bool) {
    if p.k == "Ident" {
      var b = p.binding
      if b.early { parts.push(b.name + "[0] = " + v) return }
      var val = b.boxed() ? "[" + v + "]" : v
      parts.push((declare ? "var " : "") + b.name + " = " + val)
      return
    }
    if p.k == "Default" {
      var t = self.temp()
      parts.push("var " + t + " = " + v)
      parts.push("if " + t + " == nil \{ " + t + " = " + self.expr(p.e) + " \}")
      self.patternParts(p.target, t, parts, declare)
      return
    }
    if p.k == "ArrPat" {
      for i in 0..len(p.items) {
        var x = p.items[i]
        if x == nil { continue }
        if x.k == "Rest" { self.patternParts(x.target, "js.slice(" + v + ", " + str(i) + ")", parts, declare) continue }
        self.patternParts(x, "js.at(" + v + ", " + str(i) + ")", parts, declare)
      }
      return
    }
    if p.k == "ObjPat" {
      var keys = []
      for pr in p.props {
        var key = pr.key
        var acc = key.k == "Computed" ? v + "[" + self.expr(key.e) + "]" : self.member(v, str(key.v))
        if key.k != "Computed" { keys.push(quote(str(key.v))) }
        self.patternParts(pr.value, acc, parts, declare)
      }
      if p.rest != nil { self.patternParts(p.rest, "js.without(" + v + ", [" + keys.join(", ") + "])", parts, declare) }
      return
    }
    self.fail(p.line, "this pattern isn't supported", "ts-pattern")
  }
  // Assignments (not declarations) to a pattern's targets.
  fn assignPattern(p: map, v: str): str {
    var parts = []
    var src = v
    if !simpleText(v) { src = self.temp() parts.push("var " + src + " = " + v) }
    self.assignParts(p, src, parts)
    return parts.join("; ")
  }
  fn assignParts(p: map, v: str, parts: list) {
    if p.k == "Ident" || p.k == "Member" || p.k == "Index" { parts.push(self.store(p, v)) return }
    if p.k == "Default" {
      var t = self.temp()
      parts.push("var " + t + " = " + v)
      parts.push("if " + t + " == nil \{ " + t + " = " + self.expr(p.e) + " \}")
      self.assignParts(p.target, t, parts)
      return
    }
    if p.k == "ArrPat" {
      var t = self.temp()
      parts.push("var " + t + " = " + v)
      for i in 0..len(p.items) {
        var x = p.items[i]
        if x == nil { continue }
        if x.k == "Rest" { self.assignParts(x.target, "js.slice(" + t + ", " + str(i) + ")", parts) continue }
        self.assignParts(x, "js.at(" + t + ", " + str(i) + ")", parts)
      }
      return
    }
    if p.k == "ObjPat" {
      var keys = []
      for pr in p.props {
        var key = pr.key
        if key.k != "Computed" { keys.push(quote(str(key.v))) }
        self.assignParts(pr.value, key.k == "Computed" ? v + "[" + self.expr(key.e) + "]" : self.member(v, str(key.v)), parts)
      }
      if p.rest != nil { self.assignParts(p.rest, "js.without(" + v + ", [" + keys.join(", ") + "])", parts) }
      return
    }
    self.fail(p.line, "can't assign to this", "ts-pattern")
  }
  fn enumDecl(s: map, pub: bool) {
    var items = []
    var next = 0
    var reverse = []
    for m in s.members {
      var v = nil
      if m.init == nil { v = numText(next) next += 1 }
      else if m.init.k == "Num" { v = numText(m.init.v) next = m.init.v + 1 }
      else if m.init.k == "Str" { v = quote(m.init.v) }
      else if m.init.k == "Unary" && m.init.op == "-" && m.init.e.k == "Num" { v = numText(-m.init.e.v) next = -m.init.e.v + 1 }
      else { v = self.expr(m.init) }
      items.push(self.brk(m.line) + quote(m.name) + ": " + v)
      if m.init == nil || m.init.k == "Num" || (m.init.k == "Unary" && m.init.e.k == "Num") { reverse.push(quote(v) + ": " + quote(m.name)) }
    }
    for r in reverse { items.push(r) }
    self.w((pub ? "pub " : "") + "var " + s.binding.name + " = \{" + items.join(", ") + self.brk(s.end) + "\}")
  }

  // ---- functions
  // A function's (params) and body, after its name: "(a, b?) { ... }".
  fn function(f: map, method: bool): str {
    var save = {cls: self.cls, labels: self.labels, fnInfo: self.fnInfo, out: self.out, fresh: self.fresh, inClass: self.inClass, pre: self.pre}
    self.pre = nil
    self.inClass = false
    self.labels = []
    self.fnInfo = {method: method, arrow: f.has("arrow") && f.arrow}
    if f.has("gen") && f.gen { self.fail(f.line, "generators aren't supported yet", "ts-generator") }
    var params = []
    var prologue = []
    var n = len(f.params)
    // a parameter is optional (p?) if it, and every one after it, may be left out
    var lastRequired = -1
    for i in 0..n {
      var p = f.params[i]
      if !p.rest && !p.optional && p.default == nil { lastRequired = i }
    }
    for i in 0..n {
      var p = f.params[i]
      var name = nil
      if p.target.k == "Ident" {
        var b = p.target.binding
        b.type = p.type != nil ? self.tsType(p.type) : p.has("inferred") ? p.inferred : p.default != nil ? self.ty(p.default) : ANY
        if p.optional && p.type != nil { b.type = undefinedOr(b.type) }
        name = b.name
        if p.default != nil { prologue.push("if " + name + " == nil \{ " + name + " = " + self.expr(p.default) + " \}") }
        if b.boxed() { prologue.push(name + " = [" + name + "]") }
      } else {
        name = self.temp()
        if p.default != nil { prologue.push("if " + name + " == nil \{ " + name + " = " + self.expr(p.default) + " \}") }
        prologue.push(self.bindPattern(p.target, name, true))
      }
      var ann = self.convert && p.type != nil && !p.rest ? self.typeText(p.type, false) : nil
      var annText = ann == nil || ann == "any" ? "" : ": " + ann
      if p.rest { params.push("..." + name) }
      else if i > lastRequired { params.push(name + "?" + annText) }
      else { params.push(name + annText) }

    }
    if f.has("ctorPrologue") { for x in f.ctorPrologue { prologue.push(x) } }
    // var-declared names are the function's (an async one's, its body's)
    var async = f.has("async") && f.async
    var hoisted = []
    var vs = async ? f.bodyScope : f.has("scope") ? f.scope : nil
    if vs != nil {
      for k in vs.names.keys() {
        var b = vs.names[k]
        if b.kind == "var" { hoisted.push("var " + b.name + " = " + (b.boxed() ? "[nil]" : "nil")) b.hoisted = true }
      }
    }
    self.out = []
    var retText = ""
    if self.convert && f.ret != nil && !async {
      var rt = self.typeText(f.ret, false)
      if rt != nil && rt != "any" && rt != "nil" { retText = ": " + rt }
    }
    self.w("(" + params.join(", ") + ")" + retText + " \{")
    if async {
      // the body runs in a fiber: js.async gives the promise of what it returns
      if len(prologue) > 0 { self.w(" " + prologue.join("; ") + ";") }
      self.w(" return js.async(fn() \{")
      if len(hoisted) > 0 { self.w(" " + hoisted.join("; ")) }
      self.fresh = false
    } else {
      for x in prologue { hoisted.push(x) }
      if len(hoisted) > 0 { self.w(" " + hoisted.join("; ")) self.fresh = false }
    }
    var body = f.body
    self.statements(body.body)
    self.close(body.has("end") ? body.end : nil)
    if async { self.w(") \}") }
    var text = self.out.join("")
    self.out = save.out
    self.fresh = save.fresh
    self.cls = save.cls
    self.labels = save.labels
    self.fnInfo = save.fnInfo
    self.inClass = save.inClass
    self.pre = save.pre
    return text
  }

  // ---- classes
  fn classDecl(c: map, pub: bool) {
    var name = c.binding != nil ? c.binding.name : futName(c.name)
    var sup = nil
    if c.super != nil {
      if c.super.k != "Ident" { self.fail(c.line, "a class can extend only a class named directly", "ts-class") }
      sup = self.expr(c.super)
      if sup == "js.Error" || c.super.name == "Error" { sup = "js.Error" }
    }
    var saveCls = self.cls
    self.cls = c
    // the fields: declared ones, constructor parameter properties, and this.x = assigned in any method
    var fields = []
    var seen = {}
    var inits = []
    var statics = []
    for m in c.members {
      if m.k == "Field" && !m.static {
        var fname = memberName(m.key, m.line, self)
        if !seen.has(fname) { seen[fname] = true fields.push({name: fname, value: m.value, line: m.line}) }
      }
      if m.k == "Ctor" { for p in m.params { if p.access != nil { var fname = p.target.name if !seen.has(fname) { seen[fname] = true fields.push({name: fname, value: nil, line: m.line}) } } } }
    }
    for m in c.members {
      if m.k == "Ctor" || m.k == "Method" || m.k == "Getter" || m.k == "Setter" { for fname in thisAssigns(m.body) { if !seen.has(fname) && !self.inherited(c, fname) { seen[fname] = true fields.push({name: fname, value: nil, line: m.line}) } } }
    }
    self.w((pub ? "pub " : "") + "class " + name + (sup != nil ? " : " + sup : "") + " \{")
    var hasCtor = false
    for m in c.members { if m.k == "Ctor" { hasCtor = true } }
    // field declarations go on the first member's line or the class's
    var decls = []
    for f in fields {
      if self.inherited(c, f.name) { continue }
      var lit = f.value == nil ? "nil" : literalDefault(f.value)
      decls.push("var " + fieldName(f.name) + " = " + (lit ?? "nil"))
      if f.value != nil && lit == nil { inits.push("self." + fieldName(f.name) + " = " + self.withSelf(f.value)) }
    }
    if len(decls) > 0 { self.w(" " + decls.join(" ")) self.fresh = false }
    var saveIn = self.inClass
    self.inClass = true
    for m in c.members {
      if m.k == "Abstract" { continue }
      if m.k == "Field" {
        if m.static { statics.push(m) }
        continue
      }
      if m.static { statics.push(m) continue }
      self.at(m.line)
      if m.k == "Ctor" {
        m.ctorPrologue = []
        // field initializers run after super(...): put them right after it, else first
        var superAt = -1
        for i in 0..len(m.body.body) {
          var st = m.body.body[i]
          if st.k == "Expr" && st.e.k == "Call" && st.e.callee.k == "Super" { superAt = i break }
        }
        // JS's order: super(...), then parameter properties, then field initializers, then the rest
        var first = []
        for p in m.params { if p.access != nil { first.push("self." + fieldName(p.target.name) + " = " + futName(p.target.name)) } }
        for x in inits { first.push(x) }
        if superAt < 0 { for x in first { m.ctorPrologue.push(x) } }
        else if len(first) > 0 { m.body.body[superAt].after = first }
        self.w("fn init" + self.function(m, true))
        continue
      }
      var mname = memberName(m.key, m.line, self)
      var prefix = m.k == "Getter" ? "get_" : m.k == "Setter" ? "set_" : ""
      var over = self.overrides(c, prefix + mname) ? "override " : ""
      self.w(over + "fn " + fieldName(prefix + mname) + self.function(self.shaped(c, m, prefix + mname), true))
    }
    if !hasCtor && len(inits) > 0 {
      var ps = self.parentParams(c)
      var call = sup != nil ? "super.init(" + ps.names.join(", ") + "); " : ""
      self.at(nil)
      self.w("fn init(" + ps.decl.join(", ") + ") \{ " + call + inits.join("; ") + " \}")
    }
    self.close(c.end)
    self.inClass = saveIn
    for m in statics {
      self.at(m.line)
      var sname = name + "_" + memberName(m.key, m.line, self)
      if m.k == "Field" { self.w((pub ? "pub " : "") + "var " + sname + " = " + (m.value == nil ? "nil" : self.expr(m.value))) }
      else if m.k == "Method" { self.cls = nil self.w((pub ? "pub " : "") + "fn " + sname + self.function(m, false)) self.cls = c }
      else { self.fail(m.line, "static getters and setters aren't supported", "ts-class") }
    }
    self.cls = saveCls
  }
  fn withSelf(e: map): str { return self.expr(e) }
  fn inherited(c: map, fname: str): bool {
    var p = self.parentOf(c)
    while p != nil {
      for m in p.members {
        if m.k == "Field" && !m.static && m.key.k == "Name" && m.key.v == fname { return true }
        if m.k == "Ctor" { for pa in m.params { if pa.access != nil && pa.target.name == fname { return true } } }
        if (m.k == "Ctor" || m.k == "Method") && thisAssigns(m.body).has(fname) { return true }
      }
      p = self.parentOf(p)
    }
    return false
  }
  fn parentOf(c: map): any {
    if c.super == nil || c.super.k != "Ident" { return nil }
    var n = c.super.name
    return self.proj.classes.has(n) ? self.proj.classes[n] : nil
  }
  fn overrides(c: map, mname: str): bool {
    var p = self.parentOf(c)
    while p != nil {
      for m in p.members {
        if m.k == "Method" && !m.static && m.key.k == "Name" && m.key.v == mname { return true }
        if (m.k == "Getter" || m.k == "Setter") && m.key.k == "Name" && (m.k == "Getter" ? "get_" : "set_") + m.key.v == mname { return true }
      }
      p = self.parentOf(p)
    }
    if c.super != nil && c.super.k == "Ident" && c.super.name == "Error" && mname == "toString" { return true }
    return false
  }
  // A method that overrides, or is overridden, takes as many parameters as the most any of them takes, those
  // past the fewest any requires optional: fut wants overrides to keep their shape.
  fn shaped(c: map, m: map, mname: str): map {
    var family = self.family(c, mname)
    if len(family) < 2 { return m }
    var most = 0
    var fewest = 1000
    for f in family {
      var req = 0
      for p in f.params { if !p.optional && p.default == nil && !p.rest { req += 1 } }
      if len(f.params) > most { most = len(f.params) }
      if req < fewest { fewest = req }
    }
    var ps = []
    for i in 0..most {
      if i < len(m.params) {
        var p = m.params[i]
        var q = {}
        for k in p.keys() { q[k] = p[k] }
        if i >= fewest { q.optional = true }
        ps.push(q)
      } else {
        ps.push({target: {k: "Ident", name: "_p" + str(i), line: m.line, binding: Binding("_p" + str(i), 1, "param")}, type: nil, default: nil, rest: false, optional: true, access: nil, line: m.line})
      }
    }
    var r = {}
    for k in m.keys() { r[k] = m[k] }
    r.params = ps
    return r
  }
  fn family(c: map, mname: str): list {
    // the root of c's hierarchy, then every class under it with a method mname
    var root = c
    while self.parentOf(root) != nil { root = self.parentOf(root) }
    var out = []
    for k in self.proj.classes.keys() {
      var k2 = self.proj.classes[k]
      var r = k2
      while self.parentOf(r) != nil { r = self.parentOf(r) }
      if r != root { continue }
      for m in k2.members {
        if (m.k == "Method" || m.k == "Getter" || m.k == "Setter") && !m.static && m.key.k == "Name" {
          var pre = m.k == "Getter" ? "get_" : m.k == "Setter" ? "set_" : ""
          if pre + m.key.v == mname { out.push(m) }
        }
      }
    }
    return out
  }
  fn parentParams(c: map): map {
    var p = self.parentOf(c)
    while p != nil {
      for m in p.members {
        if m.k == "Ctor" {
          var names = []
          var decl = []
          for i in 0..len(m.params) {
            var pa = m.params[i]
            var nm = "_a" + str(i)
            if pa.rest { names.push("..." + nm) decl.push("..." + nm) }
            else { names.push(nm) decl.push(nm + (pa.optional || pa.default != nil ? "?" : "")) }
          }
          return {names: names, decl: decl}
        }
      }
      p = self.parentOf(p)
    }
    return {names: [], decl: []}
  }
  // Is the callee a function value whose parameter count isn't known here to fit n arguments?
  fn dynamicCallee(c: map, n: num): bool {
    if c.k == "Paren" { return self.dynamicCallee(c.e, n) }
    if c.k == "Ident" {
      if !c.has("ref") { return false }
      var b = c.ref
      if b.kind != "param" && b.kind != "var" && b.kind != "let" && b.kind != "const" { return false }
      if b.fnLit != nil { return !fits(b.fnLit, n) }
      return true
    }
    if c.k == "Member" {
      var t = self.ty(c.e)
      return t.t == "obj"
    }
    return c.k != "Fn"
  }
  // Is name a field (not a method) of the class or its ancestors?
  fn isField(clsName: str, name: str): bool {
    var c = self.proj.classes.has(clsName) ? self.proj.classes[clsName] : nil
    while c != nil {
      for m in c.members {
        if m.k == "Field" && !m.static && m.key.k == "Name" && m.key.v == name { return true }
        if (m.k == "Method" || m.k == "Abstract" || m.k == "Getter") && m.key.k == "Name" && m.key.v == name { return false }
        if m.k == "Ctor" { for p in m.params { if p.access != nil && p.target.k == "Ident" && p.target.name == name { return true } } }
      }
      c = self.parentOf(c)
    }
    return false
  }
  fn getterOf(clsName: str, name: str): any {
    var c = self.proj.classes.has(clsName) ? self.proj.classes[clsName] : nil
    while c != nil {
      for m in c.members {
        if (m.k == "Getter" || m.k == "Setter") && !m.static && m.key.k == "Name" && m.key.v == name { return c }
      }
      c = self.parentOf(c)
    }
    return nil
  }

  // JS a?.b.c(): when a is nil the whole chain is undefined. link is the chain's innermost ?. ; its object is
  // evaluated once, the rest of the chain only when that isn't nil (links further out are done the same way).
  fn optionalChain(e: map, link: map): str {
    var call = link.k == "Call"
    var obj = call ? link.callee : link.e
    if obj.k == "Index" { obj.beforeOptional = true }  // (xs[i]?.x: past the end is nil, as in JS)
    var o = self.expr(obj)
    var simple = simpleText(o)
    var t = simple ? o : self.temp()
    var ot = self.ty(obj)
    var nt = {}
    for key in ot.keys() { if key != "opt" { nt[key] = ot[key] } }
    var raw = {k: "Raw", text: t, type: nt, line: link.line}
    link.optional = false
    if call { link.callee = raw } else { link.e = raw }
    var rest = self.expr(e)
    link.optional = true
    if call { link.callee = obj } else { link.e = obj }
    if simple { return "(" + o + " == nil ? nil : " + rest + ")" }
    return "fn() \{ var " + t + " = " + o + " if " + t + " == nil \{ return nil \} return " + rest + " \}()"
  }

  // ---- expressions as statements
  fn exprStmt(e: map) {
    var k = e.k
    if k == "Assign" { self.w(self.assign(e)) return }
    if k == "Update" {
      var op = e.op == "++" ? " += 1" : " -= 1"
      self.w(self.updateTarget(e.e, op))
      return
    }
    if k == "Call" && e.callee.k == "Super" {
      var args = self.args(e.args)
      self.w("super.init(" + args + ")")
      return
    }
    if k == "Call" && e.callee.k == "Member" && e.callee.name == "push" && len(e.args) >= 1 && !self.hasSpread(e.args) {
      var t = self.ty(e.callee.e)
      if t.t == "list" {
        var recv = self.expr(e.callee.e)
        var parts = []
        for a in e.args { parts.push(recv + ".push(" + self.expr(a) + ")") }
        self.w(parts.join("; "))
        return
      }
    }
    if k == "Seq" {
      for i in 0..len(e.items) { if i > 0 { self.w("; ") } self.exprStmt(e.items[i]) }
      return
    }
    if k == "Logic" && (e.op == "&&" || e.op == "||") {  // a && f(): an if
      var c = self.cond(e.a)
      self.w("if " + (e.op == "&&" ? c : "!(" + c + ")") + " \{ ")
      self.fresh = true
      var em = self
      self.hoisting(fn() { em.exprStmt(e.b) })
      self.w(" \}")
      return
    }
    if k == "Cond" {
      self.w("if " + self.cond(e.test) + " \{ ")
      self.fresh = true
      self.exprStmt(e.then)
      self.w(" \} else \{ ")
      self.fresh = true
      self.exprStmt(e.else)
      self.w(" \}")
      return
    }
    if k == "Unary" && e.op == "delete" {
      var t = e.e
      if t.k == "Member" { self.w("js.remove(" + self.expr(t.e) + ", " + quote(t.name) + ")") return }
      if t.k == "Index" { self.w("js.remove(" + self.expr(t.e) + ", " + self.key(t.index) + ")") return }
      self.fail(e.line, "delete of this isn't supported", "ts-unsupported")
    }
    if k == "Await" { self.w("js.await(" + self.expr(e.e) + ")") return }
    if k == "Paren" { self.exprStmt(e.e) return }
    var text = self.expr(e)
    if k == "Call" || k == "New" { self.w(text) return }
    self.w("var " + self.temp() + " = " + text)
  }
  fn updateTarget(t: map, op: str): str {
    if t.k == "Ident" { return self.name(t) + op }
    if t.k == "Member" { return self.memberTarget(t) + op }
    if t.k == "Index" {
      var rt = self.ty(t.e)
      if (rt.t == "list" && self.inBounds(t.e, t.index)) || ((rt.t == "map" || rt.t == "obj") && isStr(self.ty(t.index))) { return self.expr(t.e) + "[" + self.key(t.index) + "]" + op }
      var r = self.expr(t.e)
      var ix = self.expr(t.index)
      if !simpleText(r) || !(simpleText(ix) || t.index.k == "Num" || t.index.k == "Str") { self.fail(t.line, "++ or -- on this element isn't supported (read it into a variable first)", "ts-update") }
      return self.store(t, "js.toNumber(" + self.indexRead(t) + ")" + (op == " += 1" ? " + 1" : " - 1"))
    }
    self.fail(t.line, "can't change this", "ts-syntax")
    return ""
  }
  fn assign(e: map): str {
    var t = e.target
    if t.k == "ArrPat" || t.k == "ObjPat" { return self.assignPattern(t, self.expr(e.e)) }
    var op = e.op
    if op == "=" { return self.store(t, self.expr(e.e)) }
    if op == "&&=" || op == "||=" || op == "??=" {
      var cur = self.expr(t)
      var c = op == "??=" ? cur + " == nil" : op == "||=" ? "!(" + self.condOf(t, cur) + ")" : self.condOf(t, cur)
      return "if " + c + " \{ " + self.store(t, self.expr(e.e)) + " \}"
    }
    var bop = op.slice(0, op.len() - 1)
    if t.k == "Index" && !(simpleText(self.expr(t.e)) && (simpleText(self.expr(t.index)) || t.index.k == "Num" || t.index.k == "Str")) {
      self.fail(e.line, "an operator-assignment on this element isn't supported (read it into a variable first)", "ts-assign")
    }
    var value = self.binop(bop, t, e.e, e.line)
    // a += b on numbers or strs stays a += b
    if (bop == "+" || bop == "-" || bop == "*" || bop == "/") && value.has("plain") { return self.storeTarget(t) + " " + op + " " + self.expr(e.e) }
    return self.store(t, value.text)
  }
  fn store(t: map, v: str): str {
    if t.k == "Ident" {
      if t.has("ref") && t.ref.kind == "const" && t.ref.depth == 0 { }
      return self.name(t) + " = " + v
    }
    if t.k == "Member" { return self.memberStore(t, v) }
    if t.k == "Index" {
      var rt = self.ty(t.e)
      if (rt.t == "list" && self.inBounds(t.e, t.index)) || ((rt.t == "map" || rt.t == "obj") && isStr(self.ty(t.index))) { return self.expr(t.e) + "[" + self.key(t.index) + "] = " + v }
      return "js.put(" + self.expr(t.e) + ", " + self.expr(t.index) + ", " + v + ")"
    }
    self.fail(t.line, "can't assign to this", "ts-syntax")
    return ""
  }
  // Is ix a counter of a for (let i = 0; i < xs.length; i++) over this list xs?
  fn inBounds(recv: map, ix: map): bool {
    return recv.k == "Ident" && ix.k == "Ident" && ix.has("ref") && ix.ref.over == recv.name && recv.has("ref")
  }
  fn storeTarget(t: map): str {
    if t.k == "Ident" { return self.name(t) }
    if t.k == "Member" { return self.memberTarget(t) }
    if t.k == "Index" { return self.expr(t.e) + "[" + self.key(t.index) + "]" }
    self.fail(t.line, "can't assign to this", "ts-syntax")
    return ""
  }
  fn memberTarget(t: map): str {
    if t.e.k == "This" && self.objThis != nil { return self.member(self.objThis, t.name) }
    if t.e.k == "This" { return "self." + fieldName(t.name) }
    if t.e.k == "Ident" && t.e.has("ref") && t.e.ref.kind == "class" { return t.e.ref.name + "_" + t.name }
    if t.e.k == "Ident" && self.importedClass(t.e.name) { return self.imports[t.e.name] + "_" + t.name }
    var rt = self.ty(t.e)
    if rt.t == "inst" && self.getterOf(rt.name, t.name) != nil { self.fail(t.line, "changing a setter's property with an operator isn't supported", "ts-getter") }
    return self.member(self.expr(t.e), t.name)
  }
  fn memberStore(t: map, v: str): str {
    if t.e.k == "This" && self.objThis != nil { return self.member(self.objThis, t.name) + " = " + v }
    var recvT = t.e.k == "This" ? (self.cls != nil ? instOf(self.cls.name) : ANY) : self.ty(t.e)
    if recvT.t == "inst" && self.getterOf(recvT.name, t.name) != nil {
      return (t.e.k == "This" ? "self" : self.expr(t.e)) + ".set_" + fieldName(t.name) + "(" + v + ")"
    }
    if t.e.k == "Ident" && t.e.has("ref") && t.e.ref.kind == "class" { return t.e.ref.name + "_" + t.name + " = " + v }
    if t.e.k == "Ident" && self.importedClass(t.e.name) { return self.imports[t.e.name] + "_" + t.name + " = " + v }
    if t.name == "length" && (recvT.t == "list" || recvT.t == "any") { return "js.setLength(" + self.expr(t.e) + ", " + v + ")" }
    return (t.e.k == "This" ? "self" : self.expr(t.e)) + "." + fieldName(t.name) + " = " + v
  }

  // ---- conditions: fut truthiness differs (0, NaN, "" are truthy in fut)
  fn cond(e: map): str {
    var k = e.k
    if k == "Paren" { return self.cond(e.e) }
    if k == "Logic" && (e.op == "&&" || e.op == "||") {
      var a = self.cond(e.a)
      var save = self.pre
      self.pre = nil
      var b = self.cond(e.b)
      self.pre = save
      return "(" + a + " " + e.op + " " + b + ")"
    }
    if k == "Unary" && e.op == "!" { return "!" + wrap(self.cond(e.e)) }
    return self.condOf(e, self.expr(e))
  }
  // A condition whose assignments become statements first: {pre (statements, each ending "; "), c (the test)}. A
  // && or || whose right side assigns becomes an if, so it runs only when JS would run it.
  fn lowerCond(e: map): map {
    if e.k == "Paren" { return self.lowerCond(e.e) }
    if e.k == "Logic" && (e.op == "&&" || e.op == "||") && hasAssign(e.b) {
      var l = self.lowerCond(e.a)
      var t = self.temp()
      var r = self.lowerCond(e.b)
      return {pre: l.pre + "var " + t + " = " + l.c + "; if " + (e.op == "&&" ? t : "!" + t) + " \{ " + r.pre + t + " = " + r.c + " \}; ", c: t}
    }
    if e.k == "Unary" && e.op == "!" {
      var l = self.lowerCond(e.e)
      return {pre: l.pre, c: "!" + wrap(l.c)}
    }
    var save = self.pre
    self.pre = []
    var c = self.cond(e)
    var pre = self.pre
    self.pre = save
    return {pre: len(pre) == 0 ? "" : pre.join("; ") + "; ", c: c}
  }
  fn condOf(e: map, text: str): str {
    var t = self.ty(e)
    if plainTruth(t) { return text }
    if (t.t == "list" || t.t == "map" || t.t == "inst" || t.t == "fn" || t.t == "obj") { return text }
    if self.convert {  // JS's falsy "" and 0, said in fut
      var opt = t.has("opt") || deepestOptional(e) != nil  // (a?.b.c is nil when a is)
      if t.t == "str" { return opt ? "(" + text + " ?? \"\") != \"\"" : wrap(text) + " != \"\"" }
      if t.t == "num" { return opt ? "(" + text + " ?? 0) != 0" : wrap(text) + " != 0" }
      self.note(e.line, "truthiness: \"\" and 0 are true in fut")
      return text
    }
    return "js.truthy(" + text + ")"
  }

  // ---- expressions
  fn expr(e: map): str {
    var k = e.k
    if k == "Num" { return numText(e.v) }
    if k == "Raw" { return e.text }
    if k == "Member" || k == "Index" || k == "Call" {
      var link = deepestOptional(e)
      if link != nil && (link != e || link.k != "Member") { return self.optionalChain(e, link) }
    }
    if k == "Str" { return quote(e.v) }
    if k == "Regex" { return "js.RegExp(" + quote(e.pattern) + ", " + quote(e.flags) + ")" }
    if k == "DynImport" {
      // a shim: its module, imported with the rest; the promise has {default} (what a default import gives)
      if shims.has(e.from) {
        if !self.shimAliases.has(e.from) {
          var m = self.modulePath(e.from, e.line)
          var a = self.alias(m.rel)
          self.dynImports.push("import " + quote(m.rel + ".fut") + " as " + a)
          self.shimAliases[e.from] = a
        }
        var al = self.shimAliases[e.from]
        return "js.promiseResolve(\{default: " + (shims[e.from].has("default") ? al + "." + shims[e.from].default : al) + "\})"
      }
      // a package that has neither a shim nor TypeScript source isn't there: as in Node without it, the promise rejects
      if strings.startsWith(e.from, ".") { self.fail(e.line, "import(...) of a module that's there isn't supported (import it statically)", "ts-import") }
      self.note(e.line, "import(\"{e.from}\"): no such package in fut, so this rejects")
      return "js.promiseReject(js.Error(" + quote("Cannot find package '" + e.from + "'") + "))"
    }
    if k == "Bool" { return e.v ? "true" : "false" }
    if k == "Null" { return "nil" }
    if k == "Ident" { return self.ident(e) }
    if k == "This" {
      if self.objThis != nil { return self.objThis }
      if self.cls == nil { self.fail(e.line, "this outside a class's methods isn't supported", "ts-this") }
      return "self"
    }
    if k == "Paren" {
      var inner = self.expr(e.e)
      return e.e.k == "Assign" && simpleText(inner) ? inner : "(" + inner + ")"
    }
    if k == "Tpl" { return self.template(e) }
    if k == "Arr" { return self.array(e) }
    if k == "Obj" { return self.object(e) }
    if k == "Fn" {
      if !e.arrow && self.usesThis(e) { self.fail(e.line, "a function expression using this isn't supported (use an arrow)", "ts-this") }
      return "fn" + self.function(e, self.fnInfo != nil && self.fnInfo.method)
    }
    if k == "Unary" { return self.unary(e) }
    if k == "Update" && self.pre != nil {  // ++i: the change, before the statement, then i; i++: i from before it
      var op = e.op == "++" ? " += 1" : " -= 1"
      if e.prefix { self.pre.push(self.updateTarget(e.e, op)) return self.expr(e.e) }
      var t = self.temp()
      self.pre.push("var " + t + " = " + self.expr(e.e))
      self.pre.push(self.updateTarget(e.e, op))
      return t
    }
    if k == "Update" { self.fail(e.line, "++ and -- inside an expression aren't supported (use a statement of its own)", "ts-update") }
    if k == "Bin" { return self.binop(e.op, e.a, e.b, e.line).text }
    if k == "Logic" { return self.logic(e) }
    if k == "Cond" && self.pre != nil && (changes(e.then) || changes(e.else)) {
      // c ? (i += 2) : ++i: the branch's assignments happen only when it's taken, before the statement
      var c = self.cond(e.test)
      var t = self.temp()
      var outer = self.pre
      var parts = []
      for b in [e.then, e.else] {
        self.pre = []
        var y = self.expr(b)
        parts.push((len(self.pre) > 0 ? self.pre.join("; ") + "; " : "") + t + " = " + y)
      }
      self.pre = outer
      outer.push("var " + t + " = nil; if " + c + " \{ " + parts[0] + " \} else \{ " + parts[1] + " \}")
      return t
    }
    if k == "Cond" {
      var c = self.cond(e.test)
      var save = self.pre
      self.pre = nil
      var text = "(" + c + " ? " + self.expr(e.then) + " : " + self.expr(e.else) + ")"
      self.pre = save
      return text
    }
    if k == "Assign" {
      var tk = e.target.k
      if self.pre != nil && (tk == "Ident" || tk == "Member" || tk == "Index") {
        self.pre.push(self.assign(e))
        return self.expr(e.target)
      }
      self.fail(e.line, "an assignment inside an expression isn't supported (use a statement of its own)", "ts-assign")
    }
    if k == "Member" { return self.memberRead(e) }
    if k == "Index" { return self.indexRead(e) }
    if k == "Call" { return self.call(e) }
    if k == "New" { return self.newExpr(e) }
    if k == "As" || k == "NonNull" { return self.expr(e.e) }
    if k == "Await" { return "js.await(" + self.expr(e.e) + ")" }
    if k == "Seq" {
      var parts = []
      for x in e.items { parts.push(self.expr(x)) }
      return "js.seq(" + parts.join(", ") + ")"
    }
    if k == "Spread" { self.fail(e.line, "... here isn't supported", "ts-spread") }
    if k == "Yield" { self.fail(e.line, "yield isn't supported yet", "ts-generator") }
    if k == "ClassExpr" { self.fail(e.line, "class expressions aren't supported", "ts-class") }
    if k == "Super" { self.fail(e.line, "super here isn't supported", "ts-class") }
    self.fail(e.line, "this expression isn't supported: " + k, "ts-unsupported")
    return ""
  }
  fn usesThis(f: map): bool { return mentionsThis(f.body) }
  fn name(e: map): str {
    if e.has("ref") {
      var b = e.ref
      return b.boxed() ? b.name + "[0]" : b.name
    }
    if self.imports.has(e.name) { return self.imports[e.name] }
    return futName(e.name)
  }
  fn ident(e: map): str {
    if self.convert { var zc = self.zodConstHere(e) if zc != nil { return self.zodQual(zc.mod) + futName(zc.name) + "Schema" } }
    if !e.has("ref") && !self.imports.has(e.name) {
      var n = e.name
      if n == "undefined" { return "nil" }
      if n == "NaN" { return "(0 / 0)" }
      if n == "Infinity" { return "(1 / 0)" }
      // the conversions, as callbacks: xs.filter(Boolean), xs.map(Number)
      if n == "Boolean" { return "js.truthy" }
      if listHas(webFns, n) { return "js." + (n == "fetch" ? "fetch_" : n) }
      if n == "Number" { return "js.toNumber" }
      if n == "String" { return "js.string" }
      if n == "Math" || n == "JSON" || n == "Object" || n == "Array" || n == "console" || n == "Promise" || n == "Symbol" || n == "Reflect" {
        self.fail(e.line, n + " as a value isn't supported (call its methods)", "ts-global")
      }
      if n == "process" { return "js.process" }
      if n == "Buffer" { self.fail(e.line, "Buffer as a value isn't supported (call its methods)", "ts-global") }
      if n == "globalThis" || n == "window" || n == "document" || n == "require" || n == "module" || n == "exports" || n == "arguments" {
        self.fail(e.line, n + " isn't supported", "ts-global")
      }
    }
    return self.name(e)
  }
  fn template(e: map): str {
    var out = ["\""]
    for i in 0..len(e.quasis) {
      var q = quote(e.quasis[i])
      out.push(q.slice(1, q.len() - 1))
      if i < len(e.exprs) {
        var x = e.exprs[i]
        var t = self.ty(x)
        self.inString += 1
        var text = t.t == "str" && !t.has("opt") ? self.expr(x) : self.convert && t.t != "inst" ? self.expr(x) : "js.string(" + self.expr(x) + ")"
        self.inString -= 1
        if self.convert && t.t != "inst" && !((t.t == "str" || t.t == "num" || t.t == "bool") && !t.has("opt")) { self.note(x.line ?? e.line, "\{\}: fut writes nil, lists and maps unlike JS") }
        out.push("\{" + (simpleText(text) ? text : "(" + text + ")") + "\}")
      }
    }
    out.push("\"")
    return out.join("")
  }
  fn array(e: map): str {
    var items = []
    for x in e.items {
      if x == nil { items.push("nil") continue }
      items.push(self.brk(x.line) + (x.k == "Spread" ? "..." + self.spreadList(x.e) : self.expr(x)))
    }
    return "[" + items.join(", ") + self.brk(e.has("end") ? e.end : nil) + "]"
  }
  fn spreadList(e: map): str {
    var t = self.ty(e)
    return t.t == "list" && !t.has("opt") ? self.expr(e) : "js.from(" + self.expr(e) + ")"
  }
  fn object(e: map): str {
    // methods that use this: the literal is made inside js.withThis(fn(o) {...}), its methods' this being o
    var usesThis = [false]
    for pr in e.props {
      if pr.kind != "spread" && pr.value != nil && pr.value.k == "Fn" && !pr.value.arrow {
        walk(pr.value.body, fn(n) { if n.k == "This" { usesThis[0] = true } }, true)
      }
    }
    if usesThis[0] {
      var outer = self.objThis
      self.objThis = self.temp()
      var lit = self.objectLit(e)
      var o = self.objThis
      self.objThis = outer
      return "js.withThis(fn(" + o + ") \{ return js.assign(" + o + ", " + lit + ") \})"
    }
    return self.objectLit(e)
  }
  fn objectLit(e: map): str {
    // a literal with spreads: js.assign({}, a, {b: 1}, c)
    var hasSpread = false
    for pr in e.props { if pr.kind == "spread" { hasSpread = true } }
    var parts = []
    var group = []
    var undef = []  // fields that may hold undefined: left out when nil (js.defined)
    for pr in e.props {
      if pr.kind == "spread" {
        if len(group) > 0 { parts.push("\{" + group.join(", ") + "\}") group = [] }
        parts.push(self.expr(pr.value))
        continue
      }
      if pr.kind == "get" || pr.kind == "set" { self.fail(pr.line, "getters and setters in an object literal aren't supported", "ts-getter") }
      var key = pr.key
      var k = key.k == "Computed" ? "[" + self.key(key.e) + "]" : validKey(str(key.v)) && !key.has("number") ? str(key.v) : quote(str(key.v))
      if key.k == "Computed" { self.fail(pr.line, "a computed key in an object literal isn't supported yet (set it after)", "ts-object") }
      var v = pr.has("method") && pr.method ? "fn" + self.function(pr.value, false) : self.expr(pr.value)
      group.push(self.brk(pr.line) + k + ": " + v)
      if !(pr.has("method") && pr.method) && self.ty(pr.value).has("undef") { undef.push(quote(str(key.v))) }
    }
    var end = self.brk(e.has("end") ? e.end : nil)
    var lit = ""
    if !hasSpread { lit = "\{" + group.join(", ") + end + "\}" }
    else {
      if len(group) > 0 { parts.push("\{" + group.join(", ") + "\}") }
      lit = "js.assign(\{\}, " + parts.join(", ") + end + ")"
    }
    return len(undef) == 0 ? lit : "js.defined(" + lit + ", [" + undef.join(", ") + "])"
  }
  fn key(e: map): str {
    // an object's key: JS turns a number used on a map into text; on a list it is an index
    return self.expr(e)
  }
  fn unary(e: map): str {
    var op = e.op
    if op == "!" { return "!" + wrap(self.cond(e.e)) }
    if op == "-" {
      if e.e.k == "Num" { return "-" + numText(e.e.v) }
      var t = self.ty(e.e)
      return t.t == "num" ? "-" + wrap(self.expr(e.e)) : "-js.toNumber(" + self.expr(e.e) + ")"
    }
    if op == "+" {
      var t = self.ty(e.e)
      return t.t == "num" && !t.has("opt") ? self.expr(e.e) : "js.toNumber(" + self.expr(e.e) + ")"
    }
    if op == "~" { return "js.bnot(" + self.expr(e.e) + ")" }
    if op == "typeof" {
      return "js.typeof(" + self.expr(e.e) + ")"
    }
    if op == "void" { return "nil" }
    if op == "delete" { self.fail(e.line, "delete inside an expression isn't supported", "ts-unsupported") }
    self.fail(e.line, "unary " + op + " isn't supported", "ts-unsupported")
    return ""
  }
  // convert mode: fut's own operator where it means what JS's does (else marked); nil: as run mode writes it
  fn convertBinop(op: str, a: map, b: map, ta: map, tb: map, x: str, y: str, line: num): any {
    var sx = isStr(ta) || isNum(ta) || ta.t == "bool"
    var sy = isStr(tb) || isNum(tb) || tb.t == "bool"
    if op == "+" {
      if (isStr(ta) || isStr(tb)) && sx && sy { return {text: wrap(x) + " + " + wrap(y), plain: true} }
      if isStr(ta) || isStr(tb) { self.note(line, "+: fut writes nil, lists and maps unlike JS") }
      else if !(isNum(ta) && isNum(tb)) { self.note(line, "+: adds numbers, or joins when either is text") }
      return {text: wrap(x) + " + " + wrap(y)}
    }
    if op == "-" || op == "*" || op == "/" || op == "**" { return {text: wrap(x) + " " + op + " " + wrap(y), plain: true} }
    if op == "%" {
      if !(isNum(ta) && nonNegative(a, ta)) { self.note(line, "%: fut's result takes the sign of the right side (JS: the left)") }
      return {text: wrap(x) + " % " + wrap(y), plain: true}
    }
    if op == "===" || op == "!==" || op == "==" || op == "!=" {
      var eq = op == "===" || op == "=="
      var tq = a.k == "Unary" && a.op == "typeof" && b.k == "Str" ? [a, b.v] : b.k == "Unary" && b.op == "typeof" && a.k == "Str" ? [b, a.v] : nil
      if tq != nil {
        var v = self.expr(tq[0].e)
        var name = tq[1]
        if name == "undefined" { return {text: wrap(v) + (eq ? " == nil" : " != nil")} }
        var fut = {"string": "string", "number": "number", "boolean": "bool", "function": "function"}
        if fut.has(name) { return {text: "typeOf(" + v + ")" + (eq ? " == " : " != ") + quote(fut[name])} }
      }
    }
    return nil
  }
  // {text, plain: true when it is fut's own operator on proven types}
  fn binop(op: str, a: map, b: map, line: num): map {
    var ta = self.ty(a)
    var tb = self.ty(b)
    var x = self.expr(a)
    var y = self.expr(b)
    var num2 = isNum(ta) && isNum(tb)
    if self.convert {
      var r = self.convertBinop(op, a, b, ta, tb, x, y, line)
      if r != nil { return r }
    }
    if op == "+" {
      if num2 || (isStr(ta) && isStr(tb)) { return {text: wrap(x) + " + " + wrap(y), plain: true} }
      if isStr(ta) && isNum(tb) { return {text: wrap(x) + " + js.numberText(" + y + ")"} }
      if isNum(ta) && isStr(tb) { return {text: "js.numberText(" + x + ") + " + wrap(y)} }
      if isStr(ta) || isStr(tb) { return {text: (isStr(ta) ? wrap(x) : "js.string(" + x + ")") + " + " + (isStr(tb) ? wrap(y) : "js.string(" + y + ")")} }
      return {text: "js.add(" + x + ", " + y + ")"}
    }
    if op == "-" || op == "*" || op == "/" || op == "**" {
      if num2 { return {text: wrap(x) + " " + op + " " + wrap(y), plain: true} }
      return {text: "js.toNumber(" + x + ") " + op + " js.toNumber(" + y + ")"}
    }
    if op == "%" {
      if num2 && nonNegative(a, ta) && nonNegative(b, tb) { return {text: wrap(x) + " % " + wrap(y), plain: true} }
      return {text: "js.rem(" + x + ", " + y + ")"}
    }
    if op == "===" || op == "==" { return {text: wrap(x) + " == " + wrap(y)} }
    if op == "!==" || op == "!=" { return {text: wrap(x) + " != " + wrap(y)} }
    if op == "<" || op == ">" || op == "<=" || op == ">=" { return {text: wrap(x) + " " + op + " " + wrap(y)} }
    if op == "&" { return {text: "js.band(" + x + ", " + y + ")"} }
    if op == "|" {
      if b.k == "Num" && b.v == 0 { return {text: "js.toInt32(" + x + ")"} }
      return {text: "js.bor(" + x + ", " + y + ")"}
    }
    if op == "^" { return {text: "js.bxor(" + x + ", " + y + ")"} }
    if op == "<<" { return {text: "js.shl(" + x + ", " + y + ")"} }
    if op == ">>" { return {text: "js.shr(" + x + ", " + y + ")"} }
    if op == ">>>" {
      if b.k == "Num" && b.v == 0 { return {text: "js.toUint32(" + x + ")"} }
      return {text: "js.ushr(" + x + ", " + y + ")"}
    }
    if op == "instanceof" && b.k == "Ident" && b.name == "Uint8Array" && !b.has("ref") { return {text: "js.isBytes(" + x + ")"} }
    if op == "instanceof" {
      var cname = y
      if b.k == "Ident" && (b.name == "Error" || b.name == "TypeError" || b.name == "RangeError" || b.name == "SyntaxError" || (b.name == "Map" || b.name == "Set" || b.name == "RegExp" || b.name == "Promise" || b.name == "AggregateError" || listHas(webClasses, b.name))) && !b.has("ref") { cname = "js." + b.name }
      if b.k == "Ident" && b.name == "Array" && !b.has("ref") { return {text: "js.isArray(" + x + ")"} }
      return {text: "isa(" + x + ", " + cname + ")"}
    }
    if op == "in" { return {text: "js.has(" + y + ", " + x + ")"} }
    self.fail(line, "operator " + op + " isn't supported", "ts-unsupported")
    return {}
  }
  fn logic(e: map): str {
    var op = e.op
    var x = self.expr(e.a)
    if self.pre != nil && changes(e.b) {
      // a || (i += 2): the right side's assignments happen only when it's taken: t = a, then if needed its
      // statements and t = b, all before the statement
      var t = self.temp()
      var outer = self.pre
      outer.push("var " + t + " = " + x)
      self.pre = []
      var y = self.expr(e.b)
      var inner = self.pre
      self.pre = outer
      var test = op == "??" ? t + " == nil" : plainTruth(self.ty(e.a)) ? (op == "||" ? "!" + t : t) : (op == "||" ? "!js.truthy(" + t + ")" : "js.truthy(" + t + ")")
      outer.push("if " + test + " \{ " + (len(inner) > 0 ? inner.join("; ") + "; " : "") + t + " = " + y + " \}")
      return t
    }
    var save = self.pre
    self.pre = nil
    var y = self.expr(e.b)
    self.pre = save
    if op == "??" { return "(" + wrap(x) + " ?? " + wrap(y) + ")" }
    var ta = self.ty(e.a)
    if plainTruth(ta) { return "(" + wrap(x) + " " + op + " " + wrap(y) + ")" }
    // the value matters: a || b is a when a is truthy (JS's truthiness), else b
    if simpleText(x) {
      return op == "||" ? "(js.truthy(" + x + ") ? " + x + " : " + y + ")" : "(js.truthy(" + x + ") ? " + y + " : " + x + ")"
    }
    var t = self.temp()
    return op == "||" ? "fn() \{ var " + t + " = " + x + " if js.truthy(" + t + ") \{ return " + t + " \} return " + y + " \}()"
      : "fn() \{ var " + t + " = " + x + " if !js.truthy(" + t + ") \{ return " + t + " \} return " + y + " \}()"
  }
  fn member(recv: str, name: str): str {
    return validKey(name) ? recv + "." + fieldName(name) : recv + "[" + quote(name) + "]"
  }
  // The alias when e is an imported module's namespace (import * as m, or a shim's z), else nil.
  fn namespace(e: map): any {
    if e.k != "Ident" || e.has("ref") || !self.imports.has(e.name) { return nil }
    var a = self.imports[e.name]
    return a.find(".") < 0 ? a : nil
  }
  // Which shim's module e names, or nil.
  fn shimOf(e: map): any {
    var a = self.namespace(e)
    if a == nil { return nil }
    for k in self.shimAliases.keys() { if self.shimAliases[k] == a { return k } }
    return nil
  }
  fn memberRead(e: map): str {
    var name = e.name
    var o = e.e
    var ns = self.namespace(o)
    if ns != nil { return ns + "." + futName(name) }
    if self.processEnv(o) { return "env(" + quote(name) + ")" }
    if o.k == "Ident" && o.name == "process" && !o.has("ref") && !self.imports.has("process") && (name == "pid" || name == "ppid" || name == "execPath") { return "js.process." + name + "()" }
    if self.processEnv(e) { return "js.process.envMap()" }
    if o.k == "Ident" && !o.has("ref") && !self.imports.has(o.name) {
      var g = self.globalMember(o.name, name, e.line)
      if g != nil { return g }
    }
    if o.k == "Ident" && o.has("ref") && o.ref.kind == "class" { return o.ref.name + "_" + name }
    if o.k == "Ident" && self.importedClass(o.name) { return self.imports[o.name] + "_" + name }
    if o.k == "Member" && o.e.k == "Ident" && self.imports.has(o.e.name) && self.isImportedClass(o) { return self.expr(o) + "_" + name }
    if o.k == "This" && self.objThis != nil { return self.member(self.objThis, name) }
    if o.k == "This" {
      if self.cls == nil { self.fail(e.line, "this outside a class's methods isn't supported", "ts-this") }
      if self.getterOf(self.cls.name, name) != nil { return "self.get_" + fieldName(name) + "()" }
      return "self." + fieldName(name)
    }
    var t = self.ty(o)
    var recv = self.expr(o)
    var q = e.optional ? "?." : "."
    if name == "length" {
      if (t.t == "list" || t.t == "str") && !t.has("opt") && !e.optional { return "len(" + recv + ")" }
      return e.optional ? "(" + recv + " == nil ? nil : js.length(" + recv + "))" : "js.length(" + recv + ")"
    }
    if t.t == "inst" && self.getterOf(t.name, name) != nil {
      return recv + q + "get_" + fieldName(name) + "()"
    }
    if t.t == "inst" && (t.name == "Map" || t.name == "Set") && name == "size" { return recv + q + "size" }
    if !validKey(name) { return recv + "[" + quote(name) + "]" }
    return recv + q + fieldName(name)
  }
  // Is e Node's process.env (a variable's value: env(name))?
  fn processEnv(e: map): bool {
    return e.k == "Member" && e.name == "env" && !e.optional && e.e.k == "Ident" && e.e.name == "process" && !e.e.has("ref") && !self.imports.has("process")
  }
  fn isImportedClass(e: map): bool { return self.proj.classes.has(e.name) }
  fn importedClass(local: str): bool {
    if !self.imports.has(local) || self.imports[local].find(".") < 0 { return false }
    var text = self.imports[local]
    return self.proj.classes.has(text.slice(text.find(".") + 1, text.len()))
  }
  fn indexRead(e: map): str {
    if self.processEnv(e.e) && !e.optional { return "env(" + self.expr(e.index) + ")" }
    var recv = self.expr(e.e)
    var t = self.ty(e.e)
    if e.optional { return "(" + recv + " == nil ? nil : js.get(" + recv + ", " + self.expr(e.index) + "))" }
    if (t.t == "list" || t.t == "str") && self.inBounds(e.e, e.index) { return recv + "[" + self.expr(e.index) + "]" }
    if self.convert && (t.t == "list" || t.t == "str") && !e.has("beforeOptional") {
      self.note(e.line, "[i] past the end throws in fut (JS: undefined)")
      return recv + "[" + self.expr(e.index) + "]"
    }
    if t.t == "list" || t.t == "str" { return "js.at0(" + recv + ", " + self.expr(e.index) + ")" }
    if (t.t == "map" || t.t == "obj") && isStr(self.ty(e.index)) { return recv + "[" + self.expr(e.index) + "]" }
    return "js.get(" + recv + ", " + self.expr(e.index) + ")"
  }
  fn hasSpread(args: list): bool {
    for a in args { if a.k == "Spread" { return true } }
    return false
  }
  fn args(args: list): str {
    var parts = []
    for a in args { parts.push(self.brk(a.line) + (a.k == "Spread" ? "..." + self.spreadList(a.e) : self.expr(a))) }
    return parts.join(", ")
  }
  fn newExpr(e: map): str {
    var c = e.callee
    var a = self.args(e.args)
    if c.k == "Ident" && !c.has("ref") && !self.imports.has(c.name) {
      var n = c.name
      if n == "Error" || n == "TypeError" || n == "RangeError" || n == "SyntaxError" || n == "Map" || n == "Set" || n == "RegExp" || n == "Promise" || n == "AggregateError" || listHas(webClasses, n) { return "js." + n + "(" + a + ")" }
      if n == "Array" { return "js.newArray(" + a + ")" }
      if n == "Uint8Array" { return "js.Uint8Array(" + a + ")" }
      if n == "WeakMap" || n == "WeakSet" || n == "WeakRef" || n == "FinalizationRegistry" || n == "Proxy" { self.fail(e.line, "new " + n + " isn't supported", "ts-global") }
    }
    if c.k != "Ident" && c.k != "Member" { self.fail(e.line, "new of this isn't supported", "ts-class") }
    return self.expr(c) + "(" + a + ")"
  }
  fn call(e: map): str {
    var c = e.callee
    if self.convert { var zc = self.zodCall(e) if zc != nil { return zc } }
    if c.k == "Super" { self.fail(e.line, "super(...) is a statement of its own here", "ts-class") }
    if c.k == "Member" && c.e.k == "Super" { return "super." + fieldName(c.name) + "(" + self.args(e.args) + ")" }
    if c.k == "Member" && !c.optional {
      var o = c.e
      if o.k == "Ident" && !o.has("ref") && !self.imports.has(o.name) {
        var g = self.globalCall(o.name, c.name, e.args, e.line)
        if g != nil { return g }
      }
      var ns = self.namespace(o)
      if ns != nil { return ns + "." + futName(c.name) + "(" + self.args(e.args) + ")" }
      if o.k == "Ident" && o.has("ref") && o.ref.kind == "class" { return o.ref.name + "_" + c.name + "(" + self.args(e.args) + ")" }
      if o.k == "Ident" && self.importedClass(o.name) { return self.imports[o.name] + "_" + c.name + "(" + self.args(e.args) + ")" }
      // x.length(n) is a method (a str's or list's length isn't called)
      if c.name == "length" { return self.expr(o) + ".length(" + self.args(e.args) + ")" }
      if o.k == "Member" && o.e.k == "Ident" && self.imports.has(o.e.name) && self.isImportedClass(o) { return self.expr(o) + "_" + c.name + "(" + self.args(e.args) + ")" }
      var m = self.methodCall(c, e.args, e.line)
      if m != nil { return m }
    }
    if c.k == "Ident" && !c.has("ref") && !self.imports.has(c.name) {
      var g = self.globalFn(c.name, e.args, e.line)
      if g != nil { return g }
    }
    var f = self.expr(c)
    // a function value (a parameter's, a variable's, an object's member) may take fewer arguments than JS passes it
    var dyn = len(e.args) > 0 && self.dynamicCallee(c, len(e.args))
    if e.optional {
      var t = simpleText(f) ? f : nil
      if t == nil { self.fail(e.line, "?.() on this isn't supported", "ts-unsupported") }
      return "(" + f + " == nil ? nil : " + (dyn ? "js.fcall(" + f + ", " + self.args(e.args) + ")" : f + "(" + self.args(e.args) + ")") + ")"
    }
    if dyn { return "js.fcall(" + f + ", " + self.args(e.args) + ")" }
    if c.k == "Member" && c.optional {
      var recv = self.expr(c.e)
      if !simpleText(recv) { self.fail(e.line, "a?.m() on this isn't supported", "ts-unsupported") }
      return "(" + recv + " == nil ? nil : " + recv + "." + fieldName(c.name) + "(" + self.args(e.args) + "))"
    }
    return f + "(" + self.args(e.args) + ")"
  }
  // Array and String methods by the receiver's type; on a class instance, the method itself.
  fn methodCall(c: map, args: list, line: num): any {
    var name = c.name
    var t = self.ty(c.e)
    if self.convert && !self.hasSpread(args) && !t.has("opt") {
      var r = self.convertMethod(c, args, t)
      if r != nil { return r }
    }
    if t.t == "inst" {
      if (t.name == "Map" || t.name == "Set" || t.name == "Promise") { return nil }
      if self.getterOf(t.name, name) != nil { return self.expr(c.e) + ".get_" + fieldName(name) + "()(" + self.args(args) + ")" }
      // a field holding a function: fut's o.f() calls a method, so (o.f)()
      if self.isField(t.name, name) {
        var f = self.expr(c.e) + "." + fieldName(name)
        return len(args) > 0 ? "js.fcall(" + f + ", " + self.args(args) + ")" : "(" + f + ")()"
      }
      return nil
    }
    if t.t == "obj" || t.t == "map" || t.t == "fn" { return nil }
    var recv = self.expr(c.e)
    var a = self.args(args)
    var withArgs = a == "" ? "" : ", " + a
    if t.t == "str" || t.t == "num" || t.t == "any" || t.t == "list" || t.t == "bool" {
      if name == "toString" {
        if t.t == "num" || len(args) > 0 { return "js.toString(" + recv + withArgs + ")" }
        if t.t == "str" { return recv }
        return "js.string(" + recv + ")"
      }
      if name == "toFixed" { return "js.toFixed(" + recv + withArgs + ")" }
      if name == "valueOf" { return recv }
    }
    if t.t == "str" && strMethods.has(name) { return "js." + strMethods[name] + "(" + recv + withArgs + ")" }
    if t.t == "list" && listMethods.has(name) {
      if name == "push" && !self.hasSpread(args) { return "js.push(" + recv + withArgs + ")" }
      return "js." + listMethods[name] + "(" + recv + withArgs + ")"
    }
    if t.t == "any" && (strMethods.has(name) || listMethods.has(name)) && !self.userMethod(name) {
      var fname = listMethods.has(name) ? listMethods[name] : strMethods[name]
      var call = "js." + fname + "(" + recv + withArgs + ")"
      for k in self.shimAliases.keys() {
        if listHas(shims[k].shared, name) {
          // a shim's object or a str: which, at run time
          var cls = self.shimAliases[k] + "." + shims[k].cls
          if simpleText(recv) { return "(isa(" + recv + ", " + cls + ") ? " + recv + "." + fieldName(name) + "(" + a + ") : " + call + ")" }
          var tv = self.temp()
          return "fn() \{ var " + tv + " = " + recv + " return isa(" + tv + ", " + cls + ") ? " + tv + "." + fieldName(name) + "(" + a + ") : js." + fname + "(" + tv + withArgs + ") \}()"
        }
      }
      return call
    }
    if name == "hasOwnProperty" { return "js.has(" + recv + withArgs + ")" }
    return nil
  }
  // convert mode: a str or list method as fut's own, or std/strings', std/lists'; nil if there's none that means the same
  fn convertMethod(c: map, args: list, t: map): any {
    var name = c.name
    var n = len(args)
    if t.t == "str" {
      var recv = wrap(self.expr(c.e))
      var a = []
      for x in args { a.push(self.expr(x)) }
      if name == "trim" && n == 0 { return recv + ".trim()" }
      if name == "includes" && n == 1 { return recv + ".has(" + a[0] + ")" }
      if name == "indexOf" && n == 1 { return recv + ".find(" + a[0] + ")" }
      if (name == "startsWith" || name == "endsWith") && n == 1 { self.stdUsed["strings"] = true return "strings." + name + "(" + recv + ", " + a[0] + ")" }
      if (name == "toLowerCase" || name == "toUpperCase") && n == 0 { self.stdUsed["strings"] = true return "strings." + (name == "toLowerCase" ? "lower" : "upper") + "(" + recv + ")" }
      if name == "repeat" && n == 1 { self.stdUsed["strings"] = true return "strings.repeat(" + recv + ", " + a[0] + ")" }
      if (name == "padStart" || name == "padEnd") && (n == 1 || n == 2) { self.stdUsed["strings"] = true return "strings." + name + "(" + recv + ", " + a[0] + ", " + (n == 2 ? a[1] : "\" \"") + ")" }
      if name == "replaceAll" && n == 2 && args[0].k == "Str" && isStr(self.ty(args[1])) { self.stdUsed["strings"] = true return "strings.replace(" + recv + ", " + a[0] + ", " + a[1] + ")" }
      if name == "split" && n == 1 && args[0].k == "Str" && args[0].v != "" { return recv + ".split(" + a[0] + ")" }
      if name == "slice" && n >= 1 && n <= 2 && nonNegative(args[0], self.ty(args[0])) && (n == 1 || nonNegative(args[1], self.ty(args[1]))) {
        return n == 1 ? recv + "[" + a[0] + ":]" : recv + ".slice(" + a[0] + ", " + a[1] + ")"
      }
      return nil
    }
    if t.t == "list" {
      if name == "join" && n <= 1 && t.has("el") && isStr(t.el) { return wrap(self.expr(c.e)) + ".join(" + (n == 1 ? self.expr(args[0]) : "\",\"") + ")" }
      if (name == "includes" || name == "indexOf") && n == 1 { self.stdUsed["lists"] = true return "lists." + (name == "includes" ? "contains" : "indexOf") + "(" + self.expr(c.e) + ", " + self.expr(args[0]) + ")" }
      // a callback that takes only the item (std/lists passes no index); filter, find, some, every: one that answers a bool
      if n == 1 && args[0].k == "Fn" && len(args[0].params) <= 1 && !(args[0].has("async") && args[0].async) {
        var f = args[0]
        if t.has("el") { self.typeCallback(f, t.el) }
        var to = {"map": "map", "filter": "filter", "find": "find", "some": "any", "every": "all"}
        if to.has(name) && (name == "map" || self.answersBool(f)) {
          self.stdUsed["lists"] = true
          return "lists." + to[name] + "(" + self.expr(c.e) + ", " + self.expr(f) + ")"
        }
      }
      return nil
    }
    return nil
  }
  // A callback given a list's items (xs.map(fn), ...): its first parameter, if TS gives it no type, is an item.
  fn typeCallback(f: map, el: map) {
    if len(f.params) == 0 { return }
    var p = f.params[0]
    if p.type != nil || p.has("inferred") || p.target.k != "Ident" { return }
    p.inferred = el
    p.target.binding.type = el
  }
  // Does every return of the function literal f give a bool?
  fn answersBool(f: map): bool {
    var ok = [true]
    var em = self
    walk(f.body, fn(n) { if typeOf(n) == "map" && n.has("k") && n.k == "Return" && (n.e == nil || em.ty(n.e).t != "bool") { ok[0] = false } }, true)
    return ok[0]
  }
  // Does any class of the project have a method of this name (then an untyped receiver might be one)?
  fn userMethod(name: str): bool {
    for k in self.proj.classes.keys() {
      for m in self.proj.classes[k].members { if (m.k == "Method" || m.k == "Getter") && m.key.k == "Name" && m.key.v == name { return true } }
    }
    return false
  }
  fn globalMember(obj: str, name: str, line: num): any {
    if obj == "Math" {
      if mathConsts.has(name) { return mathConsts[name] }
      self.fail(line, "Math." + name + " isn't supported", "ts-global")
    }
    if obj == "Number" {
      if name == "MAX_SAFE_INTEGER" { return "9007199254740991" }
      if name == "MIN_SAFE_INTEGER" { return "-9007199254740991" }
      if name == "EPSILON" { return "2.220446049250313e-16" }
      if name == "MAX_VALUE" { return "1.7976931348623157e308" }
      if name == "MIN_VALUE" { return "5e-324" }
      if name == "POSITIVE_INFINITY" { return "(1 / 0)" }
      if name == "NEGATIVE_INFINITY" { return "(-1 / 0)" }
      if name == "NaN" { return "(0 / 0)" }
    }
    return nil
  }
  fn globalCall(obj: str, name: str, args: list, line: num): any {
    var a = self.args(args)
    if self.convert && !self.hasSpread(args) {
      var n = len(args)
      if obj == "Math" {
        if name == "round" && n == 1 { return "floor(" + a + " + 0.5)" }
        if name == "ceil" && n == 1 { return "-floor(-" + wrap(a) + ")" }
        if name == "trunc" && n == 1 { return "int(" + a + ")" }
        if (name == "abs" || name == "sign") && n == 1 { self.stdUsed["math"] = true return "math." + name + "(" + a + ")" }
        if (name == "max" || name == "min") && n == 2 { self.stdUsed["math"] = true return "math." + name + "(" + a + ")" }
        if (name == "max" || name == "min") && n > 2 { self.stdUsed["lists"] = true return "lists." + name + "([" + a + "])" }
        if name == "pow" && n == 2 { return "(" + self.expr(args[0]) + " ** " + self.expr(args[1]) + ")" }
      }
      if obj == "JSON" && name == "stringify" && n == 1 { return "json(" + a + ")" }
      if obj == "JSON" && name == "parse" && n == 1 { return "parseJson(" + a + ")" }
      if obj == "console" && !self.keepLog && (name == "error" || name == "warn") && n == 1 && isStr(self.ty(args[0])) { return "printErr(" + a + ")" }
      if obj == "console" && !self.keepLog && (name == "log" || name == "info" || name == "debug") {
        for x in args { var tx = self.ty(x) if !((isStr(tx) || isNum(tx) || tx.t == "bool")) { self.note(line, "print: fut writes nil, lists and maps unlike console.log") break } }
        return "print(" + a + ")"
      }
    }
    if obj == "Math" {
      if mathFns.has(name) { return mathFns[name] + "(" + a + ")" }
      if name == "random" { return "random()" }
      self.fail(line, "Math." + name + " isn't supported", "ts-global")
    }
    if obj == "console" {
      if name == "log" || name == "info" || name == "debug" { return "js.log(" + a + ")" }
      if name == "error" || name == "warn" || name == "trace" { return "js.logErr(" + a + ")" }
      self.fail(line, "console." + name + " isn't supported", "ts-global")
    }
    if obj == "JSON" {
      if name == "stringify" { return "js.stringify(" + a + ")" }
      if name == "parse" { return "js.parse(" + a + ")" }
    }
    if obj == "Object" {
      if name == "keys" || name == "values" || name == "entries" || name == "assign" || name == "fromEntries" { return "js." + name + "(" + a + ")" }
      if name == "freeze" || name == "seal" { return a }
      if name == "hasOwn" { return "js.has(" + a + ")" }
      self.fail(line, "Object." + name + " isn't supported", "ts-global")
    }
    if obj == "Array" {
      if name == "isArray" { return "js.isArray(" + a + ")" }
      if name == "from" { return "js.from(" + a + ")" }
      if name == "of" { return "[" + a + "]" }
    }
    if obj == "Number" {
      if name == "isInteger" || name == "isFinite" || name == "isNaN" || name == "isSafeInteger" || name == "parseFloat" || name == "parseInt" { return "js." + name + "(" + a + ")" }
    }
    if obj == "String" && name == "fromCharCode" { return "js.fromCharCode(" + a + ")" }
    if obj == "String" && name == "fromCodePoint" { return "js.fromCharCode(" + a + ")" }
    if obj == "Date" && name == "now" { return "floor(time() * 1000)" }
    if obj == "Atomics" && name == "wait" && len(args) == 4 { return "js.sleepMs(" + self.expr(args[3]) + ")" }
    if obj == "Buffer" {
      if name == "from" || name == "concat" || name == "alloc" || name == "byteLength" { return "js.buffer" + strings.upper(name.slice(0, 1)) + name.slice(1, name.len()) + "(" + a + ")" }
      if name == "isBuffer" { return "js.isBytes(" + a + ")" }
      self.fail(line, "Buffer." + name + " isn't supported", "ts-global")
    }
    if obj == "performance" && name == "now" { return "(clock() * 1000)" }
    if obj == "Promise" {
      if name == "resolve" || name == "reject" || name == "all" || name == "allSettled" || name == "race" || name == "any" { return "js.promise" + strings.upper(name.slice(0, 1)) + name.slice(1, name.len()) + "(" + a + ")" }
      if name == "withResolvers" { return "js.withResolvers()" }
    }
    if obj == "AbortSignal" && (name == "timeout" || name == "any" || name == "abort") { return "js.abortSignal" + strings.upper(name.slice(0, 1)) + name.slice(1, name.len()) + "(" + a + ")" }
    if obj == "Response" && name == "json" { return "js.responseJson(" + a + ")" }
    if obj == "URL" && name == "canParse" { return "js.urlCanParse(" + a + ")" }
    if obj == "Promise" || obj == "Reflect" || obj == "Symbol" { self.fail(line, obj + "." + name + " isn't supported", "ts-global") }
    return nil
  }
  fn globalFn(name: str, args: list, line: num): any {
    var a = self.args(args)
    if self.convert && len(args) == 1 {
      var tx = self.ty(args[0])
      if name == "String" {
        if isStr(tx) { return a }
        if tx.t == "inst" { return "js.string(" + a + ")" }  // (its toString())
        if !(isNum(tx) || tx.t == "bool") { self.note(line, "str(): fut writes nil, lists and maps unlike JS") }
        return "str(" + a + ")"
      }
      if name == "Boolean" { return self.condOf(args[0], a) }
    }
    if name == "String" { return "js.string(" + a + ")" }
    if name == "Number" { return "js.toNumber(" + a + ")" }
    if name == "Boolean" { return "js.truthy(" + a + ")" }
    if name == "parseInt" || name == "parseFloat" { return "js." + name + "(" + a + ")" }
    if name == "isNaN" { return "js.isNaN(js.toNumber(" + a + "))" }
    if name == "isFinite" { return "js.isFinite(js.toNumber(" + a + "))" }
    if name == "Array" { return "js.newArray(" + a + ")" }
    if listHas(webFns, name) { return "js." + (name == "fetch" ? "fetch_" : name) + "(" + a + ")" }
    if name == "require" || name == "eval" { self.fail(line, name + "() isn't supported", "ts-global") }
    return nil
  }

  // ---- static types (what TS says, else what the code shows)
  fn ty(e: map): map {
    if e.has("ty") { return e.ty }
    var t = self.infer(e)
    if (e.k == "Member" || e.k == "Index" || e.k == "Call") && deepestOptional(e) != nil { t = undefinedOr(t) }  // a?.b: undefined when a is
    e.ty = t
    return t
  }
  fn infer(e: map): map {
    var k = e.k
    if k == "Raw" { return e.type }
    if k == "Num" { return NUM }
    if k == "Str" || k == "Tpl" { return STR }
    if k == "Bool" { return BOOL }
    if k == "Null" { return NIL }
    if k == "Paren" || k == "NonNull" { return self.ty(e.e) }
    if k == "Await" { var t = self.ty(e.e) return t.t == "inst" && t.name == "Promise" ? t.of : t }
    if k == "As" { return e.type != nil ? self.tsType(e.type) : self.ty(e.e) }
    if k == "Arr" {
      var el = nil
      for x in e.items {
        if x == nil || x.k == "Spread" { el = ANY break }
        var t = self.ty(x)
        if el == nil { el = t } else if el.t != t.t { el = ANY }
      }
      return listOf(el ?? ANY)
    }
    if k == "Obj" { return MAP }
    if k == "Fn" { return {t: "fn", ret: e.ret != nil ? self.tsType(e.ret) : e.async ? {t: "inst", name: "Promise", of: ANY} : ANY} }
    if k == "Ident" {
      if e.has("ref") { var b = e.ref if b.type != nil { return b.type } if b.kind == "class" { return {t: "class", name: e.name} } if b.kind == "fn" { return FN } return ANY }
      if e.name == "undefined" { return UNDEF }
      if e.name == "NaN" || e.name == "Infinity" { return NUM }
      return ANY
    }
    if k == "This" { return self.cls != nil ? instOf(self.cls.name) : ANY }
    if k == "Unary" {
      if e.op == "!" || e.op == "delete" { return BOOL }
      if e.op == "typeof" { return STR }
      if e.op == "void" { return UNDEF }
      return NUM
    }
    if k == "Update" { return NUM }
    if k == "Bin" {
      var op = e.op
      if op == "===" || op == "!==" || op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=" || op == "instanceof" || op == "in" { return BOOL }
      if op == "+" {
        var a = self.ty(e.a)
        var b = self.ty(e.b)
        if isNum(a) && isNum(b) { return NUM }
        if isStr(a) || isStr(b) { return STR }
        return ANY
      }
      return NUM
    }
    if k == "Logic" {
      var a = self.ty(e.a)
      var b = self.ty(e.b)
      if e.op == "??" { if a.t == b.t { return b } return a.t == "nil" ? b : ANY }
      if a.t == b.t && a.t == "bool" { return BOOL }
      if e.op == "||" && a.t == b.t { return b }
      return ANY
    }
    if k == "Cond" {
      var a = self.ty(e.then)
      var b = self.ty(e.else)
      if a.t == b.t { return a }
      if a.t == "nil" { return a.has("undef") ? undefinedOr(b) : optional(b) }
      if b.t == "nil" { return b.has("undef") ? undefinedOr(a) : optional(a) }
      return ANY
    }
    if k == "Member" {
      var name = e.name
      if e.e.k == "Ident" && !e.e.has("ref") && !self.imports.has(e.e.name) && (e.e.name == "Math" || e.e.name == "Number") { return NUM }
      var t = self.ty(e.e)
      if name == "length" && (t.t == "list" || t.t == "str" || t.t == "any") { return NUM }
      if t.t == "inst" { return self.fieldType(t.name, name) }
      if t.t == "obj" { return self.memberType(t, name) }
      return ANY
    }
    if k == "Index" {
      var t = self.ty(e.e)
      if t.t == "list" && t.has("el") { return t.el }
      if t.t == "str" { return STR }
      if t.t == "obj" && t.has("index") { return t.index }
      return ANY
    }
    if k == "New" {
      var c = e.callee
      if c.k == "Ident" {
        if !c.has("ref") && !self.imports.has(c.name) {
          if c.name == "Map" || c.name == "Set" || c.name == "Error" || c.name == "TypeError" || c.name == "RangeError" { return instOf(c.name) }
          if c.name == "Array" { return listOf(ANY) }
        }
        return instOf(c.name)
      }
      if c.k == "Member" { return instOf(c.name) }
      return ANY
    }
    if k == "Call" { return self.callType(e) }
    return ANY
  }
  fn callType(e: map): map {
    var c = e.callee
    if c.k == "Ident" {
      if !c.has("ref") && !self.imports.has(c.name) {
        var n = c.name
        if n == "String" { return STR }
        if n == "Number" || n == "parseInt" || n == "parseFloat" { return NUM }
        if n == "Boolean" || n == "isNaN" || n == "isFinite" { return BOOL }
      }
      if c.has("ref") && c.ref.kind == "fn" { return self.fnResult(c.name) }
      return ANY
    }
    if c.k == "Member" {
      var o = c.e
      var name = c.name
      if o.k == "Ident" && !o.has("ref") && !self.imports.has(o.name) {
        if o.name == "Math" { return NUM }
        if o.name == "JSON" { return name == "stringify" ? STR : ANY }
        if o.name == "Object" { return name == "keys" || name == "values" || name == "entries" ? listOf(name == "keys" ? STR : ANY) : ANY }
        if o.name == "Array" { return name == "isArray" ? BOOL : listOf(ANY) }
        if o.name == "Number" { return name == "parseFloat" || name == "parseInt" ? NUM : BOOL }
        if o.name == "String" { return STR }
        if o.name == "Date" || o.name == "performance" { return NUM }
      }
      var sh = self.shimOf(o)
      if sh != nil { return {t: "inst", name: shims[sh].cls, shim: sh} }
      if o.k == "Ident" && o.has("ref") && o.ref.kind == "class" { return self.staticResult(o.name, name) }
      if o.k == "Super" && self.cls != nil && self.parentOf(self.cls) != nil { return self.methodResult(self.parentOf(self.cls).name, name) }
      if name == "toFixed" { return STR }
      var t = self.ty(o)
      if t.t == "str" {
        if name == "length" || name == "indexOf" || name == "lastIndexOf" || name == "charCodeAt" || name == "codePointAt" || name == "localeCompare" || name == "search" { return NUM }
        if name == "split" { return listOf(STR) }
        if name == "match" { return ANY }
        if name == "matchAll" { return listOf(ANY) }
        if name == "includes" || name == "startsWith" || name == "endsWith" { return BOOL }
        return STR
      }
      if t.t == "num" && (name == "toFixed" || name == "toString") { return STR }
      if t.t == "list" {
        var cb = len(e.args) > 0 && e.args[0].k == "Fn" ? e.args[0] : nil
        if cb != nil && t.has("el") { self.typeCallback(cb, t.el) }
        if name == "map" && cb != nil && cb.body.has("expr") { return listOf(self.ty(cb.body.body[0].e)) }
        if name == "map" || name == "flatMap" { return listOf(ANY) }
        if name == "filter" || name == "slice" || name == "concat" || name == "reverse" || name == "sort" || name == "splice" || name == "fill" { return listOf(t.has("el") ? t.el : ANY) }
        if name == "join" { return STR }
        if name == "indexOf" || name == "lastIndexOf" || name == "findIndex" || name == "findLastIndex" || name == "push" || name == "unshift" { return NUM }
        if name == "includes" || name == "some" || name == "every" { return BOOL }
        if name == "find" || name == "findLast" || name == "pop" || name == "shift" || name == "at" { return t.has("el") ? undefinedOr(t.el) : ANY }
        return ANY
      }
      if t.t == "inst" && t.has("shim") { return listHas(shims[t.shim].results, name) ? ANY : t }
      if t.t == "inst" { return self.methodResult(t.name, name) }
    }
    return ANY
  }
  fn fnResult(name: str): map {
    for st in self.mod.tree.body {
      var s = st.k == "Export" ? st.d : st
      if s.k == "FnDecl" && s.name == name { return s.ret != nil ? self.tsType(s.ret) : ANY }
    }
    return ANY
  }
  fn methodResult(cls: str, name: str): map {
    if cls == "Map" { return name == "has" || name == "delete" ? BOOL : name == "keys" || name == "values" || name == "entries" ? listOf(ANY) : ANY }
    if cls == "Promise" { return {t: "inst", name: "Promise", of: ANY} }
    if cls == "Response" && (name == "text" || name == "json" || name == "arrayBuffer" || name == "bytes") { return {t: "inst", name: "Promise", of: name == "text" ? STR : ANY} }
    if cls == "Set" { return name == "has" || name == "delete" ? BOOL : name == "values" || name == "keys" ? listOf(ANY) : ANY }
    var c = self.proj.classes.has(cls) ? self.proj.classes[cls] : nil
    while c != nil {
      for m in c.members { if (m.k == "Method" || m.k == "Abstract") && !m.static && m.key.k == "Name" && m.key.v == name { return m.ret != nil ? self.tsType(m.ret) : ANY } }
      c = self.parentOf(c)
    }
    return ANY
  }
  fn staticResult(cls: str, name: str): map {
    var c = self.proj.classes.has(cls) ? self.proj.classes[cls] : nil
    if c == nil { return ANY }
    for m in c.members { if m.k == "Method" && m.static && m.key.k == "Name" && m.key.v == name { return m.ret != nil ? self.tsType(m.ret) : ANY } }
    return ANY
  }
  fn fieldType(cls: str, name: str): map {
    if (cls == "Map" || cls == "Set") && name == "size" { return NUM }
    if (cls == "Error" || cls == "TypeError" || cls == "RangeError") && (name == "message" || name == "name") { return STR }
    var c = self.proj.classes.has(cls) ? self.proj.classes[cls] : nil
    while c != nil {
      for m in c.members {
        if m.k == "Field" && !m.static && m.key.k == "Name" && m.key.v == name { return m.type != nil ? (m.optional ? undefinedOr(self.tsType(m.type)) : self.tsType(m.type)) : m.value != nil ? self.ty(m.value) : ANY }
        if m.k == "Getter" && m.key.k == "Name" && m.key.v == name { return m.ret != nil ? self.tsType(m.ret) : ANY }
        if m.k == "Ctor" { for p in m.params { if p.access != nil && p.target.name == name && p.type != nil { return self.tsType(p.type) } } }
      }
      c = self.parentOf(c)
    }
    return ANY
  }
  fn memberType(t: map, name: str): map {
    if !t.has("members") { return ANY }
    for m in t.members {
      if m.has("name") && m.name == name {
        var save = [self.typesInScope, self.typeMod]
        if t.has("scope") { self.typesInScope = t.scope }
        if t.has("mod") { self.typeMod = t.mod }
        var r = m.optional ? undefinedOr(self.tsType(m.type)) : self.tsType(m.type)
        self.typesInScope = save[0]
        self.typeMod = save[1]
        return r
      }
    }
    return ANY
  }
  // A TS type node as one of ours.
  fn tsType(n: any): map {
    if n == nil { return ANY }
    var k = n.k
    if k == "TKey" {
      var v = n.v
      if v == "number" { return NUM }
      if v == "string" { return STR }
      if v == "boolean" { return BOOL }
      if v == "undefined" || v == "void" { return UNDEF }
      if v == "null" { return NIL }
      if v == "object" { return MAP }
      return ANY
    }
    if k == "TLit" { var t = typeOf(n.v) return t == "number" ? NUM : t == "string" ? STR : BOOL }
    if k == "TArr" { return listOf(self.tsType(n.el)) }
    if k == "TTuple" { return listOf(ANY) }
    if k == "TFn" { return {t: "fn", ret: self.tsType(n.ret)} }
    if k == "TObj" {
      var idx = nil
      for m in n.members { if m.has("index") && m.index { idx = self.tsType(m.type) } }
      return idx != nil ? {t: "obj", members: n.members, index: idx, scope: self.typesInScope, mod: self.typeMod} : {t: "obj", members: n.members, scope: self.typesInScope, mod: self.typeMod}
    }
    if k == "TRecord" { return {t: "obj", members: [], index: self.tsType(n.value)} }
    if k == "TUnion" {
      var base = nil
      var opt = false
      var undef = false
      for x in n.types {
        var t = self.tsType(x)
        undef = undef || t.has("undef")
        if t.t == "nil" { opt = true continue }
        if base == nil { base = t } else if base.t != t.t { base = ANY }
      }
      if base == nil { return undef ? UNDEF : NIL }
      return undef ? undefinedOr(base) : opt ? optional(base) : base
    }
    if k == "TInter" {  // A & B: the fields each object part gives (the rest unknown)
      var ms = []
      for x in n.types {
        var t = self.tsType(x)
        if t.t == "obj" { for m in t.members { ms.push(t.has("scope") && !m.has("scope") ? {name: m.name, optional: m.optional, type: {k: "TScoped", node: m.type, types: t.scope}} : m) } }
      }
      return {t: "obj", members: ms}
    }
    if k == "TScoped" {  // a type named in another module: its names mean what they mean there
      var save = [self.typesInScope, self.typeMod]
      self.typesInScope = n.types
      if n.has("mod") { self.typeMod = n.mod }
      var t = self.tsType(n.node)
      self.typesInScope = save[0]
      self.typeMod = save[1]
      return t
    }
    if k == "TZod" { return self.tsType(self.zodNode(n)) }
    if k == "TRef" {
      var name = n.name
      var zn = self.zodOf(n)
      if zn != nil { return self.tsType(zn) }
      if name == "Array" || name == "ReadonlyArray" { return listOf(len(n.args) > 0 ? self.tsType(n.args[0]) : ANY) }
      if name == "Record" { return {t: "obj", members: [], index: len(n.args) > 1 ? self.tsType(n.args[1]) : ANY} }
      if name == "Map" || name == "Set" || name == "ReadonlyMap" || name == "ReadonlySet" { return instOf(name.has("Map") ? "Map" : "Set") }
      if name == "Promise" || name == "PromiseLike" { return {t: "inst", name: "Promise", of: len(n.args) > 0 ? self.tsType(n.args[0]) : ANY} }
      if name == "Partial" || name == "Readonly" || name == "Required" { return len(n.args) > 0 ? self.tsType(n.args[0]) : ANY }
      if name == "Error" { return instOf("Error") }
      if listHas(webClasses, name) { return instOf(name) }
      if self.proj.classes.has(name) { return instOf(name) }
      if self.typesInScope.has(name) {
        var d = self.typesInScope[name]
        if typeOf(d) == "map" && !d.has("resolving") {
          d.resolving = true
          var t = self.tsType(d)
          d.remove("resolving")
          return t
        }
      }
      return ANY
    }
    return ANY
  }
}

fn isNum(t: map): bool ! { return t.t == "num" && !t.has("opt") }
fn isStr(t: map): bool ! { return t.t == "str" && !t.has("opt") }
fn nonNegative(e: map, t: map): bool {
  if e.k == "Num" { return e.v >= 0 }
  if e.k == "Member" && e.name == "length" { return true }
  return false
}
// Text that is a name or a chain of fields: safe to evaluate twice.
fn simpleText(s: str): bool ! {
  if s == "" { return false }
  for i in 0..s.len() {
    var c = s.byte(i)
    if !((c >= 97 && c <= 122) || (c >= 65 && c <= 90) || (c >= 48 && c <= 57) || c == 95 || c == 46) { return false }
  }
  return true
}
fn validKey(s: str): bool ! {
  if s == "" { return false }
  var c = s.byte(0)
  if !((c >= 97 && c <= 122) || (c >= 65 && c <= 90) || c == 95) { return false }
  for i in 1..s.len() {
    var d = s.byte(i)
    if !((d >= 97 && d <= 122) || (d >= 65 && d <= 90) || (d >= 48 && d <= 57) || d == 95) { return false }
  }
  return true
}
fn wrap(s: str): str ! {
  if simpleText(s) { return s }
  var c = s[0]
  if (c == "(" || c == "[" || c == "\"") && closesAtEnd(s) { return s }
  // name(...) or name[...]: a call or index of a name or field chain binds tighter than any operator
  var i = 0
  while i < s.len() && s[i] != "(" && s[i] != "[" { i += 1 }
  if i > 0 && i < s.len() && simpleText(s.slice(0, i)) && closesAtEnd(s.slice(i, s.len())) { return s }
  return "(" + s + ")"
}
// Does the bracket (or quote) that opens s close at its last character?
fn closesAtEnd(s: str): bool ! {
  var depth = 0
  var inStr = false
  var i = 0
  var n = s.len()
  while i < n {
    var c = s.byte(i)
    if inStr {
      if c == 92 { i += 2 continue }
      if c == 34 { inStr = false if depth == 0 { return i == n - 1 } }
    } else {
      if c == 34 { inStr = true }
      else if c == 40 || c == 91 || c == 123 { depth += 1 }
      else if c == 41 || c == 93 || c == 125 { depth -= 1 if depth == 0 { return i == n - 1 } }
    }
    i += 1
  }
  return false
}
fn literalDefault(e: map): any {
  if e.k == "Num" { return numText(e.v) }
  if e.k == "Str" { return quote(e.v) }
  if e.k == "Bool" { return e.v ? "true" : "false" }
  if e.k == "Null" { return "nil" }
  if e.k == "Ident" && e.name == "undefined" && !e.has("ref") { return "nil" }
  if e.k == "Arr" && len(e.items) == 0 { return "[]" }
  if e.k == "Obj" && len(e.props) == 0 { return "\{\}" }
  if e.k == "Unary" && e.op == "-" && e.e.k == "Num" { return "-" + numText(e.e.v) }
  return nil
}
fn memberName(key: map, line: num, em: Emitter): str {
  if key.k == "Computed" { em.fail(line, "a computed member name isn't supported", "ts-class") }
  return str(key.v)
}
// The names a method assigns as this.x = ...
fn thisAssigns(n: any): map {
  var out = {}
  walk(n, fn(x) {
    if x.k == "Assign" && x.target.k == "Member" && x.target.e.k == "This" { out[x.target.name] = true }
    if x.k == "Update" && x.e.k == "Member" && x.e.e.k == "This" { out[x.e.name] = true }
  })
  return out
}
fn mentionsThis(n: any): bool {
  var found = [false]
  walk(n, fn(x) { if x.k == "This" { found[0] = true } }, true)
  return found[0]
}
// The innermost ?. link of the chain e ends (a Member, Index or Call marked optional), or nil.
fn deepestOptional(e: map): any {
  var found = nil
  var n = e
  while true {
    var k = n.k
    if (k == "Member" || k == "Index" || k == "Call") && n.optional { found = n }
    if k == "Member" || k == "Index" || k == "NonNull" { n = n.e }
    else if k == "Call" { n = n.callee }
    else { break }
  }
  return found
}
fn listHas(l: list, x: any): bool ! {
  for y in l { if y == x { return true } }
  return false
}
// Does n assign (outside the functions in it)?
fn hasAssign(n: any): bool {
  var found = [false]
  walk(n, fn(x) { if x.k == "Assign" { found[0] = true } }, true)
  return found[0]
}
// Calls f on each node under n (stopping at non-arrow functions when skipFns).
fn walk(n: any, f: fn, skipFns?: bool) {
  if n == nil { return }
  var t = typeOf(n)
  if t == "list" { for x in n { walk(x, f, skipFns) } return }
  if t != "map" { return }
  if n.has("k") {
    if skipFns && (n.k == "Fn" && !n.arrow || n.k == "FnDecl" || n.k == "ClassDecl" || n.k == "ClassExpr") { return }
    f(n)
  }
  for k in n.keys() {
    if k == "ty" || k == "ref" || k == "binding" || k == "scope" || k == "type" || k == "ret" { continue }
    var v = n[k]
    var vt = typeOf(v)
    if vt == "map" || vt == "list" { walk(v, f, skipFns) }
  }
}
// Does expression n assign anything (=, op=, ++, --), not counting inside functions?
fn changes(n: any): bool {
  var found = [false]
  walk(n, fn(x) { if x.k == "Assign" || x.k == "Update" { found[0] = true } }, true)
  return found[0]
}
// Is name assigned in n (not counting nested functions' own locals)?
fn assigns(n: any, name: str): bool {
  var found = [false]
  walk(n, fn(x) {
    if x.k == "Assign" && x.target.k == "Ident" && x.target.name == name { found[0] = true }
    if x.k == "Update" && x.e.k == "Ident" && x.e.name == name { found[0] = true }
  })
  return found[0]
}
// Might n change the list named name's length (a call of a method on it, an assignment, or passing it on)?
fn mutates(n: any, name: str): bool {
  var found = [false]
  walk(n, fn(x) {
    if x.k == "Call" {
      if x.callee.k == "Member" && x.callee.e.k == "Ident" && x.callee.e.name == name && !readOnly.has(x.callee.name) { found[0] = true }
      for a in x.args { if a.k == "Ident" && a.name == name { found[0] = true } }
    }
    if x.k == "Assign" && x.target.k == "Ident" && x.target.name == name { found[0] = true }
    if x.k == "Assign" && x.target.k == "Member" && x.target.e.k == "Ident" && x.target.e.name == name { found[0] = true }
  })
  return found[0]
}
var readOnly = {"indexOf": true, "includes": true, "slice": true, "join": true, "at": true, "map": true, "filter": true,
  "forEach": true, "some": true, "every": true, "find": true, "findIndex": true, "reduce": true, "concat": true, "charAt": true,
  "charCodeAt": true, "startsWith": true, "endsWith": true, "substring": true, "split": true, "trim": true}
// Does the statement contain a continue for the loop being emitted (unlabeled at this depth, or labeled label)?
fn continues(n: any, label: any, depth: num): bool {
  if n == nil { return false }
  var t = typeOf(n)
  if t == "list" { for x in n { if continues(x, label, depth) { return true } } return false }
  if t != "map" || !n.has("k") { return false }
  var k = n.k
  if k == "Continue" { return n.label == nil ? depth == 0 : n.label == label }
  if k == "Fn" || k == "FnDecl" || k == "ClassDecl" { return false }
  var loop = k == "While" || k == "DoWhile" || k == "For" || k == "ForOf" || k == "ForIn"
  for key in ["body", "then", "else", "handler", "fin", "cases"] {
    if n.has(key) {
      var v = n[key]
      if key == "cases" { for c in v { if continues(c.body, label, depth) { return true } } }
      else if continues(v, label, loop ? depth + 1 : depth) { return true }
    }
  }
  return false
}
// Does n contain a break that leaves the switch (unlabeled, outside any inner loop or switch)?
fn breaks(n: any, depth: num): bool {
  if n == nil { return false }
  var t = typeOf(n)
  if t == "list" { for x in n { if breaks(x, depth) { return true } } return false }
  if t != "map" || !n.has("k") { return false }
  var k = n.k
  if k == "Break" { return n.label == nil && depth == 0 }
  if k == "Fn" || k == "FnDecl" || k == "ClassDecl" { return false }
  var inner = k == "While" || k == "DoWhile" || k == "For" || k == "ForOf" || k == "ForIn" || k == "Switch"
  for key in ["body", "then", "else", "handler", "fin", "cases"] {
    if n.has(key) {
      var v = n[key]
      if key == "cases" { for c in v { if breaks(c.body, depth + 1) { return true } } }
      else if breaks(v, inner ? depth + 1 : depth) { return true }
    }
  }
  return false
}
// Does a case's last statement leave it (so it can't fall through)?
fn ends(s: map): bool {
  var k = s.k
  if k == "Break" || k == "Return" || k == "Throw" || k == "Continue" { return true }
  if k == "Block" { return len(s.body) > 0 && ends(s.body[len(s.body) - 1]) }
  if k == "If" { return s.else != nil && ends(s.then) && ends(s.else) }
  if k == "Try" { return (s.fin != nil && ends(s.fin)) || (ends(s.body) && (s.handler == nil || ends(s.handler))) }
  return false
}

var mathConsts = {"PI": "3.141592653589793", "E": "2.718281828459045", "LN2": "0.6931471805599453", "LN10": "2.302585092994046",
  "LOG2E": "1.4426950408889634", "LOG10E": "0.4342944819032518", "SQRT2": "1.4142135623730951", "SQRT1_2": "0.7071067811865476"}
var mathFns = {"floor": "floor", "sqrt": "sqrt", "abs": "js.abs", "ceil": "js.ceil", "round": "js.round", "trunc": "js.trunc",
  "sign": "js.sign", "max": "js.max", "min": "js.min", "pow": "js.pow", "sin": "js.sin", "cos": "js.cos", "tan": "js.tan",
  "asin": "js.asin", "acos": "js.acos", "atan": "js.atan", "atan2": "js.atan2", "exp": "js.exp", "log": "js.log_",
  "log2": "js.log2", "log10": "js.log10", "cbrt": "js.cbrt", "hypot": "js.hypot"}
// npm packages done in fut (tools/ts/shims/<name>.fut): the import names that mean the module itself, the class its
// builders make (a call on the namespace gives one; its methods give one back except those listed), and its
// methods that share a name with a str or list method (on an untyped value: whichever it is, at run time).
// file: the shim's file name when it isn't the package's (Node's modules, a package's subpaths); a default import
// is the module itself.
var shims = {"zod": {names: ["z"], cls: "Schema", results: ["parse", "safeParse", "parseAsync", "safeParseAsync", "meta", "isOptional", "isNullable", "unwrap"],
  shared: ["trim", "toLowerCase", "toUpperCase", "includes", "startsWith", "endsWith"]}}
for m in ["fs", "path", "os", "child_process", "crypto", "util"] {
  var entry = {names: [], cls: nil, results: [], shared: [], file: "node_" + m}
  shims["node:" + m] = entry
  shims[m] = entry
}
shims["qrcode-terminal"] = {names: [], cls: nil, results: [], shared: [], file: "qrcode_terminal"}
shims["sharp"] = {names: [], cls: "Sharp", results: ["toBuffer", "metadata"], shared: [], default: "sharp"}  // default: the module's fn a default import is
for sub in ["server/mcp.js", "server/stdio.js"] { shims["@modelcontextprotocol/sdk/" + sub] = {names: [], cls: nil, results: [], shared: [], file: "mcp"} }
// The file (in tools/ts/shims, and out/_shims) of the shim for package name.
pub fn isShim(name: str): bool { return shims.has(name) }
pub fn shimFile(name: str): str { return shims[name].has("file") ? shims[name].file : name }
var strMethods = {"charAt": "charAt", "charCodeAt": "charCodeAt", "codePointAt": "codePointAt", "indexOf": "indexOf",
  "lastIndexOf": "lastIndexOf", "includes": "includes", "startsWith": "startsWith", "endsWith": "endsWith", "slice": "slice",
  "substring": "substring", "substr": "substr", "toUpperCase": "toUpperCase", "toLowerCase": "toLowerCase", "trim": "trim",
  "trimStart": "trimStart", "trimEnd": "trimEnd", "split": "split", "padStart": "padStart", "padEnd": "padEnd",
  "repeat": "repeat", "replace": "replace", "replaceAll": "replaceAll", "at": "at", "concat": "concat",
  "localeCompare": "localeCompare", "match": "match", "matchAll": "matchAll", "search": "search", "toLocaleUpperCase": "toUpperCase", "toLocaleLowerCase": "toLowerCase", "normalize": "normalize"}
var listMethods = {"push": "push", "pop": "pop", "shift": "shift", "unshift": "unshift", "splice": "splice", "slice": "slice",
  "concat": "concat", "join": "join", "reverse": "reverse", "sort": "sort", "indexOf": "indexOf", "lastIndexOf": "lastIndexOf",
  "includes": "includes", "map": "map", "filter": "filter", "forEach": "forEach", "find": "find", "findIndex": "findIndex",
  "findLast": "findLast", "findLastIndex": "findLastIndex", "some": "some", "every": "every", "reduce": "reduce",
  "reduceRight": "reduceRight", "flat": "flat", "flatMap": "flatMap", "fill": "fill", "at": "at", "entries": "entries",
  "keys": "keys", "values": "values"}

// The fut text of one module (tree, at path in proj).
pub fn emit(proj: Project, mod: Module, file: str, convert?: bool, keepLog?: bool): str {
  var em = Emitter(proj, mod, file)
  em.convert = convert == true
  em.keepLog = keepLog == true
  var text = em.module(mod.tree)
  return em.convert ? annotate(text, mod.tree.comments ?? [], em.notes) : text
}

// convert mode: the source's comments, each on its line (/* */ and /** */ as // lines), and the // js: markers.
fn annotate(text: str, comments: list, notes: map): str {
  var lines = text.split("\n")
  fn put(i: num, c: str) {
    while len(lines) <= i { lines.push("") }
    lines[i] = lines[i].trim() == "" ? c : lines[i] + "  " + c
  }
  for c in comments {
    if !c.block { put(c.line - 1, c.text) continue }
    var parts = c.text.split("\n")
    for j in 0..len(parts) {
      var t = parts[j].trim()
      if strings.startsWith(t, "/**") { t = t.slice(3, t.len()) } else if strings.startsWith(t, "/*") { t = t.slice(2, t.len()) }
      if strings.endsWith(t, "*/") { t = t.slice(0, t.len() - 2) }
      t = t.trim()
      if strings.startsWith(t, "* ") { t = t.slice(2, t.len()) } else if t == "*" { t = "" }
      if t == "" && (j == 0 || j == len(parts) - 1) { continue }
      put(c.line - 1 + j, "// " + t)
    }
  }
  for k in notes.keys() { put(k - 1, "// js: " + notes[k].join("; ")) }
  return lines.join("\n")
}

// Is name used in body[0..i)?
fn usedBefore(body: list, i: num, name: str): bool {
  var found = [false]
  for j in 0..i { walk(body[j], fn(x) { if x.k == "Ident" && x.name == name { found[0] = true } }) }
  return found[0]
}
