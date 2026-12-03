// Regular expressions, JavaScript's syntax: compile a pattern once, then match, find all, replace and split with it.
//   var r = regex.compile("(\\d+)-(?<word>\\w+)", "i")
//   r.match("x 12-ab", 0) -> {start: 2, end: 7, text: "12-ab", groups: ["12-ab", "12", "ab"], named: {word: "ab"}}
// Flags: i (ignore case: ASCII and Latin-1 letters), m (^ $ at line ends), s (. matches newlines), u (accepted;
// \u{...} works without it). Syntax: . [a-z] [^...] \d \w \s \D \W \S \b \B ^ $ * + ? {n} {n,} {n,m} (each with a
// lazy ?), (...) (?:...) (?<name>...) \1 \k<name> | (?=...) (?!...) (?<=...) (?<!...), escapes \n \r \t \v \f \0
// \xHH \uHHHH \u{H...} \cX. Not supported: \p{...}. Matching backtracks, as JavaScript's does (a pattern like (a*)*b
// can take exponential time). Indexes count bytes; a match starts and ends on a character's boundary. A group that
// took no part in the match is nil.

// Instructions: ops[pc], with operands xs[pc], ys[pc].
var MATCH = 0
var CHAR = 1      // x: the code point (folded when ignoring case)
var ANY = 2       // any but a line terminator
var ANYALL = 3
var CLASS = 4     // x: index into classes
var SPLIT = 5     // try x, then y
var JMP = 6
var SAVE = 7      // slot x = position (a capture's start or end, or a loop's mark)
var CHECK = 8     // fail if slot x == position (an empty iteration of a loop)
var CLEAR = 9     // slots x..y = -1 (a loop's groups, each iteration)
var BEGIN = 10
var END = 11
var LINEBEGIN = 12
var LINEEND = 13
var WORDB = 14
var NWORDB = 15
var BACKREF = 16  // x: group
var LOOK = 17     // x: 0 ahead, 1 not ahead, 2 behind, 3 not behind; y: the pc after; the sub-pattern starts at pc + 1
var LOOKEND = 18
var LIMIT = 100000   // instructions in one program (counted repeats are written out)

// The code point at byte i of s, and its width in bytes (a malformed byte: itself, 1).
fn cpAt(s: str, i: num): num {
  var b = s.byte(i)
  if b < 0x80 { return b }
  var n = len(s)
  if b >= 0xC0 && b < 0xE0 && i + 1 < n { return ((b & 0x1F) << 6) | (s.byte(i + 1) & 0x3F) }
  if b >= 0xE0 && b < 0xF0 && i + 2 < n { return ((b & 0x0F) << 12) | ((s.byte(i + 1) & 0x3F) << 6) | (s.byte(i + 2) & 0x3F) }
  if b >= 0xF0 && i + 3 < n { return ((b & 0x07) << 18) | ((s.byte(i + 1) & 0x3F) << 12) | ((s.byte(i + 2) & 0x3F) << 6) | (s.byte(i + 3) & 0x3F) }
  return b
}
fn widthAt(s: str, i: num): num {
  var b = s.byte(i)
  if b < 0xC0 { return 1 }
  var w = b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4
  return i + w <= len(s) ? w : 1
}
// Is byte i of s the first of a character (or the end)?
fn boundary(s: str, i: num): bool {
  if i <= 0 || i >= len(s) { return true }
  var b = s.byte(i)
  return b < 0x80 || b >= 0xC0
}

// Lower case for ASCII and Latin-1 letters.
fn fold(c: num): num {
  if c >= 65 && c <= 90 { return c + 32 }
  if c >= 0xC0 && c <= 0xDE && c != 0xD7 { return c + 32 }
  return c
}
fn unfold(c: num): num {
  if c >= 97 && c <= 122 { return c - 32 }
  if c >= 0xE0 && c <= 0xFE && c != 0xF7 { return c - 32 }
  return c
}

fn isWordByte(b: num): bool {
  return (b >= 97 && b <= 122) || (b >= 65 && b <= 90) || (b >= 48 && b <= 57) || b == 95
}
fn isTerminator(c: num): bool { return c == 10 || c == 13 || c == 0x2028 || c == 0x2029 }

var DIGITS = [48, 57]
var WORDS = [48, 57, 65, 90, 95, 95, 97, 122]
var SPACES = [9, 13, 32, 32, 0xA0, 0xA0, 0x1680, 0x1680, 0x2000, 0x200A, 0x2028, 0x2029, 0x202F, 0x202F, 0x205F, 0x205F, 0x3000, 0x3000, 0xFEFF, 0xFEFF]

// ranges: flat [lo, hi, lo, hi, ...]; the complement of ranges over all code points.
fn complement(ranges: list): list {
  var pairs = []
  var i = 0
  while i < len(ranges) { pairs.push([ranges[i], ranges[i + 1]]) i += 2 }
  // sorted by lo (insertion sort: classes are short)
  for a in 1..len(pairs) {
    var p = pairs[a]
    var b = a - 1
    while b >= 0 && pairs[b][0] > p[0] { pairs[b + 1] = pairs[b] b -= 1 }
    pairs[b + 1] = p
  }
  var out = []
  var next = 0
  for p in pairs {
    if p[0] > next { out.push(next) out.push(p[0] - 1) }
    if p[1] + 1 > next { next = p[1] + 1 }
  }
  if next <= 0x10FFFF { out.push(next) out.push(0x10FFFF) }
  return out
}

fn inRanges(ranges: list, c: num): bool {
  var i = 0
  var n = len(ranges)
  while i < n {
    if c >= ranges[i] && c <= ranges[i + 1] { return true }
    i += 2
  }
  return false
}

// The pattern, read into a tree: {k: "char" c | "any" | "class" ranges neg | "seq" items | "alt" items | "group" n body
// | "look" kind body | "rep" body min max lazy | "assert" a | "backref" n name}.
class Parser {
  var p: list = []        // the pattern's code points
  var i: num = 0
  var src: str = ""
  var groups: num = 0     // capturing groups so far
  var total: num = 0      // in the whole pattern
  var names: map = {}     // name -> group
  var unicode: bool = false
  fn init(src: str, unicode: bool) {
    self.src = src
    self.unicode = unicode
    var i = 0
    while i < len(src) { self.p.push(cpAt(src, i)) i += widthAt(src, i) }
    self.total = self.countGroups()
  }
  fn fail(msg: str) { throw "regex /{self.src}/: {msg}" }
  fn peek(): num { return self.i < len(self.p) ? self.p[self.i] : -1 }
  fn at(k: num): num { return self.i + k < len(self.p) ? self.p[self.i + k] : -1 }
  fn eat(c: num): bool {
    if self.peek() == c { self.i += 1 return true }
    return false
  }
  fn countGroups(): num {
    var n = 0
    var i = 0
    var inClass = false
    var p = self.p
    while i < len(p) {
      var c = p[i]
      if c == 92 { i += 2 continue }
      if inClass { if c == 93 { inClass = false } }
      else if c == 91 { inClass = true }
      else if c == 40 {
        if i + 1 >= len(p) || p[i + 1] != 63 { n += 1 }
        else if i + 2 < len(p) && p[i + 2] == 60 && i + 3 < len(p) && p[i + 3] != 61 && p[i + 3] != 33 { n += 1 }
      }
      i += 1
    }
    return n
  }

  fn parse(): map {
    var t = self.alt()
    if self.i < len(self.p) { self.fail(self.peek() == 41 ? "unmatched ')'" : "unexpected '{char(self.peek())}'") }
    return t
  }
  fn alt(): map {
    var items = [self.seq()]
    while self.eat(124) { items.push(self.seq()) }
    return len(items) == 1 ? items[0] : {k: "alt", items: items}
  }
  fn seq(): map {
    var items = []
    while self.i < len(self.p) && self.peek() != 124 && self.peek() != 41 {
      var a = self.atom()
      items.push(self.quantified(a))
    }
    return len(items) == 1 ? items[0] : {k: "seq", items: items}
  }
  // n digits at the cursor (nil if none).
  fn number(): num? {
    var start = self.i
    var v = 0
    while self.peek() >= 48 && self.peek() <= 57 { v = v * 10 + self.peek() - 48 self.i += 1 }
    return self.i > start ? v : nil
  }
  fn quantified(a: map): map {
    var c = self.peek()
    var min = -1
    var max = -1
    if c == 42 { min = 0 max = -1 self.i += 1 }
    else if c == 43 { min = 1 max = -1 self.i += 1 }
    else if c == 63 { min = 0 max = 1 self.i += 1 }
    else if c == 123 {
      var save = self.i
      self.i += 1
      var lo = self.number()
      var ok = lo != nil
      var hi = lo
      if ok && self.eat(44) { hi = self.number() ?? -1 }
      if ok && self.eat(125) { min = lo max = hi }
      else {
        if self.unicode { self.fail("a lone '\{'") }
        self.i = save
        return a
      }
      if max != -1 && max < min { self.fail("numbers out of order in \{\} quantifier") }
    } else { return a }
    if a.k == "assert" || (a.k == "look" && a.kind >= 2) { self.fail("nothing to repeat") }
    var lazy = self.eat(63)
    if self.peek() == 42 || self.peek() == 43 || (self.peek() == 63 && !lazy) { self.fail("nothing to repeat") }
    return {k: "rep", body: a, min: min, max: max, lazy: lazy}
  }
  fn atom(): map {
    var c = self.peek()
    self.i += 1
    if c == 94 { return {k: "assert", a: "^"} }
    if c == 36 { return {k: "assert", a: "$"} }
    if c == 46 { return {k: "any"} }
    if c == 40 { return self.group() }
    if c == 91 { return self.cls() }
    if c == 92 { return self.escape() }
    if c == 42 || c == 43 || c == 63 { self.fail("nothing to repeat") }
    if c == 123 && self.unicode { self.fail("a lone '\{'") }
    if (c == 93 || c == 125) && self.unicode { self.fail("a lone '{char(c)}'") }
    return {k: "char", c: c}
  }
  fn group(): map {
    var lo = self.groups
    if self.eat(63) {
      var c = self.peek()
      self.i += 1
      if c == 58 { var b = self.alt() self.close() return {k: "group", n: -1, body: b, lo: lo, hi: self.groups} }
      if c == 61 || c == 33 { var b = self.alt() self.close() return {k: "look", kind: c == 61 ? 0 : 1, body: b} }
      if c == 60 {
        if self.eat(61) { var b = self.alt() self.close() return {k: "look", kind: 2, body: b} }
        if self.eat(33) { var b = self.alt() self.close() return {k: "look", kind: 3, body: b} }
        var name = self.groupName()
        self.groups += 1
        var n = self.groups
        if self.names.has(name) { self.fail("duplicate group name '{name}'") }
        self.names[name] = n
        var b = self.alt()
        self.close()
        return {k: "group", n: n, body: b, lo: lo, hi: self.groups}
      }
      self.fail("unknown group '(?{c < 0 ? "" : char(c)}'")
    }
    self.groups += 1
    var n = self.groups
    var b = self.alt()
    self.close()
    return {k: "group", n: n, body: b, lo: lo, hi: self.groups}
  }
  fn close() { if !self.eat(41) { self.fail("a '(' that isn't closed") } }
  // name> after (?< or \k<
  fn groupName(): str {
    var out = []
    while self.peek() != 62 {
      var c = self.peek()
      if c < 0 { self.fail("a group name that isn't closed") }
      var ok = (c >= 97 && c <= 122) || (c >= 65 && c <= 90) || c == 95 || c == 36 || (len(out) > 0 && c >= 48 && c <= 57) || c > 127
      if !ok { self.fail("bad character in a group name") }
      out.push(char(c))
      self.i += 1
    }
    self.i += 1
    if len(out) == 0 { self.fail("an empty group name") }
    return out.join("")
  }
  fn hex(n: num): num? {
    var v = 0
    for k in 0..n {
      var d = self.hexDigit(self.at(k))
      if d < 0 { return nil }
      v = v * 16 + d
    }
    self.i += n
    return v
  }
  fn hexDigit(c: num): num {
    if c >= 48 && c <= 57 { return c - 48 }
    if c >= 97 && c <= 102 { return c - 87 }
    if c >= 65 && c <= 70 { return c - 55 }
    return -1
  }
  // After a \ : a node (an escape that is a class gives a class).
  fn escape(): map {
    var c = self.peek()
    if c < 0 { self.fail("\\ at end of pattern") }
    self.i += 1
    if c == 98 { return {k: "assert", a: "b"} }
    if c == 66 { return {k: "assert", a: "B"} }
    if c >= 49 && c <= 57 {
      self.i -= 1
      var save = self.i
      var n = self.number()
      if n <= self.total { return {k: "backref", n: n} }
      if self.unicode { self.fail("no group \\{n}") }
      self.i = save
      // a legacy octal escape or the digit itself
      if c >= 56 { self.i += 1 return {k: "char", c: c} }
      return {k: "char", c: self.octal()}
    }
    if c == 107 && (self.total > 0 || len(self.names) > 0 || self.unicode || self.peek() == 60) {
      if !self.eat(60) { self.fail("\\k needs a <name>") }
      return {k: "backref", n: -1, name: self.groupName()}
    }
    var cls = self.classEscape(c)
    if cls != nil { return {k: "class", ranges: cls, neg: false} }
    return {k: "char", c: self.charEscape(c)}
  }
  fn octal(): num {
    var v = 0
    var k = 0
    while k < 3 && self.peek() >= 48 && self.peek() <= 55 && v * 8 + self.peek() - 48 <= 255 { v = v * 8 + self.peek() - 48 self.i += 1 k += 1 }
    return v
  }
  // \d \w \s and their complements, as ranges; nil for others.
  fn classEscape(c: num): list? {
    if c == 100 { return DIGITS }
    if c == 68 { return complement(DIGITS) }
    if c == 119 { return WORDS }
    if c == 87 { return complement(WORDS) }
    if c == 115 { return SPACES }
    if c == 83 { return complement(SPACES) }
    if (c == 112 || c == 80) && (self.unicode || self.peek() == 123) { self.fail("\\{char(c)}\{...\} (Unicode properties) isn't supported") }
    return nil
  }
  // The code point an escape (after the \, its letter c already read) stands for.
  fn charEscape(c: num): num {
    if c == 110 { return 10 }
    if c == 114 { return 13 }
    if c == 116 { return 9 }
    if c == 118 { return 11 }
    if c == 102 { return 12 }
    if c == 48 && !(self.peek() >= 48 && self.peek() <= 57) { return 0 }
    if c == 48 { if self.unicode { self.fail("bad escape \\0") } self.i -= 1 return self.octal() }
    if c == 120 {
      var v = self.hex(2)
      if v != nil { return v }
      if self.unicode { self.fail("bad escape \\x") }
      return c
    }
    if c == 117 {
      if self.peek() == 123 {
        var save = self.i
        self.i += 1
        var v = 0
        var digits = 0
        while self.hexDigit(self.peek()) >= 0 { v = v * 16 + self.hexDigit(self.peek()) self.i += 1 digits += 1 }
        if digits > 0 && self.eat(125) && v <= 0x10FFFF { return v }
        if self.unicode { self.fail("bad escape \\u\{...\}") }
        self.i = save
        return c
      }
      var v = self.hex(4)
      if v == nil { if self.unicode { self.fail("bad escape \\u") } return c }
      // a surrogate pair written as two \u escapes
      if v >= 0xD800 && v <= 0xDBFF && self.peek() == 92 && self.at(1) == 117 {
        var save = self.i
        self.i += 2
        var lo = self.hex(4)
        if lo != nil && lo >= 0xDC00 && lo <= 0xDFFF { return 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00) }
        self.i = save
      }
      return v
    }
    if c == 99 {
      var l = self.peek()
      if (l >= 97 && l <= 122) || (l >= 65 && l <= 90) { self.i += 1 return l % 32 }
      if self.unicode { self.fail("bad escape \\c") }
      self.i -= 1
      return 92
    }
    if self.unicode {
      var syntax = "^$\\.*+?()[]\{\}|/"
      if !syntax.has(char(c)) && c != 45 { self.fail("bad escape \\{char(c)}") }
    }
    return c
  }
  // After [ : a class.
  fn cls(): map {
    var neg = self.eat(94)
    var ranges = []
    while self.peek() != 93 {
      if self.peek() < 0 { self.fail("a '[' that isn't closed") }
      var a = self.classAtom()
      if typeOf(a) == "list" { for r in a { ranges.push(r) } continue }
      if self.peek() == 45 && self.at(1) != 93 && self.at(1) >= 0 {
        self.i += 1
        var b = self.classAtom()
        if typeOf(b) == "list" {
          if self.unicode { self.fail("a class can't end a range") }
          ranges.push(a) ranges.push(a) ranges.push(45) ranges.push(45)
          for r in b { ranges.push(r) }
          continue
        }
        if b < a { self.fail("range out of order in character class") }
        ranges.push(a) ranges.push(b)
        continue
      }
      ranges.push(a) ranges.push(a)
    }
    self.i += 1
    return {k: "class", ranges: ranges, neg: neg}
  }
  // One member of a class: a code point, or a list of ranges (\d and the like).
  fn classAtom(): any {
    var c = self.peek()
    self.i += 1
    if c != 92 { return c }
    var e = self.peek()
    if e < 0 { self.fail("\\ at end of pattern") }
    self.i += 1
    if e == 98 { return 8 }
    if e == 45 { return 45 }
    if e >= 49 && e <= 57 && !self.unicode { self.i -= 1 return self.octal() }
    var cls = self.classEscape(e)
    if cls != nil { return cls }
    return self.charEscape(e)
  }
}

// The fewest and most bytes a node matches (-1: no limit), for lookbehind.
fn widths(n: map): list {
  var k = n.k
  if k == "char" { var w = n.c < 0x80 ? 1 : n.c < 0x800 ? 2 : n.c < 0x10000 ? 3 : 4 return [w, w] }
  if k == "any" || k == "class" { return [1, 4] }
  if k == "assert" || k == "look" { return [0, 0] }
  if k == "backref" { return [0, -1] }
  if k == "group" { return widths(n.body) }
  if k == "seq" {
    var lo = 0
    var hi = 0
    for it in n.items {
      var w = widths(it)
      lo += w[0]
      hi = hi < 0 || w[1] < 0 ? -1 : hi + w[1]
    }
    return [lo, hi]
  }
  if k == "alt" {
    var lo = -1
    var hi = 0
    for it in n.items {
      var w = widths(it)
      if lo < 0 || w[0] < lo { lo = w[0] }
      hi = hi < 0 || w[1] < 0 ? -1 : w[1] > hi ? w[1] : hi
    }
    return [lo, hi]
  }
  // rep
  var w = widths(n.body)
  return [w[0] * n.min, n.max < 0 || w[1] < 0 ? -1 : w[1] * n.max]
}

// Adds to set (256 bools) each byte a match of n can start with; false if that can't be known (anything goes).
fn firsts(n: map, icase: bool, set: list): bool {
  var k = n.k
  if k == "char" {
    var cs = icase ? [fold(n.c), unfold(n.c)] : [n.c]
    for c in cs { set[char(c).byte(0)] = true }
    return true
  }
  if k == "class" {
    if n.neg { return false }
    var r = n.ranges
    var i = 0
    while i < len(r) {
      var lo = r[i]
      var hi = r[i + 1]
      for c in lo..(hi < 128 ? hi : 127) + 1 { set[c] = true if icase { set[fold(c)] = true set[unfold(c)] = true } }
      if hi >= 128 { for b in 0xC2..0xF5 { set[b] = true } if icase { for c in 0xC0..0xFF { set[char(c).byte(0)] = true } } }
      i += 2
    }
    return true
  }
  if k == "group" { return firsts(n.body, icase, set) }
  if k == "rep" { return firsts(n.body, icase, set) }
  if k == "alt" {
    for it in n.items { if !firsts(it, icase, set) { return false } }
    return true
  }
  if k == "seq" {
    for it in n.items {
      if it.k == "assert" || it.k == "look" { continue }
      if !firsts(it, icase, set) { return false }
      if widths(it)[0] > 0 { return true }
    }
    return false
  }
  return false
}

// The compiled pattern and its matcher (Regex is its public face).
class Program {
  var source: str = ""
  var flags: str = ""
  var groups: num = 0          // capturing groups
  var names: map = {}          // group name -> number
  var ops: list = []
  var xs: list = []
  var ys: list = []
  var classes: list = []       // [ranges, neg] each
  var lookMax: list = []       // per LOOK pc: the sub-pattern's widest match (-1: unbounded); nil elsewhere
  var slots: list = []         // capture starts and ends, then loop marks; -1 unset
  var nslots: num = 0
  var icase: bool = false
  var multiline: bool = false
  var dotAll: bool = false
  var starts: any = nil        // 256 bools: the bytes a match can start with (nil: any, or an empty match)
  var anchored: bool = false   // starts with ^ (not multiline)

  fn init(source: str, flags: str) {
    self.source = source
    self.flags = flags
    var unicode = false
    for i in 0..len(flags) {
      var f = flags[i]
      if f == "i" { self.icase = true }
      else if f == "m" { self.multiline = true }
      else if f == "s" { self.dotAll = true }
      else if f == "u" || f == "v" { unicode = true }
      else { throw "regex /{source}/: unknown flag '{f}'" }
      if flags.slice(0, i).has(f) { throw "regex /{source}/: flag '{f}' twice" }
    }
    var ps = Parser(source, unicode)
    var tree = ps.parse()
    self.groups = ps.groups
    self.names = ps.names
    self.nslots = 2 * (self.groups + 1)
    self.emit(SAVE, 0, 0)
    self.compile(tree)
    self.emit(SAVE, 1, 0)
    self.emit(MATCH, 0, 0)
    for k in 0..self.nslots { self.slots.push(-1) }
    self.prefix(tree)
  }

  fn emit(op: num, x: num, y: num): num {
    if len(self.ops) >= LIMIT { throw "regex /{self.source}/: too large (counted repeats are written out)" }
    self.ops.push(op)
    self.xs.push(x)
    self.ys.push(y)
    self.lookMax.push(nil)
    return len(self.ops) - 1
  }

  // What every match starts with, when that's one byte: lets match() skip ahead.
  fn prefix(tree: map) {
    var n = tree
    while true {
      if n.k == "seq" && len(n.items) > 0 { n = n.items[0] }
      else if n.k == "group" { n = n.body }
      else if n.k == "rep" && n.min > 0 { n = n.body }
      else { break }
    }
    if n.k == "assert" && n.a == "^" && !self.multiline { self.anchored = true }
    if widths(tree)[0] > 0 {
      var set = []
      for b in 0..256 { set.push(false) }
      if firsts(tree, self.icase, set) { self.starts = set }
    }
  }

  fn compile(n: map) {
    var k = n.k
    if k == "char" { self.emit(CHAR, self.icase ? fold(n.c) : n.c, 0) }
    else if k == "any" { self.emit(self.dotAll ? ANYALL : ANY, 0, 0) }
    else if k == "class" {
      var r = n.ranges
      if self.icase {
        // add each letter's other case
        var more = []
        var i = 0
        while i < len(r) {
          var lo = r[i]
          var hi = r[i + 1]
          if hi - lo < 400 { for c in lo..hi + 1 { var f = fold(c) var u = unfold(c) if f != c { more.push(f) more.push(f) } if u != c { more.push(u) more.push(u) } } }
          i += 2
        }
        r = [...r, ...more]
      }
      self.classes.push([r, n.neg])
      self.emit(CLASS, len(self.classes) - 1, 0)
    }
    else if k == "seq" { for it in n.items { self.compile(it) } }
    else if k == "alt" {
      var jumps = []
      for i in 0..len(n.items) {
        if i < len(n.items) - 1 {
          var s = self.emit(SPLIT, 0, 0)
          self.xs[s] = s + 1
          self.compile(n.items[i])
          jumps.push(self.emit(JMP, 0, 0))
          self.ys[s] = len(self.ops)
        } else { self.compile(n.items[i]) }
      }
      for j in jumps { self.xs[j] = len(self.ops) }
    }
    else if k == "group" {
      if n.n < 0 { self.compile(n.body) return }
      self.emit(SAVE, 2 * n.n, 0)
      self.compile(n.body)
      self.emit(SAVE, 2 * n.n + 1, 0)
    }
    else if k == "assert" {
      var a = n.a
      if a == "^" { self.emit(self.multiline ? LINEBEGIN : BEGIN, 0, 0) }
      else if a == "$" { self.emit(self.multiline ? LINEEND : END, 0, 0) }
      else if a == "b" { self.emit(WORDB, 0, 0) }
      else { self.emit(NWORDB, 0, 0) }
    }
    else if k == "backref" {
      var g = n.n
      if g < 0 {
        g = self.names[n.name]
        if g == nil { throw "regex /{self.source}/: no group named '{n.name}'" }
      }
      self.emit(BACKREF, g, 0)
    }
    else if k == "look" {
      var at = self.emit(LOOK, n.kind, 0)
      if n.kind >= 2 { self.lookMax[at] = widths(n.body)[1] }
      self.compile(n.body)
      self.emit(LOOKEND, 0, 0)
      self.ys[at] = len(self.ops)
    }
    else { self.repeat(n) }
  }

  fn repeat(n: map) {
    var body = n.body
    // a group inside is cleared each iteration
    var lo = -1
    var hi = -1
    var inner = self.innerGroups(body)
    if len(inner) == 2 { lo = 2 * inner[0] hi = 2 * inner[1] + 1 }
    var empty = widths(body)[0] == 0
    for i in 0..n.min {
      if lo >= 0 { self.emit(CLEAR, lo, hi) }
      self.compile(body)
    }
    if n.max == n.min { return }
    var mark = -1
    if empty { mark = self.nslots self.nslots += 1 }
    if n.max < 0 {
      var top = self.emit(SPLIT, 0, 0)
      if mark >= 0 { self.emit(SAVE, mark, 0) }
      if lo >= 0 { self.emit(CLEAR, lo, hi) }
      self.compile(body)
      if mark >= 0 { self.emit(CHECK, mark, 0) }
      self.emit(JMP, top, 0)
      var out = len(self.ops)
      if n.lazy { self.xs[top] = out self.ys[top] = top + 1 } else { self.xs[top] = top + 1 self.ys[top] = out }
      return
    }
    var splits = []
    for i in n.min..n.max {
      var s = self.emit(SPLIT, 0, 0)
      splits.push(s)
      if mark >= 0 { self.emit(SAVE, mark, 0) }
      if lo >= 0 { self.emit(CLEAR, lo, hi) }
      self.compile(body)
      if mark >= 0 { self.emit(CHECK, mark, 0) }
    }
    var out = len(self.ops)
    for s in splits {
      if n.lazy { self.xs[s] = out self.ys[s] = s + 1 } else { self.xs[s] = s + 1 self.ys[s] = out }
    }
  }
  // [first, last] capturing group numbers inside n, or [].
  fn innerGroups(n: map): list {
    var found = []
    var stack = [n]
    while len(stack) > 0 {
      var x = stack.pop()
      if x.k == "group" && x.n > 0 { found.push(x.n) }
      if x.k == "seq" || x.k == "alt" { for it in x.items { stack.push(it) } }
      else if x.k == "group" || x.k == "look" || x.k == "rep" { stack.push(x.body) }
    }
    if len(found) == 0 { return [] }
    var a = found[0]
    var b = found[0]
    for g in found { if g < a { a = g } if g > b { b = g } }
    return [a, b]
  }

  fn inClass(ci: num, c: num): bool {
    var cl = self.classes[ci]
    return inRanges(cl[0], c) != cl[1]
  }

  // Runs the program from pc at byte pos of s; the end of the match, or -1. A LOOKEND succeeds only at target (any
  // place if target < 0). slots hold the captures; on failure they're as they were.
  fn run(s: str, pc0: num, pos0: num, target: num): num {
    var ops = self.ops
    var xs = self.xs
    var ys = self.ys
    var slots = self.slots
    var n = len(s)
    var stack = []   // triples: 0, pc, pos (a choice to come back to) or 1, slot, old value
    var pc = pc0
    var pos = pos0
    while true {
      var ok = true
      var op = ops[pc]
      if op == CHAR {
        if pos >= n { ok = false }
        else {
          var b = s.byte(pos)
          if b < 0x80 {
            if self.icase && b >= 65 && b <= 90 { b += 32 }
            if b == xs[pc] { pos += 1 pc += 1 } else { ok = false }
          } else {
            var c = cpAt(s, pos)
            if self.icase { c = fold(c) }
            if c == xs[pc] { pos += widthAt(s, pos) pc += 1 } else { ok = false }
          }
        }
      } else if op == SPLIT {
        stack.push(0) stack.push(ys[pc]) stack.push(pos)
        pc = xs[pc]
      } else if op == JMP { pc = xs[pc] }
      else if op == CLASS {
        if pos >= n { ok = false }
        else {
          var b = s.byte(pos)
          var c = b < 0x80 ? b : cpAt(s, pos)
          if self.inClass(xs[pc], c) { pos += b < 0x80 ? 1 : widthAt(s, pos) pc += 1 } else { ok = false }
        }
      } else if op == SAVE {
        var k = xs[pc]
        stack.push(1) stack.push(k) stack.push(slots[k])
        slots[k] = pos
        pc += 1
      } else if op == ANY || op == ANYALL {
        if pos >= n { ok = false }
        else {
          var b = s.byte(pos)
          if b < 0x80 {
            if op == ANY && (b == 10 || b == 13) { ok = false } else { pos += 1 pc += 1 }
          } else {
            if op == ANY && isTerminator(cpAt(s, pos)) { ok = false } else { pos += widthAt(s, pos) pc += 1 }
          }
        }
      } else if op == MATCH { return pos }
      else if op == CHECK { if slots[xs[pc]] == pos { ok = false } else { pc += 1 } }
      else if op == CLEAR {
        for k in xs[pc]..ys[pc] + 1 {
          if slots[k] != -1 { stack.push(1) stack.push(k) stack.push(slots[k]) slots[k] = -1 }
        }
        pc += 1
      }
      else if op == BEGIN { if pos == 0 { pc += 1 } else { ok = false } }
      else if op == END { if pos == n { pc += 1 } else { ok = false } }
      else if op == LINEBEGIN {
        if pos == 0 || s.byte(pos - 1) == 10 || s.byte(pos - 1) == 13 || (pos >= 3 && s.byte(pos - 3) == 0xE2 && isTerminator(cpAt(s, pos - 3))) { pc += 1 } else { ok = false }
      } else if op == LINEEND {
        if pos == n || isTerminator(cpAt(s, pos)) { pc += 1 } else { ok = false }
      } else if op == WORDB || op == NWORDB {
        var a = pos > 0 && isWordByte(s.byte(pos - 1))
        var b = pos < n && isWordByte(s.byte(pos))
        if (a != b) == (op == WORDB) { pc += 1 } else { ok = false }
      } else if op == BACKREF {
        var g = xs[pc]
        var st = slots[2 * g]
        var en = slots[2 * g + 1]
        if st < 0 || en < 0 { pc += 1 }
        else {
          var l = en - st
          if pos + l > n { ok = false }
          else {
            var same = true
            for k in 0..l {
              var a = s.byte(st + k)
              var b = s.byte(pos + k)
              if a != b && !(self.icase && fold(a) == fold(b)) { same = false break }
            }
            if same { pos += l pc += 1 } else { ok = false }
          }
        }
      } else if op == LOOK {
        var kind = xs[pc]
        var old = slots.slice(0, len(slots))
        var found = false
        if kind < 2 { found = self.run(s, pc + 1, pos, -1) >= 0 }
        else {
          var most = self.lookMax[pc]
          var from = most < 0 || pos - most < 0 ? 0 : pos - most
          var j = pos
          while j >= from {
            if boundary(s, j) && self.run(s, pc + 1, j, pos) >= 0 { found = true break }
            j -= 1
          }
        }
        var want = kind == 0 || kind == 2
        if found && want {
          // keep its captures, undone when this path backtracks
          for k in 0..len(slots) { if slots[k] != old[k] { stack.push(1) stack.push(k) stack.push(old[k]) } }
          pc = ys[pc]
        } else if found {
          for k in 0..len(slots) { slots[k] = old[k] }
          ok = false
        } else if want { ok = false }
        else { pc = ys[pc] }
      } else if op == LOOKEND {
        if target < 0 || pos == target { return pos }
        ok = false
      }
      if !ok {
        // back to the last choice, undoing slot changes on the way
        var resumed = false
        while len(stack) > 0 {
          var v = stack.pop()
          var a = stack.pop()
          var kind = stack.pop()
          if kind == 0 { pc = a pos = v resumed = true break }
          slots[a] = v
        }
        if !resumed { return -1 }
      }
    }
    return -1
  }

  fn result(s: str): map {
    var gs = []
    for g in 0..self.groups + 1 {
      var a = self.slots[2 * g]
      var b = self.slots[2 * g + 1]
      gs.push(a >= 0 && b >= 0 ? s.slice(a, b) : nil)
    }
    var named = {}
    for name in self.names.keys() { named[name] = gs[self.names[name]] }
    return {start: self.slots[0], end: self.slots[1], text: gs[0], groups: gs, named: named, spans: self.spans()}
  }
  fn spans(): list {
    var out = []
    for g in 0..self.groups + 1 {
      var a = self.slots[2 * g]
      var b = self.slots[2 * g + 1]
      out.push(a >= 0 && b >= 0 ? [a, b] : nil)
    }
    return out
  }
  fn reset() { for k in 0..len(self.slots) { self.slots[k] = -1 } while len(self.slots) < self.nslots { self.slots.push(-1) } }

  // The match starting exactly at byte at of s, or nil.
  fn matchAt(s: str, at: num): map? {
    if at < 0 || at > len(s) { return nil }
    self.reset()
    if self.run(s, 0, at, -1) < 0 { return nil }
    return self.result(s)
  }
  // The first match at or after byte from (0 if left out) of s, or nil: {start, end, text, groups (groups[0] the
  // whole match; nil: a group that took no part), named, spans ([start, end] per group, or nil)}.
  fn match(s: str, from?: num): map? {
    var i = from ?? 0
    var n = len(s)
    if i < 0 { i = 0 }
    while i <= n {
      var set = self.starts
      if set != nil {
        while i < n && !set[s.byte(i)] { i += 1 }
        if i >= n { return nil }
      }
      if boundary(s, i) {
        self.reset()
        if self.run(s, 0, i, -1) >= 0 { return self.result(s) }
      }
      if self.anchored { return nil }
      i += 1
    }
    return nil
  }
  // Does s have a match?
  fn test(s: str): bool { return self.match(s, 0) != nil }
  // Every match, left to right, not overlapping (after an empty match the next starts a character on).
  fn all(s: str): list {
    var out = []
    var i = 0
    while i <= len(s) {
      var m = self.match(s, i)
      if m == nil { break }
      out.push(m)
      i = m.end > m.start ? m.end : m.end + (m.end < len(s) ? widthAt(s, m.end) : 1)
    }
    return out
  }
  // s with matches replaced (all, or the first count): with is a fn(match): str, or a str where $& is the match,
  // $1..$99 and $<name> its groups, $` and $' what's before and after it, $$ a $.
  fn replace(s: str, with: any, count?: num): str {
    var parts = []
    var at = 0
    var done = 0
    for m in self.all(s) {
      if count != nil && done >= count { break }
      parts.push(s.slice(at, m.start))
      parts.push(typeOf(with) == "string" ? expand(with, m, s) : str(with(m)))
      at = m.end
      done += 1
    }
    parts.push(s.slice(at, len(s)))
    return parts.join("")
  }
  // The pieces of s between matches, each match's groups in between (as JavaScript's split; an empty match at the
  // very start or end splits nothing). At most limit pieces if given.
  fn split(s: str, limit?: num): list {
    var out = []
    var most = limit ?? 1e300
    if most <= 0 { return out }
    if len(s) == 0 { return self.matchAt(s, 0) != nil ? [] : [""] }
    var p = 0   // start of the current piece
    var q = 0   // where to try a match
    while q < len(s) {
      var m = self.matchAt(s, q)
      if m == nil || m.end == p { q += widthAt(s, q) continue }
      out.push(s.slice(p, q))
      if len(out) >= most { return out }
      for g in 1..len(m.groups) {
        out.push(m.groups[g])
        if len(out) >= most { return out }
      }
      p = m.end
      q = p
    }
    out.push(s.slice(p, len(s)))
    return out
  }
}

// A compiled pattern. groups: how many capturing groups; names: group name -> number.
pub class Regex {
  var source: str = ""
  var flags: str = ""
  var groups: num = 0
  var names: map = {}
  var prog: any = nil
  fn init(source: str, flags: str) {
    self.prog = Program(source, flags)
    self.source = source
    self.flags = flags
    self.groups = self.prog.groups
    self.names = self.prog.names
  }
  // The first match at or after byte from (0 if left out) of s, or nil: {start, end, text, groups (groups[0] the
  // whole match; nil: a group that took no part), named, spans ([start, end] per group, or nil)}.
  fn match(s: str, from?: num): map? { return self.prog.match(s, from) }
  // The match starting exactly at byte at of s, or nil.
  fn matchAt(s: str, at: num): map? { return self.prog.matchAt(s, at) }
  // Does s have a match?
  fn test(s: str): bool { return self.prog.match(s, 0) != nil }
  // Every match, left to right, not overlapping (after an empty match the next starts a character on).
  fn all(s: str): list { return self.prog.all(s) }
  // s with matches replaced (all, or the first count): with is a fn(match): str, or a str where $& is the match,
  // $1..$99 and $<name> its groups, $` and $' what's before and after it, $$ a $.
  fn replace(s: str, with: any, count?: num): str { return self.prog.replace(s, with, count) }
  // The pieces of s between matches, each match's groups in between (as JavaScript's split; an empty match at the
  // very start or end splits nothing). At most limit pieces if given.
  fn split(s: str, limit?: num): list { return self.prog.split(s, limit) }
}

// The replacement text with $ patterns filled from match m of s.
pub fn expand(with: str, m: map, s: str): str {
  if !with.has("$") { return with }
  var out = []
  var i = 0
  var n = len(with)
  var ng = len(m.groups)
  while i < n {
    var c = with[i]
    if c != "$" || i + 1 >= n { out.push(c) i += 1 continue }
    var d = with[i + 1]
    if d == "$" { out.push("$") i += 2 }
    else if d == "&" { out.push(m.text) i += 2 }
    else if d == "`" { out.push(s.slice(0, m.start)) i += 2 }
    else if d == "'" { out.push(s.slice(m.end, len(s))) i += 2 }
    else if d == "<" && len(m.named) > 0 {
      var close = with.slice(i, n).find(">")
      if close < 0 { out.push("$<") i += 2 continue }
      var name = with.slice(i + 2, i + close)
      out.push(m.named[name] ?? "")
      i += close + 1
    } else if d >= "0" && d <= "9" {
      var one = d.byte(0) - 48
      var two = i + 2 < n && with[i + 2] >= "0" && with[i + 2] <= "9" ? one * 10 + with.byte(i + 2) - 48 : -1
      if two >= 1 && two < ng { out.push(m.groups[two] ?? "") i += 3 }
      else if one >= 1 && one < ng { out.push(m.groups[one] ?? "") i += 2 }
      else { out.push("$") i += 1 }
    } else { out.push("$") i += 1 }
  }
  return out.join("")
}

// Compiles pattern with flags (any of i m s u; "" if left out). A pattern that isn't valid throws
// "regex /pattern/: what's wrong".
pub fn compile(pattern: str, flags?: str): Regex { return Regex(pattern, flags ?? "") }

// s with every character that means something in a pattern escaped.
pub fn escape(s: str): str {
  var out = []
  var special = "^$\\.*+?()[]\{\}|/-"
  for i in 0..len(s) {
    var c = s[i]
    if special.has(c) { out.push("\\") }
    out.push(c)
  }
  return out.join("")
}
