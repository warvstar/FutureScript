// TypeScript/JavaScript (ES2022 and TS's type syntax) into a tree of maps. Each node has k (its kind) and line.
// Types are parsed into nodes too (k "T..."), not dropped: the translator reads them. Errors end in [ts-syntax].

import "./lexer.fut" as lx

var assignOps = {"=": true, "+=": true, "-=": true, "*=": true, "/=": true, "%=": true, "**=": true, "<<=": true,
  ">>=": true, ">>>=": true, "&=": true, "|=": true, "^=": true, "&&=": true, "||=": true, "??=": true}

// Binary operators by precedence (higher binds tighter). ?? sits with || (mixing them unparenthesized is an error in JS).
var binPrec = {"??": 1, "||": 2, "&&": 3, "|": 4, "^": 5, "&": 6, "==": 7, "!=": 7, "===": 7, "!==": 7,
  "<": 8, ">": 8, "<=": 8, ">=": 8, "instanceof": 8, "in": 8, "as": 8, "satisfies": 8,
  "<<": 9, ">>": 9, ">>>": 9, "+": 10, "-": 10, "*": 11, "/": 11, "%": 11, "**": 12}

var modifiers = {"public": true, "private": true, "protected": true, "static": true, "readonly": true, "abstract": true,
  "override": true, "declare": true, "async": true, "accessor": true}

pub class Parser {
  var toks: list = []
  var p: num = 0
  var file: str = ""
  var noIn: bool = false  // in a for (...) head: `in` isn't a binary operator
  fn init(toks: list, file: str) {
    self.toks = toks
    self.file = file
  }

  // ---- tokens
  fn tok(): map { return self.toks[self.p] }
  fn ahead(k: num): map {
    var i = self.p + k
    return i < len(self.toks) ? self.toks[i] : self.toks[len(self.toks) - 1]
  }
  fn line(): num { return self.tok().line }
  fn fail(msg: str) {
    var t = self.tok()
    var what = t.t == "eof" ? "the end of the file" : t.t == "str" ? "a string" : t.t == "tpl" ? "a template" : t.t == "num" ? "the number {t.v}" : "'{t.v}'"
    throw "{self.file}:{t.line}: {msg}, at {what} [ts-syntax]"
  }
  fn at(v: str): bool {
    var t = self.tok()
    return (t.t == "op" || t.t == "id") && t.v == v
  }
  fn atOp(v: str): bool { var t = self.tok() return t.t == "op" && t.v == v }
  fn eat(v: str): bool {
    if self.at(v) { self.p += 1 return true }
    return false
  }
  fn expect(v: str): map {
    if !self.at(v) { self.fail("expected '{v}'") }
    var t = self.tok()
    self.p += 1
    return t
  }
  fn isId(): bool { return self.tok().t == "id" }
  fn ident(): str {
    var t = self.tok()
    if t.t != "id" { self.fail("expected a name") }
    self.p += 1
    return t.v
  }
  // A property name: any word (keywords too), a string, a number; or [computed].
  fn propName(): map {
    var t = self.tok()
    if t.t == "id" { self.p += 1 return {k: "Name", v: t.v, line: t.line} }
    if t.t == "str" { self.p += 1 return {k: "Name", v: t.v, line: t.line, quoted: true} }
    if t.t == "num" { self.p += 1 return {k: "Name", v: t.v, line: t.line, number: true} }
    if self.eat("[") {
      var e = self.assign()
      self.expect("]")
      return {k: "Computed", e: e, line: t.line}
    }
    self.fail("expected a property name")
    return {}
  }
  fn semi() {
    if self.eat(";") { return }
    var t = self.tok()
    if t.t == "eof" || t.nl || (t.t == "op" && t.v == "}") { return }
    self.fail("expected ';' or a new line")
  }
  // > tokens that touch make >> >>> >= >>= >>>= (the lexer splits them so a type's <A<B>> closes).
  fn gtOp(): str {
    var t = self.tok()
    if t.t != "op" || t.v != ">" { return "" }
    var op = ">"
    var k = 1
    while true {
      var n = self.ahead(k)
      if n.t != "op" || n.at != t.at + op.len() { break }
      if n.v == ">" && op.find("=") < 0 { op = op + ">" k += 1 }
      else if n.v == "=" && op.find("=") < 0 { op = op + "=" k += 1 break }
      else if n.v == "==" || n.v == "===" { break }
      else { break }
    }
    return op
  }
  fn eatGt(op: str) { self.p += op.len() }  // each > and = of op was a token

  // Runs f; if it throws a syntax error, puts the position back and gives nil.
  fn attempt(f: fn): any {
    var save = self.p
    var saveIn = self.noIn
    try { return f() } catch e {
      if typeOf(e) != "string" || !e.has("[ts-syntax]") { throw e }
      self.p = save
      self.noIn = saveIn
      return nil
    }
  }

  // ---- the file
  fn program(): map {
    var body = []
    while self.tok().t != "eof" { body.push(self.statement()) }
    return {k: "Program", body: body, line: 1}
  }

  // ---- statements
  fn block(): map {
    var l = self.line()
    self.expect("\{")
    var body = []
    while !self.atOp("\}") {
      if self.tok().t == "eof" { self.fail("expected '\}'") }
      body.push(self.statement())
    }
    var end = self.line()
    self.p += 1
    return {k: "Block", body: body, line: l, end: end}
  }
  fn statement(): map {
    var t = self.tok()
    var l = t.line
    if t.t == "op" {
      if t.v == "\{" { return self.block() }
      if t.v == ";" { self.p += 1 return {k: "Empty", line: l} }
      if t.v == "@" { self.fail("decorators aren't supported") }
    }
    if t.t == "id" {
      var v = t.v
      var n = self.ahead(1)
      if n.t == "op" && n.v == ":" && !reserved(v) {
        self.p += 2
        return {k: "Labeled", label: v, body: self.statement(), line: l}
      }
      if v == "var" || v == "const" || (v == "let" && (n.t == "id" || n.v == "[" || n.v == "\{")) {
        if v == "const" && n.t == "id" && n.v == "enum" { self.p += 1 return self.enumDecl(l) }
        var d = self.varDecl()
        self.semi()
        return d
      }
      if v == "function" { return self.function(false, true) }
      if v == "async" && n.t == "id" && n.v == "function" && !n.nl { self.p += 1 return self.function(true, true) }
      if v == "class" { return self.classDecl(false) }
      if v == "abstract" && n.t == "id" && n.v == "class" { self.p += 1 return self.classDecl(false) }
      if v == "if" { return self.ifStmt() }
      if v == "for" { return self.forStmt() }
      if v == "while" {
        self.p += 1
        self.expect("(")
        var test = self.expression()
        self.expect(")")
        return {k: "While", test: test, body: self.statement(), line: l}
      }
      if v == "do" {
        self.p += 1
        var body = self.statement()
        self.expect("while")
        self.expect("(")
        var test = self.expression()
        self.expect(")")
        self.eat(";")
        return {k: "DoWhile", test: test, body: body, line: l}
      }
      if v == "return" {
        self.p += 1
        var e = nil
        if !self.endsHere() { e = self.expression() }
        self.semi()
        return {k: "Return", e: e, line: l}
      }
      if v == "break" || v == "continue" {
        self.p += 1
        var label = nil
        if self.isId() && !self.tok().nl { label = self.ident() }
        self.semi()
        return {k: v == "break" ? "Break" : "Continue", label: label, line: l}
      }
      if v == "throw" {
        self.p += 1
        var e = self.expression()
        self.semi()
        return {k: "Throw", e: e, line: l}
      }
      if v == "try" { return self.tryStmt() }
      if v == "switch" { return self.switchStmt() }
      if v == "import" && !(n.t == "op" && (n.v == "(" || n.v == ".")) { return self.importDecl() }
      if v == "export" { return self.exportDecl() }
      if v == "interface" && n.t == "id" && !n.nl { return self.interfaceDecl() }
      if v == "type" && n.t == "id" && !n.nl && (self.ahead(2).v == "=" || self.ahead(2).v == "<") { return self.typeAlias() }
      if v == "enum" && n.t == "id" { return self.enumDecl(l) }
      if v == "declare" && n.t == "id" && !n.nl {
        self.p += 1
        var d = self.statement()
        return {k: "Declare", d: d, line: l}
      }
      if (v == "namespace" || v == "module") && (n.t == "id" || n.t == "str") && !n.nl { self.fail("namespaces aren't supported (use modules)") }
      if v == "with" { self.fail("with isn't supported") }
    }
    var e = self.expression()
    self.semi()
    return {k: "Expr", e: e, line: l}
  }
  fn endsHere(): bool {
    var t = self.tok()
    return t.t == "eof" || t.nl || (t.t == "op" && (t.v == ";" || t.v == "\}"))
  }
  fn varDecl(): map {
    var t = self.tok()
    var kind = t.v
    self.p += 1
    var decls = []
    while true {
      var l = self.line()
      var target = self.bindingTarget()
      var ty = nil
      if self.eat("!") { }
      if self.eat(":") { ty = self.type() }
      var init = nil
      if self.eat("=") { init = self.assign() }
      decls.push({target: target, type: ty, init: init, line: l})
      if !self.eat(",") { break }
    }
    return {k: "Var", kind: kind, decls: decls, line: t.line}
  }
  // A name, or a [..] / {..} destructuring pattern.
  fn bindingTarget(): map {
    var t = self.tok()
    var l = t.line
    if self.eat("[") {
      var items = []
      while !self.atOp("]") {
        if self.atOp(",") { self.p += 1 items.push(nil) continue }
        if self.eat("...") { items.push({k: "Rest", target: self.bindingTarget(), line: l}) }
        else { items.push(self.bindingElement()) }
        if !self.atOp("]") { self.expect(",") }
      }
      self.p += 1
      return {k: "ArrPat", items: items, line: l}
    }
    if self.eat("\{") {
      var props = []
      var rest = nil
      while !self.atOp("\}") {
        if self.eat("...") { rest = self.bindingTarget() }
        else {
          var key = self.propName()
          var value = nil
          if self.eat(":") { value = self.bindingElement() }
          else {
            if key.k != "Name" { self.fail("expected ':'") }
            value = {k: "Ident", name: key.v, line: key.line}
            if self.eat("=") { value = {k: "Default", target: value, e: self.assign(), line: key.line} }
          }
          props.push({key: key, value: value})
        }
        if !self.atOp("\}") { self.expect(",") }
      }
      self.p += 1
      return {k: "ObjPat", props: props, rest: rest, line: l}
    }
    return {k: "Ident", name: self.ident(), line: l}
  }
  fn bindingElement(): map {
    var l = self.line()
    var target = self.bindingTarget()
    if self.eat("=") { return {k: "Default", target: target, e: self.assign(), line: l} }
    return target
  }
  fn ifStmt(): map {
    var l = self.line()
    self.p += 1
    self.expect("(")
    var test = self.expression()
    self.expect(")")
    var then = self.statement()
    var els = nil
    if self.eat("else") { els = self.statement() }
    return {k: "If", test: test, then: then, else: els, line: l}
  }
  fn forStmt(): map {
    var l = self.line()
    self.p += 1
    var wait = self.eat("await")
    self.expect("(")
    var init = nil
    if !self.atOp(";") {
      self.noIn = true
      var t = self.tok()
      if t.t == "id" && (t.v == "var" || t.v == "const" || (t.v == "let" && (self.ahead(1).t == "id" || self.ahead(1).v == "[" || self.ahead(1).v == "\{"))) {
        init = self.varDecl()
      } else { init = {k: "Expr", e: self.expression(), line: l} }
      self.noIn = false
      if self.at("of") || self.at("in") {
        var of = self.tok().v == "of"
        self.p += 1
        var right = of ? self.assign() : self.expression()
        self.expect(")")
        var body = self.statement()
        if wait && !of { self.fail("for await ... in isn't JavaScript") }
        return {k: of ? "ForOf" : "ForIn", left: init, right: right, body: body, line: l, await: wait}
      }
    }
    self.expect(";")
    var test = self.atOp(";") ? nil : self.expression()
    self.expect(";")
    var update = self.atOp(")") ? nil : self.expression()
    self.expect(")")
    return {k: "For", init: init, test: test, update: update, body: self.statement(), line: l}
  }
  fn tryStmt(): map {
    var l = self.line()
    self.p += 1
    var body = self.block()
    var param = nil
    var handler = nil
    var fin = nil
    if self.eat("catch") {
      if self.eat("(") {
        param = self.bindingTarget()
        if self.eat(":") { self.type() }
        self.expect(")")
      }
      handler = self.block()
    }
    if self.eat("finally") { fin = self.block() }
    if handler == nil && fin == nil { self.fail("try needs catch or finally") }
    return {k: "Try", body: body, param: param, handler: handler, fin: fin, line: l}
  }
  fn switchStmt(): map {
    var l = self.line()
    self.p += 1
    self.expect("(")
    var disc = self.expression()
    self.expect(")")
    self.expect("\{")
    var cases = []
    while !self.atOp("\}") {
      var cl = self.line()
      var test = nil
      if self.eat("default") { } else {
        self.expect("case")
        test = self.expression()
      }
      self.expect(":")
      var body = []
      while !self.at("case") && !self.at("default") && !self.atOp("\}") { body.push(self.statement()) }
      cases.push({test: test, body: body, line: cl})
    }
    var end = self.line()
    self.p += 1
    return {k: "Switch", disc: disc, cases: cases, line: l, end: end}
  }

  // ---- functions and classes
  fn function(async: bool, decl: bool): map {
    var l = self.line()
    self.expect("function")
    var gen = self.eat("*")
    var name = nil
    if self.isId() && !self.atOp("(") { name = self.ident() }
    if decl && name == nil { self.fail("a function declaration needs a name") }
    self.typeParams()
    var params = self.params()
    var ret = nil
    if self.eat(":") { ret = self.returnType() }
    if !self.atOp("\{") {  // an overload's signature
      self.semi()
      return {k: "Overload", name: name, line: l}
    }
    var body = self.block()
    return {k: decl ? "FnDecl" : "Fn", name: name, params: params, ret: ret, body: body, async: async, gen: gen, arrow: false, line: l}
  }
  fn params(): list {
    self.expect("(")
    var ps = []
    while !self.atOp(")") {
      var l = self.line()
      var access = nil
      while self.isId() && modifiers.has(self.tok().v) && (self.ahead(1).t == "id" || self.ahead(1).v == "[" || self.ahead(1).v == "\{") {
        var m = self.ident()
        if m != "readonly" && m != "override" { access = m }
        if m == "readonly" && access == nil { access = "public" }
      }
      if self.at("this") && (self.ahead(1).v == ":") { self.p += 2 self.type() if !self.atOp(")") { self.expect(",") } continue }
      var rest = self.eat("...")
      var target = self.bindingTarget()
      var optional = self.eat("?")
      var ty = nil
      if self.eat(":") { ty = self.type() }
      var def = nil
      if self.eat("=") { def = self.assign() }
      ps.push({target: target, type: ty, default: def, rest: rest, optional: optional, access: access, line: l})
      if !self.atOp(")") { self.expect(",") }
    }
    self.p += 1
    return ps
  }
  fn returnType(): map {
    // x is T / asserts x is T / asserts x: the guard's type is bool or void to us
    if self.at("asserts") && self.ahead(1).t == "id" && !self.ahead(1).nl {
      self.p += 2
      if self.eat("is") { self.type() }
      return {k: "TKey", v: "void", line: self.line()}
    }
    if self.isId() && self.ahead(1).t == "id" && self.ahead(1).v == "is" && !self.ahead(1).nl {
      self.p += 2
      self.type()
      return {k: "TKey", v: "boolean", line: self.line()}
    }
    return self.type()
  }
  fn typeParams() {
    if !self.atOp("<") { return }
    self.p += 1
    while true {
      while self.at("const") || self.at("in") || self.at("out") { self.p += 1 }
      self.ident()
      if self.eat("extends") { self.type() }
      if self.eat("=") { self.type() }
      if !self.eat(",") { break }
      if self.gtOp() != "" { break }
    }
    self.closeAngle()
  }
  fn closeAngle() {
    if !self.atOp(">") { self.fail("expected '>'") }
    self.p += 1
  }
  fn classDecl(expr: bool): map {
    var l = self.line()
    self.expect("class")
    var name = nil
    if self.isId() && !self.at("extends") && !self.at("implements") { name = self.ident() }
    if !expr && name == nil { self.fail("a class declaration needs a name") }
    self.typeParams()
    var sup = nil
    if self.eat("extends") {
      sup = self.call(self.primary(), false)
      if self.atOp("<") { self.typeArgs() }
    }
    if self.eat("implements") {
      while true { self.type() if !self.eat(",") { break } }
    }
    var lb = self.line()
    self.expect("\{")
    var members = []
    while !self.atOp("\}") {
      if self.eat(";") { continue }
      var m = self.member()
      if m != nil { members.push(m) }
    }
    var end = self.line()
    self.p += 1
    return {k: expr ? "ClassExpr" : "ClassDecl", name: name, super: sup, members: members, line: l, end: end}
  }
  fn member(): any {
    var l = self.line()
    var mods = {}
    if self.atOp("@") { self.fail("decorators aren't supported") }
    while self.isId() && modifiers.has(self.tok().v) {
      var n = self.ahead(1)
      // a modifier word followed by ( = : ; ? ! or a line break is the member's own name
      if n.t == "op" && (n.v == "(" || n.v == "=" || n.v == ":" || n.v == ";" || n.v == "?" || n.v == "!" || n.v == "<" || n.v == "\}") { break }
      if n.nl && self.tok().v != "static" { break }
      mods[self.ident()] = true
    }
    if mods.has("static") && self.atOp("\{") { self.fail("static blocks aren't supported") }
    var kind = "method"
    var gen = self.eat("*")
    if (self.at("get") || self.at("set")) && !(self.ahead(1).t == "op" && (self.ahead(1).v == "(" || self.ahead(1).v == "=" || self.ahead(1).v == ":" || self.ahead(1).v == ";")) {
      kind = self.tok().v
      self.p += 1
    }
    if self.atOp("[") && self.ahead(1).t == "id" && self.ahead(2).v == ":" {  // index signature
      self.p += 1
      self.ident()
      self.expect(":")
      self.type()
      self.expect("]")
      self.expect(":")
      self.type()
      self.semi()
      return nil
    }
    var key = self.propName()
    var optional = self.eat("?")
    self.eat("!")
    if self.atOp("(") || self.atOp("<") {
      self.typeParams()
      var params = self.params()
      var ret = nil
      if self.eat(":") { ret = self.returnType() }
      if !self.atOp("\{") {  // abstract, or an overload's signature: its types only
        self.semi()
        return {k: "Abstract", key: key, params: params, ret: ret, static: mods.has("static"), line: l}
      }
      var body = self.block()
      var isCtor = key.k == "Name" && key.v == "constructor" && !mods.has("static")
      return {k: isCtor ? "Ctor" : kind == "method" ? "Method" : kind == "get" ? "Getter" : "Setter", key: key, params: params,
        ret: ret, body: body, static: mods.has("static"), async: mods.has("async"), gen: gen, mods: mods, line: l}
    }
    var ty = nil
    if self.eat(":") { ty = self.type() }
    var value = nil
    if self.eat("=") { value = self.assign() }
    self.semi()
    if mods.has("declare") { return nil }
    return {k: "Field", key: key, type: ty, value: value, static: mods.has("static"), optional: optional, mods: mods, line: l}
  }

  // ---- modules
  fn importDecl(): map {
    var l = self.line()
    self.p += 1
    var typeOnly = false
    if self.at("type") && (self.ahead(1).t == "id" && self.ahead(1).v != "from" || self.ahead(1).v == "\{" || self.ahead(1).v == "*") { self.p += 1 typeOnly = true }
    var def = nil
    var ns = nil
    var specs = []
    if self.tok().t == "str" {
      var from = self.tok().v
      self.p += 1
      self.semi()
      return {k: "Import", from: from, specs: [], def: nil, ns: nil, typeOnly: false, line: l}
    }
    if self.isId() && !self.at("from") || (self.at("from") && self.ahead(1).v == "from") {
      def = self.ident()
      if !self.eat(",") { }
    }
    if self.eat("*") {
      self.expect("as")
      ns = self.ident()
    } else if self.eat("\{") {
      while !self.atOp("\}") {
        var sl = self.line()
        var t = false
        if self.at("type") && self.ahead(1).t == "id" && self.ahead(1).v != "as" { self.p += 1 t = true }
        var imported = self.tok().t == "str" ? self.tok().v : self.tok().v
        self.p += 1
        var local = imported
        if self.eat("as") { local = self.ident() }
        specs.push({imported: imported, local: local, typeOnly: t || typeOnly, line: sl})
        if !self.atOp("\}") { self.expect(",") }
      }
      self.p += 1
    }
    self.expect("from")
    if self.tok().t != "str" { self.fail("expected the module's path") }
    var from = self.tok().v
    self.p += 1
    if self.at("assert") || self.at("with") { self.p += 1 self.primary() }
    self.semi()
    return {k: "Import", from: from, specs: specs, def: def, ns: ns, typeOnly: typeOnly, line: l}
  }
  fn exportDecl(): map {
    var l = self.line()
    self.p += 1
    if self.eat("default") {
      // a named function or class is a declaration too
      var d = nil
      if self.at("function") { d = self.function(false, false) }
      else if self.at("async") && self.ahead(1).v == "function" { self.p += 1 d = self.function(true, false) }
      else if self.at("class") { d = self.classDecl(true) }
      else if self.at("abstract") { self.p += 1 d = self.classDecl(true) }
      if d != nil {
        if d.name != nil { d.k = d.k == "Fn" ? "FnDecl" : "ClassDecl" }
        return {k: "ExportDefault", d: d, line: l}
      }
      var e = self.assign()
      self.semi()
      return {k: "ExportDefault", d: e, line: l}
    }
    if self.atOp("*") {
      self.p += 1
      var ns = nil
      if self.eat("as") { ns = self.ident() }
      self.expect("from")
      var from = self.tok().v
      self.p += 1
      self.semi()
      return {k: "ExportAll", from: from, ns: ns, line: l}
    }
    var typeOnly = false
    if self.at("type") && self.ahead(1).v == "\{" { self.p += 1 typeOnly = true }
    if self.eat("\{") {
      var specs = []
      while !self.atOp("\}") {
        var sl = self.line()
        var t = false
        if self.at("type") && self.ahead(1).t == "id" && self.ahead(1).v != "as" && self.ahead(1).v != "," { self.p += 1 t = true }
        var local = self.tok().v
        self.p += 1
        var exported = local
        if self.eat("as") { exported = self.tok().v self.p += 1 }
        specs.push({local: local, exported: exported, typeOnly: t || typeOnly, line: sl})
        if !self.atOp("\}") { self.expect(",") }
      }
      self.p += 1
      var from = nil
      if self.eat("from") { from = self.tok().v self.p += 1 }
      self.semi()
      return {k: "ExportNamed", specs: specs, from: from, typeOnly: typeOnly, line: l}
    }
    if self.atOp("=") { self.fail("export = isn't supported (use export default)") }
    var d = self.statement()
    return {k: "Export", d: d, line: l}
  }

  // ---- TypeScript declarations
  fn interfaceDecl(): map {
    var l = self.line()
    self.p += 1
    var name = self.ident()
    self.typeParams()
    var ext = []
    if self.eat("extends") {
      while true { ext.push(self.type()) if !self.eat(",") { break } }
    }
    var body = self.objectType()
    return {k: "Interface", name: name, extends: ext, body: body, line: l}
  }
  fn typeAlias(): map {
    var l = self.line()
    self.p += 1
    var name = self.ident()
    self.typeParams()
    self.expect("=")
    var t = self.type()
    self.semi()
    return {k: "TypeAlias", name: name, type: t, line: l}
  }
  fn enumDecl(l: num): map {
    self.expect("enum")
    var name = self.ident()
    self.expect("\{")
    var members = []
    while !self.atOp("\}") {
      var ml = self.line()
      var key = self.propName()
      var init = nil
      if self.eat("=") { init = self.assign() }
      members.push({name: key.v, init: init, line: ml})
      if !self.atOp("\}") { self.expect(",") }
    }
    var end = self.line()
    self.p += 1
    return {k: "Enum", name: name, members: members, line: l, end: end}
  }

  // ---- types
  fn type(): map {
    var l = self.line()
    if self.atOp("<") || (self.at("new") && self.ahead(1).v == "(") || (self.at("abstract") && self.ahead(1).v == "new") {
      if self.at("abstract") { self.p += 1 }
      self.eat("new")
      self.typeParams()
      var ps = self.params()
      self.expect("=>")
      return {k: "TFn", params: ps, ret: self.type(), line: l}
    }
    if self.atOp("(") {
      var f = self.attempt(fn() {
        var ps = self.params()
        self.expect("=>")
        return {k: "TFn", params: ps, ret: self.returnType(), line: l}
      })
      if f != nil { return f }
    }
    var t = self.unionType()
    if !self.tok().nl && self.eat("extends") {  // a conditional type
      self.unionType()
      self.expect("?")
      var a = self.type()
      self.expect(":")
      var b = self.type()
      return {k: "TUnion", types: [a, b], line: l}
    }
    return t
  }
  fn unionType(): map {
    var l = self.line()
    self.eat("|")
    var ts = [self.interType()]
    while self.eat("|") { ts.push(self.interType()) }
    return len(ts) == 1 ? ts[0] : {k: "TUnion", types: ts, line: l}
  }
  fn interType(): map {
    var l = self.line()
    self.eat("&")
    var ts = [self.operatorType()]
    while self.eat("&") { ts.push(self.operatorType()) }
    return len(ts) == 1 ? ts[0] : {k: "TInter", types: ts, line: l}
  }
  fn operatorType(): map {
    var l = self.line()
    if self.at("keyof") { self.p += 1 self.operatorType() return {k: "TKey", v: "string", line: l} }
    if self.at("unique") && self.ahead(1).v == "symbol" { self.p += 2 return {k: "TKey", v: "symbol", line: l} }
    if self.at("readonly") { self.p += 1 return self.operatorType() }
    if self.at("infer") { self.p += 1 self.ident() if self.eat("extends") { self.operatorType() } return {k: "TKey", v: "any", line: l} }
    var t = self.primaryType()
    while self.atOp("[") && !self.tok().nl {
      self.p += 1
      if self.eat("]") { t = {k: "TArr", el: t, line: l} }
      else { self.type() self.expect("]") t = {k: "TKey", v: "any", line: l} }  // T[K]: an indexed access
    }
    return t
  }
  fn primaryType(): map {
    var t = self.tok()
    var l = t.line
    if t.t == "str" { self.p += 1 return {k: "TLit", v: t.v, line: l} }
    if t.t == "num" { self.p += 1 return {k: "TLit", v: t.v, line: l} }
    if t.t == "tpl" { self.p += 1 return {k: "TKey", v: "string", line: l} }
    if self.atOp("-") && self.ahead(1).t == "num" { self.p += 2 return {k: "TLit", v: -self.ahead(-1).v, line: l} }
    if self.eat("(") {
      var inner = self.type()
      self.expect(")")
      return inner
    }
    if self.eat("[") {
      var els = []
      while !self.atOp("]") {
        self.eat("...")
        if self.isId() && (self.ahead(1).v == ":" || (self.ahead(1).v == "?" && self.ahead(2).v == ":")) { self.p += 1 self.eat("?") self.p += 1 }
        els.push(self.type())
        self.eat("?")
        if !self.atOp("]") { self.expect(",") }
      }
      self.p += 1
      return {k: "TTuple", els: els, line: l}
    }
    if self.atOp("\{") {
      if self.ahead(1).v == "[" && self.ahead(2).t == "id" && self.ahead(3).v == "in" { return self.mappedType() }
      if (self.ahead(1).v == "readonly" || self.ahead(1).v == "+" || self.ahead(1).v == "-") && self.ahead(2).v == "[" { return self.mappedType() }
      return self.objectType()
    }
    if self.at("typeof") {  // typeof x: x's type (to us, unknown; convert mode reads x for z.infer<typeof X>)
      self.p += 1
      if self.at("import") { return self.primaryType() }
      var q = self.ident()
      while self.eat(".") { q = q + "." + self.ident() }
      if self.atOp("<") { self.typeArgs() }
      return {k: "TQuery", name: q, line: l}
    }
    if self.at("import") && self.ahead(1).v == "(" {
      self.p += 2
      self.p += 1
      self.expect(")")
      var name = "any"
      while self.eat(".") { name = self.ident() }
      if self.atOp("<") { self.typeArgs() }
      return {k: "TRef", name: name, args: [], line: l}
    }
    if t.t != "id" { self.fail("expected a type") }
    var name = self.ident()
    if name == "number" || name == "string" || name == "boolean" || name == "any" || name == "unknown" || name == "void" ||
      name == "never" || name == "undefined" || name == "null" || name == "object" || name == "symbol" || name == "bigint" || name == "this" {
      return {k: "TKey", v: name, line: l}
    }
    if name == "true" || name == "false" { return {k: "TLit", v: name == "true", line: l} }
    while self.atOp(".") { self.p += 1 name = name + "." + self.ident() }
    var args = []
    if self.atOp("<") && !self.tok().nl { args = self.typeArgs() }
    return {k: "TRef", name: name, args: args, line: l}
  }
  fn typeArgs(): list {
    self.expect("<")
    var args = []
    while !self.atOp(">") {
      args.push(self.type())
      if !self.atOp(">") { self.expect(",") }
    }
    self.p += 1
    return args
  }
  fn mappedType(): map {
    var l = self.line()
    self.expect("\{")
    self.eat("+") self.eat("-") self.eat("readonly")
    self.expect("[")
    self.ident()
    self.expect("in")
    self.type()
    if self.eat("as") { self.type() }
    self.expect("]")
    self.eat("+") self.eat("-") self.eat("?")
    self.expect(":")
    var v = self.type()
    self.eat(";")
    self.expect("\}")
    return {k: "TRecord", value: v, line: l}
  }
  fn objectType(): map {
    var l = self.line()
    self.expect("\{")
    var members = []
    while !self.atOp("\}") {
      var ml = self.line()
      self.eat("readonly")
      if self.atOp("[") && self.ahead(1).t == "id" && self.ahead(2).v == ":" {  // [k: string]: T
        self.p += 1
        self.ident()
        self.expect(":")
        var kt = self.type()
        self.expect("]")
        self.expect(":")
        members.push({index: true, key: kt, type: self.type(), line: ml})
      } else if self.atOp("(") || self.atOp("<") || (self.at("new") && (self.ahead(1).v == "(" || self.ahead(1).v == "<")) {
        self.eat("new")
        self.typeParams()
        self.params()
        if self.eat(":") { self.returnType() }
        members.push({call: true, line: ml})
      } else {
        if (self.at("get") || self.at("set")) && self.ahead(1).t == "id" { self.p += 1 }
        var key = self.propName()
        var optional = self.eat("?")
        if self.atOp("(") || self.atOp("<") {
          self.typeParams()
          var ps = self.params()
          var ret = nil
          if self.eat(":") { ret = self.returnType() }
          members.push({name: key.v, optional: optional, type: {k: "TFn", params: ps, ret: ret, line: ml}, method: true, line: ml})
        } else {
          var ty = {k: "TKey", v: "any", line: ml}
          if self.eat(":") { ty = self.type() }
          members.push({name: key.v, optional: optional, type: ty, line: ml})
        }
      }
      if !self.eat(";") && !self.eat(",") && !self.atOp("\}") && !self.tok().nl { self.fail("expected ';' between members") }
    }
    self.p += 1
    return {k: "TObj", members: members, line: l}
  }

  // ---- expressions
  fn expression(): map {
    var l = self.line()
    var e = self.assign()
    if !self.atOp(",") { return e }
    var items = [e]
    while self.eat(",") { items.push(self.assign()) }
    return {k: "Seq", items: items, line: l}
  }
  fn assign(): map {
    var t = self.tok()
    var l = t.line
    // arrows: x => ..., async x => ..., (..) => ..., async (..) => ..., <T>(..) => ...
    if t.t == "id" && !reserved(t.v) && self.ahead(1).v == "=>" && !self.ahead(1).nl {
      self.p += 2
      var ps = [{target: {k: "Ident", name: t.v, line: l}, type: nil, default: nil, rest: false, optional: false, line: l}]
      return self.arrowBody(ps, nil, false, l)
    }
    if t.t == "id" && t.v == "async" && !self.ahead(1).nl {
      var n = self.ahead(1)
      if n.t == "id" && self.ahead(2).v == "=>" {
        self.p += 3
        var ps = [{target: {k: "Ident", name: n.v, line: l}, type: nil, default: nil, rest: false, optional: false, line: l}]
        return self.arrowBody(ps, nil, true, l)
      }
      if n.v == "(" || n.v == "<" {
        self.p += 1
        var a = self.attempt(fn() { return self.arrow(true, l) })
        if a != nil { return a }
        self.p -= 1
      }
    }
    if t.t == "op" && (t.v == "(" || t.v == "<") {
      var a = self.attempt(fn() { return self.arrow(false, l) })
      if a != nil { return a }
    }
    if t.t == "id" && t.v == "yield" {
      self.p += 1
      var delegate = self.eat("*")
      var e = nil
      if !self.endsHere() && !self.atOp(")") && !self.atOp("]") && !self.atOp(",") && !self.atOp(":") { e = self.assign() }
      return {k: "Yield", e: e, delegate: delegate, line: l}
    }
    var left = self.conditional()
    var o = self.tok()
    var op = o.t == "op" ? o.v : ""
    if op == ">" { op = self.gtOp() if !assignOps.has(op) { op = "" } else { self.eatGt(op) self.p -= 1 } }
    if assignOps.has(op) {
      self.p += 1
      var right = self.assign()
      return {k: "Assign", op: op, target: self.toTarget(left), e: right, line: l}
    }
    return left
  }
  fn arrow(async: bool, l: num): map {
    self.typeParams()
    var ps = self.params()
    var ret = nil
    if self.eat(":") { ret = self.returnType() }
    if !self.atOp("=>") || self.tok().nl { self.fail("expected '=>'") }
    self.p += 1
    return self.arrowBody(ps, ret, async, l)
  }
  fn arrowBody(ps: list, ret: any, async: bool, l: num): map {
    if self.atOp("\{") {
      return {k: "Fn", name: nil, params: ps, ret: ret, body: self.block(), async: async, gen: false, arrow: true, line: l}
    }
    var saveIn = self.noIn
    var e = self.assign()
    self.noIn = saveIn
    var el = e.line
    return {k: "Fn", name: nil, params: ps, ret: ret, body: {k: "Block", body: [{k: "Return", e: e, line: el}], line: el, end: el, expr: true},
      async: async, gen: false, arrow: true, line: l}
  }
  // An expression on the left of = as a target: names, members, and [..] / {..} destructuring.
  fn toTarget(e: map): map {
    if e.k == "Ident" || e.k == "Member" || e.k == "Index" { return e }
    if e.k == "Paren" { return self.toTarget(e.e) }
    if e.k == "NonNull" || e.k == "As" { return self.toTarget(e.e) }
    if e.k == "Arr" {
      var items = []
      for x in e.items {
        if x == nil { items.push(nil) }
        else if x.k == "Spread" { items.push({k: "Rest", target: self.toTarget(x.e), line: x.line}) }
        else { items.push(self.toTarget(x)) }
      }
      return {k: "ArrPat", items: items, line: e.line}
    }
    if e.k == "Obj" {
      var props = []
      var rest = nil
      for pr in e.props {
        if pr.kind == "spread" { rest = self.toTarget(pr.value) }
        else if pr.kind == "init" { props.push({key: pr.key, value: self.toTarget(pr.value)}) }
        else { throw "{self.file}:{e.line}: this object can't be assigned to [ts-syntax]" }
      }
      return {k: "ObjPat", props: props, rest: rest, line: e.line}
    }
    if e.k == "Assign" && e.op == "=" { return {k: "Default", target: self.toTarget(e.target), e: e.e, line: e.line} }
    throw "{self.file}:{e.line}: can't assign to this [ts-syntax]"
  }
  fn conditional(): map {
    var l = self.line()
    var test = self.binary(0)
    if !self.atOp("?") { return test }
    self.p += 1
    var saveIn = self.noIn
    self.noIn = false
    var then = self.assign()
    self.noIn = saveIn
    self.expect(":")
    var els = self.assign()
    return {k: "Cond", test: test, then: then, else: els, line: l}
  }
  fn binary(min: num): map {
    var l = self.line()
    var left = self.unary()
    while true {
      var t = self.tok()
      var op = t.t == "op" || t.t == "id" ? t.v : ""
      if t.t == "op" && op == ">" { op = self.gtOp() }
      if t.t == "id" && op != "instanceof" && op != "in" && op != "as" && op != "satisfies" { break }
      if op == "in" && self.noIn { break }
      if (op == "as" || op == "satisfies") && t.nl { break }
      if !binPrec.has(op) { break }
      var prec = binPrec[op]
      if prec <= min && !(op == "**" && prec == min) { break }
      if op == ">" || op.slice(0, 1) == ">" { self.eatGt(op) } else { self.p += 1 }
      if op == "as" || op == "satisfies" {
        if self.at("const") { self.p += 1 left = {k: "As", e: left, type: nil, line: l} }
        else { left = {k: "As", e: left, type: self.type(), line: l} }
        continue
      }
      var right = self.binary(op == "**" ? prec - 1 : prec)
      var kind = op == "&&" || op == "||" || op == "??" ? "Logic" : "Bin"
      left = {k: kind, op: op, a: left, b: right, line: l}
    }
    return left
  }
  fn unary(): map {
    var t = self.tok()
    var l = t.line
    if t.t == "op" && (t.v == "!" || t.v == "-" || t.v == "+" || t.v == "~") {
      self.p += 1
      return {k: "Unary", op: t.v, e: self.unary(), line: l}
    }
    if t.t == "op" && (t.v == "++" || t.v == "--") {
      self.p += 1
      return {k: "Update", op: t.v, prefix: true, e: self.toTarget(self.unary()), line: l}
    }
    if t.t == "id" && (t.v == "typeof" || t.v == "void" || t.v == "delete") {
      self.p += 1
      return {k: "Unary", op: t.v, e: self.unary(), line: l}
    }
    if t.t == "id" && t.v == "await" {
      self.p += 1
      return {k: "Await", e: self.unary(), line: l}
    }
    if t.t == "op" && t.v == "<" {  // <T>x, the old cast
      var c = self.attempt(fn() {
        self.p += 1
        var ty = self.type()
        self.closeAngle()
        return {k: "As", e: self.unary(), type: ty, line: l}
      })
      if c != nil { return c }
    }
    var e = self.postfix()
    return e
  }
  fn postfix(): map {
    var l = self.line()
    var e = self.call(self.primary(), true)
    var t = self.tok()
    if t.t == "op" && (t.v == "++" || t.v == "--") && !t.nl {
      self.p += 1
      return {k: "Update", op: t.v, prefix: false, e: self.toTarget(e), line: l}
    }
    return e
  }
  // Member accesses, calls and x! after e. calls: false for `new C` (its arguments are new's).
  fn call(e: map, calls: bool): map {
    while true {
      var t = self.tok()
      var l = t.line
      if t.t == "op" && t.v == "." {
        self.p += 1
        var n = self.tok()
        if n.t != "id" { self.fail("expected a name after '.'") }
        self.p += 1
        e = {k: "Member", e: e, name: n.v, optional: false, line: l}
      } else if t.t == "op" && t.v == "?." {
        self.p += 1
        if self.atOp("(") {
          e = {k: "Call", callee: e, args: self.args(), optional: true, line: l}
        } else if self.eat("[") {
          var ix = self.expression()
          self.expect("]")
          e = {k: "Index", e: e, index: ix, optional: true, line: l}
        } else {
          e = {k: "Member", e: e, name: self.ident(), optional: true, line: l}
        }
      } else if t.t == "op" && t.v == "[" {
        self.p += 1
        var saveIn = self.noIn
        self.noIn = false
        var ix = self.expression()
        self.noIn = saveIn
        self.expect("]")
        e = {k: "Index", e: e, index: ix, optional: false, line: l}
      } else if t.t == "op" && t.v == "(" && calls {
        e = {k: "Call", callee: e, args: self.args(), optional: false, line: l}
      } else if t.t == "op" && t.v == "!" && !t.nl && !(self.ahead(1).t == "op" && (self.ahead(1).v == "=" || self.ahead(1).v == "==")) {
        self.p += 1
        e = {k: "NonNull", e: e, line: l}
      } else if t.t == "op" && t.v == "<" && calls {
        var ta = self.attempt(fn() {
          self.typeArgs()
          if !self.atOp("(") { self.fail("expected '('") }
          return true
        })
        if ta == nil { break }
      } else if t.t == "tpl" {
        self.fail("tagged templates aren't supported")
      } else { break }
    }
    return e
  }
  fn args(): list {
    self.expect("(")
    var saveIn = self.noIn
    self.noIn = false
    var out = []
    while !self.atOp(")") {
      if self.atOp("...") { var l = self.line() self.p += 1 out.push({k: "Spread", e: self.assign(), line: l}) }
      else { out.push(self.assign()) }
      if !self.atOp(")") { self.expect(",") }
    }
    self.p += 1
    self.noIn = saveIn
    return out
  }
  fn primary(): map {
    var t = self.tok()
    var l = t.line
    if self.at("import") && self.ahead(1).v == "(" {  // import("pkg"): the module, later (a promise)
      self.p += 2
      var from = self.tok()
      if from.t != "str" { self.fail("import(...) of a computed name isn't supported") }
      self.p += 1
      self.expect(")")
      return {k: "DynImport", from: from.v, line: l}
    }
    if t.t == "num" { self.p += 1 return {k: "Num", v: t.v, line: l} }
    if t.t == "str" { self.p += 1 return {k: "Str", v: t.v, line: l} }
    if t.t == "tpl" {
      self.p += 1
      var exprs = []
      for ts in t.exprs {
        var sub = Parser(ts, self.file)
        exprs.push(sub.expression())
        if sub.tok().t != "eof" { sub.fail("expected '\}' to close the template's $\{") }
      }
      return {k: "Tpl", quasis: t.quasis, exprs: exprs, line: l}
    }
    if t.t == "regex" {
      self.p += 1
      var v = t.v
      var end = v.len() - 1
      while v[end] != "/" { end -= 1 }
      return {k: "Regex", pattern: v.slice(1, end), flags: v.slice(end + 1, v.len()), line: l}
    }
    if t.t == "op" {
      if t.v == "(" {
        self.p += 1
        var saveIn = self.noIn
        self.noIn = false
        var e = self.expression()
        self.noIn = saveIn
        self.expect(")")
        return {k: "Paren", e: e, line: l}
      }
      if t.v == "[" { return self.arrayLit() }
      if t.v == "\{" { return self.objectLit() }
      if t.v == "@" { self.fail("decorators aren't supported") }
      self.fail("expected an expression")
    }
    if t.t == "id" {
      var v = t.v
      if v == "function" { return self.function(false, false) }
      if v == "async" && self.ahead(1).v == "function" && !self.ahead(1).nl { self.p += 1 return self.function(true, false) }
      if v == "class" { return self.classDecl(true) }
      if v == "new" {
        self.p += 1
        if self.eat(".") { self.ident() self.fail("new.target isn't supported") }
        var callee = self.call(self.primary(), false)
        if self.atOp("<") { self.attempt(fn() { self.typeArgs() if !self.atOp("(") { self.fail("expected '('") } return true }) }
        var a = self.atOp("(") ? self.args() : []
        return {k: "New", callee: callee, args: a, line: l}
      }
      if v == "this" { self.p += 1 return {k: "This", line: l} }
      if v == "super" { self.p += 1 return {k: "Super", line: l} }
      if v == "null" { self.p += 1 return {k: "Null", line: l} }
      if v == "true" || v == "false" { self.p += 1 return {k: "Bool", v: v == "true", line: l} }
      if v == "import" { self.fail("import() and import.meta aren't supported") }
      if reserved(v) { self.fail("expected an expression") }
      self.p += 1
      return {k: "Ident", name: v, line: l}
    }
    self.fail("expected an expression")
    return {}
  }
  fn arrayLit(): map {
    var l = self.line()
    self.p += 1
    var saveIn = self.noIn
    self.noIn = false
    var items = []
    while !self.atOp("]") {
      if self.atOp(",") { self.p += 1 items.push(nil) continue }
      if self.atOp("...") { var sl = self.line() self.p += 1 items.push({k: "Spread", e: self.assign(), line: sl}) }
      else { items.push(self.assign()) }
      if !self.atOp("]") { self.expect(",") }
    }
    var end = self.line()
    self.p += 1
    self.noIn = saveIn
    return {k: "Arr", items: items, line: l, end: end}
  }
  fn objectLit(): map {
    var l = self.line()
    self.p += 1
    var saveIn = self.noIn
    self.noIn = false
    var props = []
    while !self.atOp("\}") {
      var pl = self.line()
      if self.eat("...") {
        props.push({kind: "spread", value: self.assign(), line: pl})
      } else {
        var async = false
        var gen = false
        var kind = "init"
        if self.at("async") && !(self.ahead(1).t == "op" && (self.ahead(1).v == "(" || self.ahead(1).v == ":" || self.ahead(1).v == "," || self.ahead(1).v == "\}")) { self.p += 1 async = true }
        if self.eat("*") { gen = true }
        if (self.at("get") || self.at("set")) && !(self.ahead(1).t == "op" && (self.ahead(1).v == "(" || self.ahead(1).v == ":" || self.ahead(1).v == "," || self.ahead(1).v == "\}")) {
          kind = self.tok().v
          self.p += 1
        }
        var key = self.propName()
        if self.atOp("(") || self.atOp("<") {
          self.typeParams()
          var ps = self.params()
          var ret = nil
          if self.eat(":") { ret = self.returnType() }
          var body = self.block()
          var f = {k: "Fn", name: key.k == "Name" ? key.v : nil, params: ps, ret: ret, body: body, async: async, gen: gen, arrow: false, method: true, line: pl}
          props.push({kind: kind == "init" ? "init" : kind, key: key, value: f, method: true, line: pl})
        } else if self.eat(":") {
          props.push({kind: "init", key: key, value: self.assign(), line: pl})
        } else {
          if key.k != "Name" || key.quoted || key.number { self.fail("expected ':'") }
          var value = {k: "Ident", name: key.v, line: pl}
          if self.atOp("=") {  // { a = 1 } only as a pattern
            self.p += 1
            value = {k: "Assign", op: "=", target: value, e: self.assign(), line: pl}
          }
          props.push({kind: "init", key: key, value: value, shorthand: true, line: pl})
        }
      }
      if !self.atOp("\}") { self.expect(",") }
    }
    var end = self.line()
    self.p += 1
    self.noIn = saveIn
    return {k: "Obj", props: props, line: l, end: end}
  }
}

// Words that can't be a variable's name.
var reservedWords = {"break": true, "case": true, "catch": true, "class": true, "const": true, "continue": true, "debugger": true,
  "default": true, "delete": true, "do": true, "else": true, "export": true, "extends": true, "finally": true, "for": true,
  "function": true, "if": true, "import": true, "in": true, "instanceof": true, "new": true, "return": true, "super": true,
  "switch": true, "this": true, "throw": true, "try": true, "typeof": true, "var": true, "void": true, "while": true,
  "with": true, "null": true, "true": true, "false": true, "enum": true}
fn reserved(v: str): bool ! { return reservedWords.has(v) }

// The tree of src (a file's text), its comments, and its tokens.
pub fn parse(src: str, file: str): map {
  var lexed = lx.lex(src, file)
  var ps = Parser(lexed.toks, file)
  var prog = ps.program()
  prog.comments = lexed.comments
  return prog
}
