// TypeScript/JavaScript tokens. A token is a map: t ("id" "num" "str" "tpl" "regex" "op" "eof"), v (the name, the
// number, the decoded string, the operator), line (1-based), nl (a line break came before it), at (byte offset).
// A template is one "tpl" token: quasis (the decoded text pieces) and exprs (each ${...}'s tokens, ending in eof).
// Comments are kept apart, with their lines, for convert mode.

import "std/strings"

// > is always alone: the parser joins touching ones into >> >>> >= >>= >>>=, so a type's <A<B>> closes.
var puncts = ["...", "===", "!==", "**=", "<<=", "&&=", "||=", "??=",
  "=>", "==", "!=", "<=", "&&", "||", "??", "?.", "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "**", "<<"]

// After these words a / starts a regex, not a division.
var beforeRegex = {"return": true, "typeof": true, "case": true, "in": true, "of": true, "new": true, "delete": true,
  "void": true, "throw": true, "instanceof": true, "do": true, "else": true, "yield": true, "await": true}

pub class Lexer {
  var src: str = ""
  var i: num = 0
  var line: num = 1
  var nl: bool = false
  var toks: list = []
  var comments: list = []
  var file: str = ""
  var parens: list = []  // per open (: does it follow if/while/for (a / after its ) starts a regex)
  fn init(src: str, file: str) {
    self.src = src
    self.file = file
  }
  fn fail(msg: str) { throw "{self.file}:{self.line}: {msg} [ts-syntax]" }
  fn peek(k: num): num { return self.i + k < self.src.len() ? self.src.byte(self.i + k) : 0 }
  fn push(t: str, v: any, at: num, line: num) {
    self.toks.push({t: t, v: v, line: line, nl: self.nl, at: at})
    self.nl = false
  }
  // Skips spaces and comments; true at the end of the text.
  fn space(): bool {
    var s = self.src
    var n = s.len()
    while self.i < n {
      var c = s.byte(self.i)
      if c == 10 { self.line += 1 self.nl = true self.i += 1 }
      else if c == 32 || c == 9 || c == 13 || c == 11 || c == 12 { self.i += 1 }
      else if c == 47 && self.peek(1) == 47 {
        var a = self.i
        while self.i < n && s.byte(self.i) != 10 { self.i += 1 }
        self.comments.push({line: self.line, text: s.slice(a, self.i), block: false})
      } else if c == 47 && self.peek(1) == 42 {
        var a = self.i
        var l = self.line
        self.i += 2
        while self.i < n && !(s.byte(self.i) == 42 && self.peek(1) == 47) {
          if s.byte(self.i) == 10 { self.line += 1 self.nl = true }
          self.i += 1
        }
        if self.i >= n { self.fail("a /* comment that doesn't end") }
        self.i += 2
        self.comments.push({line: l, text: s.slice(a, self.i), block: true})
      } else if c == 0xe2 && self.peek(1) == 0x80 && (self.peek(2) == 0xa8 || self.peek(2) == 0xa9) {
        self.line += 1 self.nl = true self.i += 3
      } else if c == 0xc2 && self.peek(1) == 0xa0 { self.i += 2 }
      else if c == 0xef && self.peek(1) == 0xbb && self.peek(2) == 0xbf { self.i += 3 }
      else { return false }
    }
    return true
  }
  fn regexAllowed(): bool {
    var n = len(self.toks)
    if n == 0 { return true }
    var p = self.toks[n - 1]
    if p.t == "num" || p.t == "str" || p.t == "tpl" || p.t == "regex" { return false }
    if p.t == "id" { return beforeRegex.has(p.v) }
    if p.v == ")" { return p.has("ctl") }
    return !(p.v == "]" || p.v == "}")
  }
  // All of src's tokens, then eof. Inside a template's ${...}, stops at the } that closes it.
  fn run(inTemplate: bool): list {
    var s = self.src
    var depth = 0
    while true {
      if self.space() {
        if inTemplate { self.fail("a template's $\{ that doesn't close") }
        break
      }
      var at = self.i
      var c = s.byte(self.i)
      if idStart(c) {
        var a = self.i
        self.i += 1
        while self.i < s.len() && idPart(s.byte(self.i)) { self.i += 1 }
        self.push("id", s.slice(a, self.i), at, self.line)
      } else if digit(c) || (c == 46 && digit(self.peek(1))) {
        self.number()
      } else if c == 34 || c == 39 {
        var l = self.line
        self.push("str", self.string(c), at, l)
      } else if c == 96 {
        self.template()
      } else if c == 35 && idStart(self.peek(1)) {  // #private
        var a = self.i
        self.i += 1
        while self.i < s.len() && idPart(s.byte(self.i)) { self.i += 1 }
        self.push("id", s.slice(a, self.i), at, self.line)
      } else if c == 47 && self.regexAllowed() {
        self.regex()
      } else {
        if inTemplate && c == 125 && depth == 0 { self.i += 1 break }
        if c == 123 { depth += 1 }
        if c == 125 { depth -= 1 }
        var op = nil
        for p in puncts {
          if s.slice(self.i, self.i + p.len()) == p { op = p break }
        }
        if op == "?." && digit(self.peek(2)) { op = nil }  // a ? .5 : b
        if op == nil {
          if "\{\}()[];,<>+-*/%&|^!~?:=.@".find(s[self.i]) < 0 { self.fail("unexpected character '{s[self.i]}'") }
          op = s[self.i]
        }
        self.i += op.len()
        var ctl = false
        if op == "(" {
          var n = len(self.toks)
          self.parens.push(n > 0 && self.toks[n - 1].t == "id" && (self.toks[n - 1].v == "if" || self.toks[n - 1].v == "while" || self.toks[n - 1].v == "for"))
        } else if op == ")" && len(self.parens) > 0 { ctl = self.parens.pop() }
        self.push("op", op, at, self.line)
        if ctl { self.toks[len(self.toks) - 1].ctl = true }
      }
    }
    self.push("eof", nil, self.i, self.line)
    return self.toks
  }
  fn number() {
    var s = self.src
    var at = self.i
    var c = s.byte(self.i)
    var n = s.len()
    var base = 10
    if c == 48 && self.i + 1 < n {
      var x = s.byte(self.i + 1) | 32
      if x == 120 { base = 16 } else if x == 111 { base = 8 } else if x == 98 { base = 2 }
    }
    var v = 0
    if base != 10 {
      self.i += 2
      while self.i < n {
        var d = s.byte(self.i)
        if d == 95 { self.i += 1 continue }
        var k = digit(d) ? d - 48 : (d | 32) >= 97 && (d | 32) <= 102 ? (d | 32) - 87 : 99
        if k >= base { break }
        v = v * base + k
        self.i += 1
      }
    } else {
      var text = []
      while self.i < n && (digit(s.byte(self.i)) || s.byte(self.i) == 95) { if s.byte(self.i) != 95 { text.push(s[self.i]) } self.i += 1 }
      if self.i < n && s.byte(self.i) == 46 {
        text.push(".")
        self.i += 1
        while self.i < n && (digit(s.byte(self.i)) || s.byte(self.i) == 95) { if s.byte(self.i) != 95 { text.push(s[self.i]) } self.i += 1 }
      }
      if self.i < n && (s.byte(self.i) | 32) == 101 {
        var j = self.i + 1
        if j < n && (s.byte(j) == 43 || s.byte(j) == 45) { j += 1 }
        if j < n && digit(s.byte(j)) {
          text.push(s.slice(self.i, j))
          self.i = j
          while self.i < n && digit(s.byte(self.i)) { text.push(s[self.i]) self.i += 1 }
        }
      }
      var t = text.join("")
      if t[0] == "." { t = "0" + t }
      if t[t.len() - 1] == "." { t = t + "0" }
      t = strings.replace(t, ".e", ".0e")
      v = parseNum(t)
      if v == nil { self.fail("a number fut can't read: {t}") }
    }
    if self.i < n && s.byte(self.i) == 110 { self.fail("BigInt literals (123n) aren't supported") }
    if self.i < n && idPart(s.byte(self.i)) { self.fail("an identifier can't start right after a number") }
    self.push("num", v, at, self.line)
  }
  // A string's text after its opening quote q, escapes decoded.
  fn string(q: num): str {
    var s = self.src
    var out = []
    self.i += 1
    var a = self.i
    while true {
      if self.i >= s.len() { self.fail("a string that doesn't end") }
      var c = s.byte(self.i)
      if c == q { break }
      if c == 10 { self.fail("a string that doesn't end on its line") }
      if c == 92 {
        out.push(s.slice(a, self.i))
        out.push(self.escape())
        a = self.i
      } else { self.i += 1 }
    }
    out.push(s.slice(a, self.i))
    self.i += 1
    return out.join("")
  }
  // The escape at i (a backslash), decoded; i moves past it.
  fn escape(): str {
    var s = self.src
    self.i += 1
    var c = s.byte(self.i)
    self.i += 1
    if c == 110 { return "\n" }
    if c == 116 { return "\t" }
    if c == 114 { return "\r" }
    if c == 98 { return char(8) }
    if c == 102 { return char(12) }
    if c == 118 { return char(11) }
    if c == 48 && !digit(self.peek(0)) { return char(0) }
    if c == 10 { self.line += 1 return "" }
    if c == 13 { if self.peek(0) == 10 { self.i += 1 } self.line += 1 return "" }
    if c == 120 { return char(self.hex(2)) }
    if c == 117 {
      var u = 0
      if self.peek(0) == 123 {
        self.i += 1
        var a = self.i
        while self.i < s.len() && s.byte(self.i) != 125 { self.i += 1 }
        u = hexOf(s.slice(a, self.i))
        self.i += 1
      } else { u = self.hex(4) }
      if u >= 0xd800 && u < 0xdc00 && self.peek(0) == 92 && self.peek(1) == 117 {
        var save = self.i
        self.i += 2
        var lo = self.hex(4)
        if lo >= 0xdc00 && lo < 0xe000 { return char(0x10000 + (u - 0xd800) * 1024 + (lo - 0xdc00)) }
        self.i = save
      }
      return char(u)
    }
    var k = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4
    self.i += k - 1
    return s.slice(self.i - k, self.i)
  }
  fn hex(n: num): num {
    var t = self.src.slice(self.i, self.i + n)
    self.i += n
    var v = hexOf(t)
    if v < 0 { self.fail("a bad escape: \\{t}") }
    return v
  }
  fn template() {
    var s = self.src
    var at = self.i
    var line = self.line
    var nl = self.nl
    self.nl = false
    self.i += 1
    var quasis = []
    var exprs = []
    var piece = []
    var a = self.i
    while true {
      if self.i >= s.len() { self.fail("a template that doesn't end") }
      var c = s.byte(self.i)
      if c == 96 { break }
      if c == 92 {
        piece.push(s.slice(a, self.i))
        piece.push(self.escape())
        a = self.i
      } else if c == 36 && self.peek(1) == 123 {
        piece.push(s.slice(a, self.i))
        quasis.push(piece.join(""))
        piece = []
        self.i += 2
        var sub = Lexer(s, self.file)
        sub.i = self.i
        sub.line = self.line
        exprs.push(sub.run(true))
        for k in sub.comments { self.comments.push(k) }
        self.i = sub.i
        self.line = sub.line
        a = self.i
      } else {
        if c == 10 { self.line += 1 }
        self.i += 1
      }
    }
    piece.push(s.slice(a, self.i))
    quasis.push(strings.replace(piece.join(""), "\r\n", "\n"))
    self.i += 1
    self.toks.push({t: "tpl", v: nil, quasis: quasis, exprs: exprs, line: line, nl: nl, at: at})
  }
  fn regex() {
    var s = self.src
    var at = self.i
    self.i += 1
    var cls = false
    while true {
      if self.i >= s.len() || s.byte(self.i) == 10 { self.fail("a regular expression that doesn't end") }
      var c = s.byte(self.i)
      if c == 92 { self.i += 2 continue }
      if c == 91 { cls = true } else if c == 93 { cls = false } else if c == 47 && !cls { break }
      self.i += 1
    }
    self.i += 1
    while self.i < s.len() && idPart(s.byte(self.i)) { self.i += 1 }
    self.push("regex", s.slice(at, self.i), at, self.line)
  }
}

fn digit(c: num): bool ! { return c >= 48 && c <= 57 }
fn idStart(c: num): bool ! { return (c >= 97 && c <= 122) || (c >= 65 && c <= 90) || c == 95 || c == 36 || c >= 0x80 }
fn idPart(c: num): bool ! { return idStart(c) || digit(c) }
fn hexOf(t: str): num ! {
  if t == "" { return -1 }
  var v = 0
  for i in 0..t.len() {
    var d = t.byte(i)
    var k = digit(d) ? d - 48 : (d | 32) >= 97 && (d | 32) <= 102 ? (d | 32) - 87 : -1
    if k < 0 { return -1 }
    v = v * 16 + k
  }
  return v
}

// The tokens of src (a file's text), and its comments.
pub fn lex(src: str, file: str): map {
  var l = Lexer(src, file)
  var toks = l.run(false)
  return {toks: toks, comments: l.comments}
}
