// JavaScript's semantics over fut values: what code translated from TypeScript (tools/ts) calls where JS and fut
// differ, and what anyone porting JS can use. The values are fut's own: undefined and null are both nil, an array a
// list, an object a map or a class instance. Strings index by bytes (JS: UTF-16 units), the same for ASCII text.
// Callbacks get as many of JS's arguments (value, index, list) as they take, as in JS.

import "std/strings"
import "std/math"
import "std/regex"

var inf = 1 / 0

// ---- operators

// JS truthiness: nil, false, 0, NaN and "" are falsy (fut's: only nil and false).
pub fn truthy(x: any): bool ! {
  return !(x == nil || x == false || x == 0 || x == "" || x != x)
}

// JS a % b: the remainder takes a's sign (fut's % takes b's).
pub fn rem(a: num, b: num): num ! {
  if b == inf || b == -inf { return a == inf || a == -inf ? a - a : a }
  var r = a % b
  if r != 0 && (r < 0) != (a < 0) { r -= b }
  return r
}

// JS ToInt32: x as a whole number wrapped into -2^31..2^31-1 (NaN and infinities: 0), as JS's bitwise ops take it.
pub fn toInt32(x: num): num ! {
  if x >= -2147483648 && x <= 2147483647 && x == int(x) { return x }
  if x != x || x == inf || x == -inf { return 0 }
  var n = int(x) % 4294967296
  return n >= 2147483648 ? n - 4294967296 : n
}

// JS ToUint32: x as a whole number wrapped into 0..2^32-1, as >>> takes it.
pub fn toUint32(x: num): num ! {
  if x >= 0 && x <= 4294967295 && x == int(x) { return x }
  if x != x || x == inf || x == -inf { return 0 }
  return int(x) % 4294967296
}

// JS a & b.
pub fn band(a: num, b: num): num ! { return toInt32(a) & toInt32(b) }
// JS a | b (x | 0 is toInt32(x)).
pub fn bor(a: num, b: num): num ! { return toInt32(a) | toInt32(b) }
// JS a ^ b.
pub fn bxor(a: num, b: num): num ! { return toInt32(a) ^ toInt32(b) }
// JS ~a.
pub fn bnot(a: num): num ! { return ~toInt32(a) }
// JS a << b.
pub fn shl(a: num, b: num): num ! { return toInt32(toInt32(a) << (toUint32(b) & 31)) }
// JS a >> b.
pub fn shr(a: num, b: num): num ! { return toInt32(a) >> (toUint32(b) & 31) }
// JS a >>> b.
pub fn ushr(a: num, b: num): num ! { return toUint32(a) >> (toUint32(b) & 31) }

// JS a + b on values of any type: text if either is text or an object, else numbers.
pub fn add(a: any, b: any): any ! {
  var ta = typeOf(a)
  var tb = typeOf(b)
  if ta == "number" && tb == "number" { return a + b }
  if ta == "string" && tb == "string" { return a + b }
  if scalar(ta) && scalar(tb) { return toNumber(a) + toNumber(b) }
  return string(a) + string(b)
}
fn scalar(t: str): bool ! { return t == "number" || t == "bool" || t == "nil" }

// JS typeof x: "undefined" (nil, for null too), "boolean", "number", "string", "function" (classes too), "object".
pub fn typeof(x: any): str ! {
  var t = typeOf(x)
  if t == "nil" { return "undefined" }
  if t == "bool" { return "boolean" }
  if t == "number" || t == "string" { return t }
  if t == "function" || t == "class" { return "function" }
  return "object"
}

// JS x.length: len() of a str or list, else x's length field.
pub fn length(x: any): any {
  var t = typeOf(x)
  if t == "string" || t == "list" || t == "u8s" { return len(x) }
  return x.length
}

// JS String(x): "undefined", "NaN", "1e+21", "1,2", "[object Object]", or an instance's toString().
pub fn string(x: any): str {
  var t = typeOf(x)
  if t == "string" { return x }
  if t == "number" { return numberText(x) }
  if t == "nil" { return "undefined" }
  if t == "bool" { return x ? "true" : "false" }
  if t == "list" { return join(x, ",") }
  if t == "u8s" { return bufferText(x, "utf8") }  // (a Buffer's: its text; a Uint8Array would be "1,2,3")
  if t == "instance" {
    try { return x.toString() } catch e { return "[object Object]" }
  }
  if t == "function" || t == "class" { return "function" }
  return "[object Object]"
}

// A number as JS writes it: NaN, Infinity, 0 for -0, 1e+21.
pub fn numberText(n: num): str ! {
  if n != n { return "NaN" }
  if n == inf { return "Infinity" }
  if n == -inf { return "-Infinity" }
  if n == 0 { return "0" }
  var s = str(n)
  var e = s.find("e")
  if e >= 0 && s[e + 1] != "-" { return s.slice(0, e + 1) + "+" + s.slice(e + 1, s.len()) }
  return s
}

// JS Number(x): text parsed ("" and spaces: 0; not a number: NaN), true 1, false 0, nil NaN, a list by its text.
pub fn toNumber(x: any): num ! {
  var t = typeOf(x)
  if t == "number" { return x }
  if t == "bool" { return x ? 1 : 0 }
  if t == "string" {
    var s = x.trim()
    if s == "" { return 0 }
    if s == "Infinity" || s == "+Infinity" { return inf }
    if s == "-Infinity" { return -inf }
    var n = parseNum(s)
    return n == nil ? inf - inf : n
  }
  if t == "list" { return toNumber(join(x, ",")) }
  return inf - inf
}

// ---- errors

// JS's Error: name, message, cause. A caught fut error (a str) becomes one through caught(e).
pub class Error {
  var name: str = "Error"
  var message: str = ""
  var stack: str = ""
  var cause: any = nil
  fn init(message?: any, options?: map) {
    self.message = message == nil ? "" : string(message)
    if options != nil { self.cause = options.cause }
  }
  fn toString(): str { return self.message == "" ? self.name : "{self.name}: {self.message}" }
}
pub class TypeError : Error {
  fn init(message?: any, options?: map) { super.init(message, options) self.name = "TypeError" }
}
pub class RangeError : Error {
  fn init(message?: any, options?: map) { super.init(message, options) self.name = "RangeError" }
}
pub class SyntaxError : Error {
  fn init(message?: any, options?: map) { super.init(message, options) self.name = "SyntaxError" }
}

class Thrown {
  var value: str = ""
  fn init(v: str) { self.value = v }
  fn toString(): str { return self.value }
}

// What JS `throw v` throws: v itself, but a str in a box, so caught() can tell it from a fut error.
pub fn thrown(v: any): any ! { return typeOf(v) == "string" ? Thrown(v) : v }

// What JS `catch (e)` binds: a thrown(v)'s v; a fut error (a str) as an Error (a TypeError for what JS raises one
// for: a field of nil, a call of a non-function, an operator on the wrong types); anything else as it is.
pub fn caught(e: any): any {
  if isa(e, Thrown) { return e.value }
  if typeOf(e) != "string" { return e }
  if e.has("nil has no") || e.has("on nil") || e.has("index nil") || e.has("cannot call") || e.has("bad operand") || e.has("has no method") || e.has("to call") { return TypeError(e) }
  return Error(e)
}

// ---- callbacks

fn most(f: fn): num ! {  // how many of up to 4 arguments to pass f
  var a = arity(f)[1]
  return a == nil || a > 4 ? 4 : a
}
fn call(f: fn, k: num, a: any, b: any, c: any, d: any): any {
  if k >= 4 { return f(a, b, c, d) }
  if k == 3 { return f(a, b, c) }
  if k == 2 { return f(a, b) }
  if k == 1 { return f(a) }
  return f()
}

// ---- arrays (and the methods strings share with them)

fn index(i: any, n: num, d: num): num ! {  // a slice-style index: nil is d, negative counts from the end, clamped to 0..n
  if i == nil { return d }
  i = int(i)
  if i != i { return 0 }
  if i < 0 { i = n + i  if i < 0 { return 0 } }
  return i > n ? n : i
}

// JS x.slice(a, b) of a list or str: negative indexes count from the end.
pub fn slice(x: any, a?: num, b?: num): any ! {
  if typeOf(x) == "map" { x = listed(x) }
  var n = len(x)
  return x.slice(index(a, n, 0), index(b, n, n))
}

// JS x.at(i): negative counts from the end; out of range: nil.
pub fn at(x: any, i: num): any ! {
  if typeOf(x) == "map" { x = listed(x) }
  var n = len(x)
  i = int(i)
  if i < 0 { i += n }
  if i < 0 || i >= n || i != i { return nil }
  return x[i]
}

// JS x.indexOf(v, from) of a list (===) or str (a part of it); -1 if none.
pub fn indexOf(x: any, v: any, from?: num): num ! {
  var n = len(x)
  var i = index(from, n, 0)
  if typeOf(x) == "string" {
    var at = x.slice(i, n).find(v)
    return at < 0 ? -1 : at + i
  }
  while i < n { if x[i] == v { return i } i += 1 }
  return -1
}

// JS x.lastIndexOf(v, from) of a list or str; -1 if none.
pub fn lastIndexOf(x: any, v: any, from?: num): num ! {
  var n = len(x)
  var i = from == nil ? n - 1 : index(from, n, 0)
  if typeOf(x) == "string" {
    var k = v.len()
    if i > n - k { i = n - k }
    while i >= 0 { if x.slice(i, i + k) == v { return i } i -= 1 }
    return -1
  }
  if i >= n { i = n - 1 }
  while i >= 0 { if x[i] == v { return i } i -= 1 }
  return -1
}

// JS x.includes(v, from) of a list (NaN finds NaN) or str.
pub fn includes(x: any, v: any, from?: num): bool ! {
  if typeOf(x) == "string" { return indexOf(x, v, from) >= 0 }
  var n = len(x)
  var i = index(from, n, 0)
  while i < n { if x[i] == v || (v != v && x[i] != x[i]) { return true } i += 1 }
  return false
}

// JS x.concat(...more): a str joined with each one's text, or a new list with each list's items (other values as items).
pub fn concat(x: any, ...more): any {
  if typeOf(x) == "string" {
    var parts = [x]
    for m in more { parts.push(string(m)) }
    return parts.join("")
  }
  var out = x.slice(0, len(x))
  for m in more {
    if typeOf(m) == "list" { for v in m { out.push(v) } } else { out.push(m) }
  }
  return out
}

// JS l.join(sep): each item's text (nil: ""), between them sep (default ",").
pub fn join(l: list, sep?: str): str {
  var parts = []
  for x in l { parts.push(x == nil ? "" : string(x)) }
  return parts.join(sep ?? ",")
}

// JS l.push(...xs): the new length.
pub fn push(l: list, ...xs): num ! {
  for x in xs { l.push(x) }
  return len(l)
}

// JS l.pop(): the last item, nil if l is empty.
pub fn pop(l: list): any ! { return len(l) == 0 ? nil : l.pop() }

// JS l.shift(): the first item, removed (nil if l is empty).
pub fn shift(l: list): any ! {
  var n = len(l)
  if n == 0 { return nil }
  var first = l[0]
  for i in 1..n { l[i - 1] = l[i] }
  l.pop()
  return first
}

// JS l.unshift(...xs): xs put in front; the new length.
pub fn unshift(l: list, ...xs): num ! {
  var n = len(l)
  var k = len(xs)
  for x in xs { l.push(nil) }
  var i = n - 1
  while i >= 0 { l[i + k] = l[i] i -= 1 }
  for j in 0..k { l[j] = xs[j] }
  return len(l)
}

// JS l.splice(start, count, ...items): removes count items at start (all to the end without count), puts items
// there; the removed items.
pub fn splice(l: list, start: num, ...rest): list ! {
  var n = len(l)
  var s = index(start, n, 0)
  var count = n - s
  if len(rest) > 0 {
    count = rest[0] == nil ? 0 : int(rest[0])
    if count != count || count < 0 { count = 0 }
    if count > n - s { count = n - s }
  }
  var removed = l.slice(s, s + count)
  var tail = l.slice(s + count, n)
  while len(l) > s { l.pop() }
  for i in 1..len(rest) { l.push(rest[i]) }
  for x in tail { l.push(x) }
  return removed
}

// JS l.reverse(): l, reversed in place.
pub fn reverse(l: list): list ! {
  var i = 0
  var j = len(l) - 1
  while i < j { var t = l[i] l[i] = l[j] l[j] = t i += 1 j -= 1 }
  return l
}

// JS l.fill(v, a, b): l with v at a..b (default all), in place.
pub fn fill(l: list, v: any, a?: num, b?: num): list ! {
  var n = len(l)
  for i in index(a, n, 0)..index(b, n, n) { l[i] = v }
  return l
}

// JS l.sort(cmp): l sorted in place, stably; cmp(a, b) < 0 puts a first. Without cmp, by each item's text (so 10
// before 9, as in JS). nil items go last either way.
pub fn sort(l: list, cmp?: fn): list {
  var items = []
  var nils = 0
  for x in l { if x == nil { nils += 1 } else { items.push(x) } }
  var sorted = nil
  if cmp == nil {
    var keyed = []
    for x in items { keyed.push([string(x), x]) }
    keyed = mergeSort(keyed, fn(a, b) { return a[0] > b[0] })
    sorted = []
    for p in keyed { sorted.push(p[1]) }
  } else {
    var k = most(cmp)
    sorted = mergeSort(items, fn(a, b) { return call(cmp, k, a, b, nil, nil) > 0 })
  }
  for i in 0..len(sorted) { l[i] = sorted[i] }
  for i in len(sorted)..len(l) { l[i] = nil }
  return l
}
fn mergeSort(xs: list, after: fn): list {  // stable: an item moves past another only when after(it, other)
  var n = len(xs)
  var a = xs
  var b = xs.slice(0, n)
  var w = 1
  while w < n {
    var lo = 0
    while lo < n {
      var mid = lo + w < n ? lo + w : n
      var hi = lo + 2 * w < n ? lo + 2 * w : n
      var i = lo
      var j = mid
      var k = lo
      while k < hi {
        if i < mid && (j >= hi || !after(a[i], a[j])) { b[k] = a[i] i += 1 } else { b[k] = a[j] j += 1 }
        k += 1
      }
      lo = hi
    }
    var t = a
    a = b
    b = t
    w *= 2
  }
  return a
}

// JS l.map(f): f(item, index, l) of each item.
pub fn map(l: list, f: fn): list {
  var k = most(f)
  var out = []
  for i in 0..len(l) { out.push(call(f, k, l[i], i, l, nil)) }
  return out
}

// JS l.filter(f): the items f(item, index, l) is truthy for.
pub fn filter(l: list, f: fn): list {
  var k = most(f)
  var out = []
  for i in 0..len(l) { if truthy(call(f, k, l[i], i, l, nil)) { out.push(l[i]) } }
  return out
}

// JS l.forEach(f).
pub fn forEach(l: list, f: fn) {
  var k = most(f)
  for i in 0..len(l) { call(f, k, l[i], i, l, nil) }
}

// JS l.find(f): the first item f is truthy for, or nil.
pub fn find(l: list, f: fn): any {
  var i = findIndex(l, f)
  return i < 0 ? nil : l[i]
}

// JS l.findIndex(f): the first index f is truthy for, or -1.
pub fn findIndex(l: list, f: fn): num {
  var k = most(f)
  for i in 0..len(l) { if truthy(call(f, k, l[i], i, l, nil)) { return i } }
  return -1
}

// JS l.findLast(f).
pub fn findLast(l: list, f: fn): any {
  var i = findLastIndex(l, f)
  return i < 0 ? nil : l[i]
}

// JS l.findLastIndex(f).
pub fn findLastIndex(l: list, f: fn): num {
  var k = most(f)
  var i = len(l) - 1
  while i >= 0 { if truthy(call(f, k, l[i], i, l, nil)) { return i } i -= 1 }
  return -1
}

// JS l.some(f).
pub fn some(l: list, f: fn): bool { return findIndex(l, f) >= 0 }

// JS l.every(f).
pub fn every(l: list, f: fn): bool {
  var k = most(f)
  for i in 0..len(l) { if !truthy(call(f, k, l[i], i, l, nil)) { return false } }
  return true
}

// JS l.reduce(f, start): f(acc, item, index, l) over the items; without start, the first item starts (an empty l
// then throws a TypeError). reduce(l, f, nil) starts from nil.
pub fn reduce(l: list, f: fn, ...start): any {
  var k = most(f)
  var i = 0
  var acc = nil
  if len(start) > 0 { acc = start[0] } else {
    if len(l) == 0 { throw TypeError("Reduce of empty array with no initial value") }
    acc = l[0]
    i = 1
  }
  while i < len(l) { acc = call(f, k, acc, l[i], i, l) i += 1 }
  return acc
}

// JS l.reduceRight(f, start).
pub fn reduceRight(l: list, f: fn, ...start): any {
  var k = most(f)
  var i = len(l) - 1
  var acc = nil
  if len(start) > 0 { acc = start[0] } else {
    if len(l) == 0 { throw TypeError("Reduce of empty array with no initial value") }
    acc = l[i]
    i -= 1
  }
  while i >= 0 { acc = call(f, k, acc, l[i], i, l) i -= 1 }
  return acc
}

// JS l.flat(depth): lists inside l spread into it, depth levels deep (default 1).
pub fn flat(l: list, depth?: num): list ! {
  var out = []
  flatInto(out, l, depth ?? 1)
  return out
}
fn flatInto(out: list, l: list, depth: num) ! {
  for x in l {
    if depth >= 1 && typeOf(x) == "list" { flatInto(out, x, depth - 1) } else { out.push(x) }
  }
}

// JS l.flatMap(f): map, then a list result spreads into the result.
pub fn flatMap(l: list, f: fn): list {
  var k = most(f)
  var out = []
  for i in 0..len(l) {
    var r = call(f, k, l[i], i, l, nil)
    if typeOf(r) == "list" { for x in r { out.push(x) } } else { out.push(r) }
  }
  return out
}

// JS Array.from(x, f): a new list of a list's items, a str's characters, a Map's [key, value]s, a Set's values, or
// an array-like map's ({length: n} and its "0".."n-1"; nil where missing); then f(item, index) of each.
pub fn from(x: any, f?: fn): list {
  var t = typeOf(x)
  var out = []
  if t == "list" { out = x.slice(0, len(x)) }
  else if t == "string" { out = chars(x) }
  else if isa(x, Map) { out = x.entries() }
  else if isa(x, Set) { out = x.values() }
  else if t == "map" && x.length != nil { out = listed(x) }
  else if t == "u8s" { out = x.toList() }
  else { throw TypeError("Array.from: can't make a list of a {typeOf(x)}") }
  if f == nil { return out }
  var k = most(f)
  for i in 0..len(out) { out[i] = call(f, k, out[i], i, nil, nil) }
  return out
}

// JS Array.isArray(x).
pub fn isArray(x: any): bool ! { return typeOf(x) == "list" }

// JS x.entries() of a list ([index, item]s) or Object.entries(x) of a map ([key, value]s).
pub fn entries(x: any): list ! {
  var out = []
  if typeOf(x) == "list" { for i in 0..len(x) { out.push([i, x[i]]) } return out }
  for k in x.keys() { out.push([k, x[k]]) }
  return out
}

// ---- strings

// s's characters, each a whole UTF-8 sequence (for ASCII text, its bytes).
pub fn chars(s: str): list ! {
  var out = []
  var i = 0
  var n = s.len()
  while i < n {
    var b = s.byte(i)
    var k = b < 0xc0 ? 1 : b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4
    out.push(s.slice(i, i + k))
    i += k
  }
  return out
}

// JS s.charAt(i): "" out of range.
pub fn charAt(s: str, i?: num): str ! {
  var k = int(i ?? 0)
  return k >= 0 && k < s.len() ? s[k] : ""
}

// JS s.charCodeAt(i): the byte at i (a UTF-16 unit for ASCII), NaN out of range.
pub fn charCodeAt(s: str, i?: num): num ! {
  var k = int(i ?? 0)
  return k >= 0 && k < s.len() ? s.byte(k) : inf - inf
}

// JS s.codePointAt(i): the character starting at byte i, nil out of range.
pub fn codePointAt(s: str, i?: num): any ! {
  var k = int(i ?? 0)
  if k < 0 || k >= s.len() { return nil }
  var b = s.byte(k)
  if b < 0x80 || b >= 0xf8 { return b }
  var n = b < 0xe0 ? 1 : b < 0xf0 ? 2 : 3
  var c = b & (0x3f >> n)
  for j in 1..n + 1 { if k + j < s.len() { c = c * 64 + (s.byte(k + j) & 0x3f) } }
  return c
}

// JS String.fromCharCode(...codes) (and fromCodePoint): each code's character, UTF-8.
pub fn fromCharCode(...codes): str ! {
  var parts = []
  for c in codes { parts.push(char(c)) }
  return parts.join("")
}

// JS s.startsWith(part, at).
pub fn startsWith(s: str, part: str, at?: num): bool ! {
  var i = index(at, s.len(), 0)
  if at != nil && at < 0 { i = 0 }
  return s.slice(i, i + part.len()) == part
}

// JS s.endsWith(part, end).
pub fn endsWith(s: str, part: str, end?: num): bool ! {
  var e = end == nil ? s.len() : int(end)
  if e > s.len() { e = s.len() }
  if e < 0 || e != e { e = 0 }
  return part.len() <= e && s.slice(e - part.len(), e) == part
}

// JS s.substring(a, b): indexes clamped to 0..len (NaN 0), swapped if a > b.
pub fn substring(s: str, a: num, b?: num): str ! {
  var n = s.len()
  var i = clamp(a, n)
  var j = b == nil ? n : clamp(b, n)
  return i > j ? s.slice(j, i) : s.slice(i, j)
}
fn clamp(i: num, n: num): num ! {
  i = int(i)
  if i != i || i < 0 { return 0 }
  return i > n ? n : i
}

// JS s.substr(start, count).
pub fn substr(s: str, start: num, count?: num): str ! {
  var i = index(start, s.len(), 0)
  var c = count == nil ? s.len() - i : clamp(count, s.len())
  return s.slice(i, i + c)
}

// JS s.toUpperCase() (ASCII letters).
pub fn toUpperCase(s: str): str ! { return strings.upper(s) }
// JS s.toLowerCase() (ASCII letters).
pub fn toLowerCase(s: str): str ! { return strings.lower(s) }

fn space(c: num): bool ! { return c == 32 || (c >= 9 && c <= 13) }

// JS s.trim(): without leading and trailing spaces, tabs and newlines.
pub fn trim(s: str): str ! { return trimEnd(trimStart(s)) }

// JS s.trimStart().
pub fn trimStart(s: str): str ! {
  var i = 0
  while i < s.len() && space(s.byte(i)) { i += 1 }
  return s.slice(i, s.len())
}

// JS s.trimEnd().
pub fn trimEnd(s: str): str ! {
  var j = s.len()
  while j > 0 && space(s.byte(j - 1)) { j -= 1 }
  return s.slice(0, j)
}

// JS s.split(sep, limit): sep nil gives [s], "" each character; a RegExp splits at its matches (groups kept).
pub fn split(s: str, sep?: any, limit?: num): list ! {
  if isa(sep, RegExp) { return sep.re.split(s, limit == nil ? nil : toUint32(limit)) }
  var out = sep == nil ? [s] : sep == "" ? chars(s) : s.split(sep)
  if limit != nil && limit < len(out) { return out.slice(0, toUint32(limit)) }
  return out
}

// JS s.padStart(n, fill): fill (default " ") repeated and cut to make s n bytes long.
pub fn padStart(s: str, n: num, fill?: str): str ! { return pad(s, n, fill ?? " ") + s }
// JS s.padEnd(n, fill).
pub fn padEnd(s: str, n: num, fill?: str): str ! { return s + pad(s, n, fill ?? " ") }
fn pad(s: str, n: num, fill: str): str ! {
  var k = int(n) - s.len()
  if k <= 0 || fill == "" { return "" }
  return strings.repeat(fill, int(k / fill.len()) + 1).slice(0, k)
}

// JS s.repeat(n).
pub fn repeat(s: str, n: num): str {
  if n < 0 || n == inf { throw RangeError("Invalid count value: {numberText(n)}") }
  return strings.repeat(s, int(n))
}

// JS s.replace(part, with): the first part replaced (a RegExp: its first match, or each if global); with is a str (its $&, $`, $', $$ as JS's) or a function
// f(part, at, s) giving the text.
pub fn replace(s: str, part: any, with: any): str {
  if isa(part, RegExp) { return part.replaceIn(s, with) }
  var at = s.find(part)
  if at < 0 { return s }
  return s.slice(0, at) + replacement(s, part, at, with) + s.slice(at + part.len(), s.len())
}

// JS s.replaceAll(part, with): every part replaced.
pub fn replaceAll(s: str, part: any, with: any): str {
  if isa(part, RegExp) {
    if !part.global { throw TypeError("replaceAll must be called with a global RegExp") }
    return part.replaceIn(s, with)
  }
  if part == "" {
    var out = []
    var cs = chars(s)
    for i in 0..len(cs) + 1 {
      out.push(replacement(s, "", i, with))
      if i < len(cs) { out.push(cs[i]) }
    }
    return out.join("")
  }
  var out = []
  var from = 0
  while true {
    var at = indexOf(s, part, from)
    if at < 0 { break }
    out.push(s.slice(from, at))
    out.push(replacement(s, part, at, with))
    from = at + part.len()
  }
  out.push(s.slice(from, s.len()))
  return out.join("")
}
fn replacement(s: str, part: str, at: num, with: any): str {
  if typeOf(with) != "string" { return string(call(with, most(with), part, at, s, nil)) }
  if !with.has("$") { return with }
  var out = []
  var i = 0
  while i < with.len() {
    var c = with[i]
    var d = i + 1 < with.len() ? with[i + 1] : ""
    if c == "$" && d == "$" { out.push("$") i += 2 }
    else if c == "$" && d == "&" { out.push(part) i += 2 }
    else if c == "$" && d == "`" { out.push(s.slice(0, at)) i += 2 }
    else if c == "$" && d == "'" { out.push(s.slice(at + part.len(), s.len())) i += 2 }
    else { out.push(c) i += 1 }
  }
  return out.join("")
}

// JS a.localeCompare(b), by bytes: -1, 0 or 1.
pub fn localeCompare(a: str, b: str): num ! { return a < b ? -1 : a > b ? 1 : 0 }

// ---- objects

// JS Object.keys(m) of a map (a list: its indexes, as text).
pub fn keys(m: any): list ! {
  if typeOf(m) == "list" {
    var out = []
    for i in 0..len(m) { out.push(str(i)) }
    return out
  }
  return m.keys()
}

// JS Object.values(m) of a map (a list: a copy).
pub fn values(m: any): list ! { return typeOf(m) == "list" ? m.slice(0, len(m)) : m.values() }

// JS Object.assign(target, ...sources): each source map's keys set on target; target.
pub fn assign(target: map, ...sources): map ! {
  for src in sources { if src != nil { for k in src.keys() { target[k] = src[k] } } }
  return target
}

// An object literal's fields that TS says may be undefined, left out where they hold nil: fut's nil is JS's undefined
// and its null, and JSON.stringify writes {"k": null} for a null but leaves an undefined field out. The translator
// names them ({k: x} with x: T | undefined, x?.y, an optional member); m.k still reads nil.
// (Object.keys(m) doesn't list them, where JS would.)
pub fn defined(m: map, keys: list): map ! {
  var drop = false
  for k in keys { if m.has(k) && m[k] == nil { drop = true } }
  if !drop { return m }
  var r = {}  // (a new map, so the rest keep their order)
  for k in m.keys() { if m[k] != nil || !includes(keys, k) { r[k] = m[k] } }
  return r
}

// JS Object.fromEntries(pairs): a map of [key, value] pairs.
pub fn fromEntries(pairs: list): map ! {
  var m = {}
  for p in pairs { m[p[0]] = p[1] }
  return m
}

// JS Object.hasOwn(m, k) / k in m, for a map.
pub fn hasOwn(m: map, k: any): bool ! { return m.has(k) }

// ---- numbers

// JS Number.isInteger(x).
pub fn isInteger(x: any): bool ! { return typeOf(x) == "number" && x == floor(x) && x != inf && x != -inf }
// JS Number.isSafeInteger(x).
pub fn isSafeInteger(x: any): bool ! { return isInteger(x) && x <= 9007199254740991 && x >= -9007199254740991 }
// JS Number.isFinite(x).
pub fn isFinite(x: any): bool ! { return typeOf(x) == "number" && x == x && x != inf && x != -inf }
// JS Number.isNaN(x).
pub fn isNaN(x: any): bool ! { return typeOf(x) == "number" && x != x }

// JS parseFloat(s): the number s starts with (after spaces), NaN if none.
pub fn parseFloat(s: any): num ! {
  var t = trimStart(string(s))
  var n = t.len()
  var i = 0
  var sign = ""
  if i < n && (t[i] == "-" || t[i] == "+") { sign = t[i] i += 1 }
  if t.slice(i, i + 8) == "Infinity" { return sign == "-" ? -inf : inf }
  var a = i
  while i < n && t.byte(i) >= 48 && t.byte(i) <= 57 { i += 1 }
  var whole = t.slice(a, i)
  var frac = ""
  if i < n && t[i] == "." {
    i += 1
    a = i
    while i < n && t.byte(i) >= 48 && t.byte(i) <= 57 { i += 1 }
    frac = t.slice(a, i)
  }
  if whole == "" && frac == "" { return inf - inf }
  var exp = ""
  if i < n && (t[i] == "e" || t[i] == "E") {
    var j = i + 1
    if j < n && (t[j] == "-" || t[j] == "+") { j += 1 }
    var k = j
    while k < n && t.byte(k) >= 48 && t.byte(k) <= 57 { k += 1 }
    if k > j { exp = "e" + t.slice(i + 1, k) }
  }
  return parseNum(sign + (whole == "" ? "0" : whole) + "." + (frac == "" ? "0" : frac) + exp) ?? inf - inf
}

// JS parseInt(s, radix): the whole number s starts with (after spaces) in radix 2..36 (default 10, or 16 after
// 0x), NaN if none.
pub fn parseInt(s: any, radix?: num): num ! {
  var t = trim(string(s))
  var i = 0
  var sign = 1
  if i < t.len() && (t[i] == "-" || t[i] == "+") { if t[i] == "-" { sign = -1 } i += 1 }
  var r = radix == nil ? 0 : toInt32(radix)
  if r != 0 && (r < 2 || r > 36) { return inf - inf }
  if (r == 0 || r == 16) && (t.slice(i, i + 2) == "0x" || t.slice(i, i + 2) == "0X") { i += 2 r = 16 }
  if r == 0 { r = 10 }
  var v = 0
  var start = i
  while i < t.len() {
    var d = digit(t.byte(i))
    if d >= r { break }
    v = v * r + d
    i += 1
  }
  return i == start ? inf - inf : sign * v
}
fn digit(c: num): num ! {
  if c >= 48 && c <= 57 { return c - 48 }
  if c >= 97 && c <= 122 { return c - 87 }
  if c >= 65 && c <= 90 { return c - 55 }
  return 99
}

// JS n.toFixed(d): n with d (0..100) digits after the point, rounded half up from its exact value as JS does;
// at 1e21 and past, its numberText.
pub fn toFixed(n: num, d?: num): str {
  var k = int(d ?? 0)
  if k < 0 || k > 100 { throw RangeError("toFixed() digits argument must be between 0 and 100") }
  if n != n { return "NaN" }
  if n >= 1e21 || n <= -1e21 { return numberText(n) }
  var neg = n < 0
  var a = neg ? -n : n
  var s = "{a:.120f}"
  var dot = s.find(".")
  var digits = s.slice(0, dot) + s.slice(dot + 1, dot + 1 + k)
  var up = s.byte(dot + 1 + k) >= 53
  var cs = []
  for i in 0..digits.len() { cs.push(digits.byte(i) - 48) }
  var i = len(cs) - 1
  while up && i >= 0 {
    if cs[i] == 9 { cs[i] = 0 i -= 1 } else { cs[i] += 1 up = false }
  }
  var out = []
  if up { out.push("1") }
  for c in cs { out.push(char(48 + c)) }
  var whole = out.join("")
  var w = whole.len() - k
  var r = k == 0 ? whole : whole.slice(0, w) + "." + whole.slice(w, whole.len())
  return neg ? "-" + r : r
}

// JS n.toString(radix): numberText(n) in radix 10, else n in radix 2..36 (a fraction to 52 digits).
pub fn toString(n: any, radix?: any): str {
  if typeOf(n) == "u8s" { return bufferText(n, radix) }
  var r = radix ?? 10
  if r == 10 { return numberText(n) }
  if r < 2 || r > 36 || r != int(r) { throw RangeError("toString() radix must be between 2 and 36") }
  if n != n || n == inf || n == -inf { return numberText(n) }
  var neg = n < 0
  var a = neg ? -n : n
  var w = floor(a)
  var f = a - w
  var ds = "0123456789abcdefghijklmnopqrstuvwxyz"
  var out = []
  if w == 0 { out.push("0") }
  while w > 0 { out.push(ds[int(w % r)]) w = floor(w / r) }
  reverse(out)
  if f > 0 {
    out.push(".")
    var k = 0
    while f > 0 && k < 52 { f *= r var dg = floor(f) out.push(ds[int(dg)]) f -= dg k += 1 }
  }
  return (neg ? "-" : "") + out.join("")
}

// ---- Math (the functions that differ from fut's and std/math's)

// JS Math.round(x): to the nearest whole number, halves up (-2.5 -> -2).
pub fn round(x: num): num ! {
  var r = floor(x)
  return x - r >= 0.5 ? r + 1 : r
}

// JS Math.max(...xs): -Infinity for none, NaN if any is.
pub fn max(...xs): num ! {
  var m = -inf
  for x in xs { if x != x { return x } if x > m { m = x } }
  return m
}

// JS Math.min(...xs): Infinity for none, NaN if any is.
pub fn min(...xs): num ! {
  var m = inf
  for x in xs { if x != x { return x } if x < m { m = x } }
  return m
}

// ---- JSON

// JS JSON.stringify(v, replacer, indent): nil (undefined) for nil, a function or a class at the top; in a list such
// items are null, in a map functions are left out and nil is null (JS leaves out undefined but writes null: nil is
// both, and JSON's nulls must survive a parse and stringify). NaN and infinities are null. An instance gives its toJSON() if it
// has one, else its fields can't be listed: a TypeError. replacer: a list of the keys to keep, or f(key, value)
// giving the value to write. indent: a number of spaces (up to 10) or a str (its first 10 bytes).
pub fn stringify(v: any, replacer?: any, indent?: any): any {
  var gap = ""
  if typeOf(indent) == "number" { gap = strings.repeat(" ", min(10, max(0, int(indent)))) }
  else if typeOf(indent) == "string" { gap = indent.slice(0, 10) }
  var keep = typeOf(replacer) == "list" ? replacer : nil
  var f = typeOf(replacer) == "function" ? replacer : nil
  var out = []
  if f != nil { v = f("", v) }
  if v == nil { return "null" }   // JS: undefined for undefined, "null" for null; nil is both, and JSON wants null
  if !writes(v) { return nil }
  jsonOf(out, v, f, keep, gap, "")
  return out.join("")
}
fn writes(v: any): bool ! {
  var t = typeOf(v)
  return t != "nil" && t != "function" && t != "class"
}
fn jsonOf(out: list, v: any, f: any, keep: any, gap: str, at: str) {
  var t = typeOf(v)
  if t == "number" { out.push(v != v || v == inf || v == -inf ? "null" : numberText(v)) return }
  if t == "string" { out.push(quote(v)) return }
  if t == "bool" { out.push(v ? "true" : "false") return }
  if t == "nil" || t == "function" || t == "class" { out.push("null") return }
  if t == "instance" {
    var j = nil
    try { j = v.toJSON() } catch e { throw TypeError("JSON.stringify: an instance's fields can't be listed (give it a toJSON())") }
    jsonOf(out, j, f, keep, gap, at)
    return
  }
  var inner = at + gap
  var nl = gap == "" ? "" : "\n"
  if t == "list" {
    if len(v) == 0 { out.push("[]") return }
    out.push("[")
    for i in 0..len(v) {
      if i > 0 { out.push(",") }
      out.push(nl + inner)
      var x = f == nil ? v[i] : f(str(i), v[i])
      jsonOf(out, x, f, keep, gap, inner)
    }
    out.push(nl + at + "]")
    return
  }
  if t != "map" { throw TypeError("JSON.stringify: can't write a {t}") }
  var first = true
  out.push("\{")
  for k in keep ?? v.keys() {
    if !v.has(k) { continue }
    var x = f == nil ? v[k] : f(string(k), v[k])
    if !writes(x) && x != nil { continue }
    if !first { out.push(",") }
    first = false
    out.push(nl + inner + quote(string(k)) + (gap == "" ? ":" : ": "))
    jsonOf(out, x, f, keep, gap, inner)
  }
  out.push(first ? "\}" : nl + at + "\}")
}
fn quote(s: str): str ! {
  var ok = true
  for i in 0..s.len() { var c = s.byte(i) if c < 32 || c == 34 || c == 92 { ok = false break } }
  if ok { return "\"" + s + "\"" }
  var out = ["\""]
  for i in 0..s.len() {
    var c = s.byte(i)
    if c == 34 { out.push("\\\"") }
    else if c == 92 { out.push("\\\\") }
    else if c == 10 { out.push("\\n") }
    else if c == 13 { out.push("\\r") }
    else if c == 9 { out.push("\\t") }
    else if c == 8 { out.push("\\b") }
    else if c == 12 { out.push("\\f") }
    else if c < 32 { out.push("\\u00" + (c < 16 ? "0" : "") + toString(c, 16)) }
    else { out.push(s[i]) }
  }
  out.push("\"")
  return out.join("")
}

// JS JSON.parse(s, reviver): bad text throws a SyntaxError; reviver(key, value) gives each value (innermost first;
// nil leaves a map's key out).
pub fn parse(s: str, reviver?: fn): any {
  var v = nil
  try { v = parseJson(s) } catch e { throw SyntaxError(e) }
  if reviver == nil { return v }
  return revive(v, "", reviver)
}
fn revive(v: any, key: str, f: fn): any {
  var t = typeOf(v)
  if t == "list" { for i in 0..len(v) { v[i] = revive(v[i], str(i), f) } }
  if t == "map" {
    for k in v.keys() {
      var x = revive(v[k], k, f)
      if x == nil { v.remove(k) } else { v[k] = x }
    }
  }
  return f(key, v)
}

// ---- what translated code calls for JS's element access, iteration and console

// JS x[i] of a list, str or array-like map: nil out of range (fut throws) or for an index that isn't a whole number.
pub fn at0(x: any, i: any): any ! {
  if typeOf(x) == "map" { return x[propKey(i)] }   // an array-like map (a match array)
  if typeOf(i) == "number" && i >= 0 && i < len(x) && i == int(i) { return x[i] }
  return nil
}

// A JS object's key: a number used as one is its text.
pub fn propKey(k: any): any ! { return typeOf(k) == "number" ? numberText(k) : k }

// JS o[k] on any value: a list's or str's item, a map's entry (a number key as text), nil if missing.
pub fn get(o: any, k: any): any {
  var t = typeOf(o)
  if t == "list" || t == "string" {
    if typeOf(k) == "string" { if k == "length" { return len(o) } return nil }
    return at0(o, k)
  }
  if t == "map" { return o[propKey(k)] }
  if t == "nil" { throw TypeError("Cannot read properties of undefined (reading '{string(k)}')") }
  if isa(o, Map) || isa(o, Set) { if k == "size" { return o.size } }
  if isa(o, Error) {  // (an Error's own fields; a subclass's others need o.field)
    if k == "message" { return o.message }
    if k == "name" { return o.name }
    if k == "stack" { return o.stack }
    if k == "cause" { return o.cause }
  }
  throw TypeError("can't read [{string(k)}] of a {typeOf(o)} (only lists, strs and maps)")
}

// JS o[k] = v: on a list, an index at or past the end grows it (nils between); on a map, a number key is text.
pub fn put(o: any, k: any, v: any) {
  var t = typeOf(o)
  if t == "list" {
    if typeOf(k) != "number" || k < 0 || k != int(k) { throw TypeError("a list's index must be a whole number 0 or more, got {string(k)}") }
    while len(o) < k { o.push(nil) }
    if len(o) == k { o.push(v) } else { o[k] = v }
    return
  }
  if t == "map" { o[propKey(k)] = v return }
  if t == "nil" { throw TypeError("Cannot set properties of undefined (setting '{string(k)}')") }
  throw TypeError("can't set [{string(k)}] of a {typeOf(o)} (only lists and maps)")
}

// JS k in o.
pub fn has(o: any, k: any): bool {
  var t = typeOf(o)
  if t == "map" { return o.has(propKey(k)) }
  if t == "list" { return k == "length" || (typeOf(k) == "number" && k >= 0 && k < len(o) && k == int(k)) }
  throw TypeError("can't use 'in' on a {typeOf(o)}")
}

// JS delete o[k] (a map's entry): true.
pub fn remove(o: any, k: any): bool {
  if typeOf(o) == "map" { var kk = propKey(k) if o.has(kk) { o.remove(kk) } return true }
  throw TypeError("can't delete from a {typeOf(o)}")
}

// JS l.length = n: l cut to n items, or grown with nils.
pub fn setLength(l: list, n: num) ! {
  while len(l) > n { l.pop() }
  while len(l) < n { l.push(nil) }
}

// JS new Array(n) (n nils) or new Array(a, b, ...) (those items).
pub fn newArray(...xs): list ! {
  if len(xs) == 1 && typeOf(xs[0]) == "number" {
    var out = []
    for i in 0..int(xs[0]) { out.push(nil) }
    return out
  }
  return xs
}

// What JS for...of walks: a list itself, a str's characters, a Map's [key, value]s, a Set's values.
pub fn iter(x: any): list {
  var t = typeOf(x)
  if t == "list" { return x }
  if t == "string" { return chars(x) }
  if isa(x, Map) { return x.entries() }
  if isa(x, Set) { return x.values() }
  if t == "u8s" { return x.toList() }
  if t == "map" && typeOf(x.length) == "number" { return listed(x) }
  if t == "nil" { throw TypeError("undefined is not iterable") }
  throw TypeError("a {t} is not iterable")
}

// An array-like map's items (a match array's, {length: n}'s): "0".."n-1", nil where missing.
fn listed(m: map): list {
  var out = []
  var n = m.length
  if typeOf(n) != "number" { throw TypeError("not an array (no length)") }
  for i in 0..int(n) { out.push(m[numberText(i)]) }
  return out
}

// m without the given keys: what {a, ...rest} = m leaves in rest.
pub fn without(m: map, ks: list): map ! {
  var out = {}
  for k in m.keys() { if !includes(ks, k) { out[k] = m[k] } }
  return out
}

// JS s.normalize(): s (fut strs aren't normalized).
pub fn normalize(s: str, form?: str): str ! { return s }

// JS console.log(...xs): each value as Node shows it (a str at the top as it is), between them a space.
pub fn log(...xs) {
  var parts = []
  for x in xs { parts.push(typeOf(x) == "string" ? x : inspect(x, 0)) }
  print(parts.join(" "))
}

// v as Node's util.inspect writes it (one line; nesting past 2 levels as [Array] / [Object]).
pub fn inspect(v: any, depth: num): str {
  var t = typeOf(v)
  if t == "string" { return depth == 0 ? v : "'" + strings.replace(strings.replace(v, "\\", "\\\\"), "'", "\\'") + "'" }
  if t == "number" { return v == 0 && 1 / v < 0 ? "-0" : numberText(v) }
  if t == "nil" { return "undefined" }
  if t == "bool" { return v ? "true" : "false" }
  if t == "function" { return "[Function (anonymous)]" }
  if t == "list" {
    if len(v) == 0 { return "[]" }
    if depth > 2 { return "[Array]" }
    var items = []
    for x in v { items.push(inspect1(x, depth + 1)) }
    return wrapItems("[", items, "]")
  }
  if t == "map" && v.has("index") && v.has("input") && typeOf(v.length) == "number" {
    // a match array: its items, then index, input, groups
    var items = []
    for i in 0..v.length { items.push(inspect1(v[numberText(i)], depth + 1)) }
    for k in ["index", "input", "groups"] { items.push(k + ": " + inspect1(v[k], depth + 1)) }
    return wrapItems("[", items, "]")
  }
  if t == "map" {
    if len(v) == 0 { return "\{\}" }
    if depth > 2 { return "[Object]" }
    var items = []
    for k in v.keys() { items.push(keyText(k) + ": " + inspect1(v[k], depth + 1)) }
    return wrapItems("\{", items, "\}")
  }
  if isa(v, Map) {
    var items = []
    for e in v.entries() { items.push(inspect1(e[0], depth + 1) + " => " + inspect1(e[1], depth + 1)) }
    return "Map(" + str(v.size) + ") " + (len(items) == 0 ? "\{\}" : wrapItems("\{", items, "\}"))
  }
  if isa(v, Set) {
    var items = []
    for x in v.values() { items.push(inspect1(x, depth + 1)) }
    return "Set(" + str(v.size) + ") " + (len(items) == 0 ? "\{\}" : wrapItems("\{", items, "\}"))
  }
  if isa(v, Error) || isa(v, RegExp) { return v.toString() }
  if isa(v, Promise) {
    if v.state == PENDING { return "Promise \{ <pending> \}" }
    return "Promise \{ " + (v.state == REJECTED ? "<rejected> " : "") + inspect1(v.value, depth + 1) + " \}"
  }
  return str(v)
}
fn inspect1(v: any, depth: num): str { return typeOf(v) == "string" ? inspect(v, 1) : inspect(v, depth) }
fn keyText(k: any): str {
  var s = string(k)
  var ok = s != ""
  for i in 0..s.len() {
    var c = s.byte(i)
    if !((c >= 97 && c <= 122) || (c >= 65 && c <= 90) || c == 95 || c == 36 || (i > 0 && c >= 48 && c <= 57)) { ok = false }
  }
  return ok ? s : inspect(s, 1)
}
fn wrapItems(open: str, items: list, close: str): str {
  var one = open + " " + items.join(", ") + " " + close
  if one.len() <= 72 { return one }
  return open + "\n  " + items.join(",\n  ") + "\n" + close
}

// ---- Math (std/math's, named as JS's)
pub fn abs(x: num): num ! { return math.abs(x) }
pub fn ceil(x: num): num ! { return math.ceil(x) }
pub fn trunc(x: num): num ! { return math.trunc(x) }
pub fn sign(x: num): num ! { return math.sign(x) }
pub fn pow(x: num, y: num): num ! { return x ** y }
pub fn sin(x: num): num ! { return math.sin(x) }
pub fn cos(x: num): num ! { return math.cos(x) }
pub fn tan(x: num): num ! { return math.tan(x) }
pub fn asin(x: num): num ! { return math.asin(x) }
pub fn acos(x: num): num ! { return math.acos(x) }
pub fn atan(x: num): num ! { return math.atan(x) }
pub fn atan2(y: num, x: num): num ! { return math.atan2(y, x) }
pub fn exp(x: num): num ! { return math.exp(x) }
// JS Math.log (log is console.log's).
pub fn log_(x: num): num ! { return math.log(x) }
pub fn log2(x: num): num ! { return math.log2(x) }
pub fn log10(x: num): num ! { return math.log10(x) }
pub fn cbrt(x: num): num ! { return math.cbrt(x) }
pub fn hypot(...xs): num ! {
  var s = 0
  for x in xs { if x == inf || x == -inf { return inf } s += x * x }
  return sqrt(s)
}

// ---- Map and Set

var gone = ["gone"]  // a deleted entry's key, until the next compaction

// JS's Map: any keys (a str and a number are different keys; lists, maps and instances by identity), in insertion
// order, a deleted one's place left out. size is a field.
pub class Map {
  var at: map = {}     // key -> its index in ks and vs
  var ks: list = []
  var vs: list = []
  var size: num = 0
  fn init(pairs?: list) {
    if pairs != nil { for p in pairs { self.set(p[0], p[1]) } }
  }
  fn get(k: any): any {
    var i = self.at[k]
    return i == nil ? nil : self.vs[i]
  }
  fn set(k: any, v: any): Map {
    var i = self.at[k]
    if i != nil { self.vs[i] = v return self }
    self.at[k] = len(self.ks)
    self.ks.push(k)
    self.vs.push(v)
    self.size += 1
    return self
  }
  fn has(k: any): bool { return self.at.has(k) }
  fn delete(k: any): bool {
    var i = self.at[k]
    if i == nil { return false }
    self.at.remove(k)
    self.ks[i] = gone
    self.vs[i] = nil
    self.size -= 1
    if len(self.ks) > 8 && self.size * 2 < len(self.ks) { self.compact() }
    return true
  }
  fn compact() {
    var ks = []
    var vs = []
    for i in 0..len(self.ks) {
      if self.ks[i] != gone { self.at[self.ks[i]] = len(ks) ks.push(self.ks[i]) vs.push(self.vs[i]) }
    }
    self.ks = ks
    self.vs = vs
  }
  fn clear() { self.at = {} self.ks = [] self.vs = [] self.size = 0 }
  fn keys(): list {
    var out = []
    for k in self.ks { if k != gone { out.push(k) } }
    return out
  }
  fn values(): list {
    var out = []
    for i in 0..len(self.ks) { if self.ks[i] != gone { out.push(self.vs[i]) } }
    return out
  }
  fn entries(): list {
    var out = []
    for i in 0..len(self.ks) { if self.ks[i] != gone { out.push([self.ks[i], self.vs[i]]) } }
    return out
  }
  // f(value, key, map) for each entry, including ones set during the walk (as JS)
  fn forEach(f: fn) {
    var k = most(f)
    var i = 0
    while i < len(self.ks) {
      if self.ks[i] != gone { call(f, k, self.vs[i], self.ks[i], self, nil) }
      i += 1
    }
  }
}

// JS's Set: values in insertion order, each once (lists, maps and instances by identity). size is a field.
pub class Set {
  var m: any = nil
  var size: num = 0
  fn init(items?: list) {
    self.m = Map()
    if items != nil { for x in items { self.add(x) } }
  }
  fn add(x: any): Set {
    self.m.set(x, x)
    self.size = self.m.size
    return self
  }
  fn has(x: any): bool { return self.m.has(x) }
  fn delete(x: any): bool {
    var had = self.m.delete(x)
    self.size = self.m.size
    return had
  }
  fn clear() { self.m.clear() self.size = 0 }
  fn values(): list { return self.m.keys() }
  fn keys(): list { return self.m.keys() }
  fn entries(): list { return self.m.entries() }
  fn forEach(f: fn) {
    var k = most(f)
    self.m.forEach(fn(v) { call(f, k, v, v, self, nil) })
  }
}

// ---- RegExp (over std/regex)

var compiled = {}   // "flags/source" -> regex.Regex, shared by every RegExp made from the same literal
var flagOrder = "dgimsuvy"

// JS RegExp: a pattern (std/regex) and JS's per-object state (lastIndex, used when global or sticky).
pub class RegExp {
  var source: str = ""
  var flags: str = ""
  var global: bool = false
  var ignoreCase: bool = false
  var multiline: bool = false
  var dotAll: bool = false
  var unicode: bool = false
  var sticky: bool = false
  var hasIndices: bool = false
  var lastIndex: num = 0
  var re: any = nil
  fn init(source: any, flags?: str) {
    var src = source
    if isa(source, RegExp) { src = source.source if flags == nil { flags = source.flags } }
    else { src = source == nil ? "(?:)" : string(source) }
    if src == "" { src = "(?:)" }
    var f = flags ?? ""
    var core = []
    for i in 0..len(f) {
      var c = f[i]
      if !flagOrder.has(c) || f.slice(0, i).has(c) { throw SyntaxError("Invalid flags supplied to RegExp constructor '{f}'") }
      if c == "i" || c == "m" || c == "s" || c == "u" || c == "v" { core.push(c) }
    }
    var sorted = []
    for i in 0..len(flagOrder) { if f.has(flagOrder[i]) { sorted.push(flagOrder[i]) } }
    self.source = src
    self.flags = sorted.join("")
    self.global = f.has("g")
    self.ignoreCase = f.has("i")
    self.multiline = f.has("m")
    self.dotAll = f.has("s")
    self.unicode = f.has("u") || f.has("v")
    self.sticky = f.has("y")
    self.hasIndices = f.has("d")
    var key = core.join("") + "/" + src
    var r = compiled[key]
    if r == nil {
      try { r = regex.compile(src, core.join("")) }
      catch e {
        var msg = typeOf(e) == "string" ? e : str(e)
        var at = msg.find("/: ")
        throw SyntaxError("Invalid regular expression: /{src}/{self.flags}: {at < 0 ? msg : msg.slice(at + 3, len(msg))}")
      }
      compiled[key] = r
    }
    self.re = r
  }
  // The next match as JS's match array, or nil; moves lastIndex when global or sticky.
  fn exec(s: any): any {
    var text = string(s)
    var moves = self.global || self.sticky
    var start = moves ? int(self.lastIndex) : 0
    if start > len(text) || start < 0 { if moves { self.lastIndex = 0 } return nil }
    var m = self.sticky ? self.re.matchAt(text, start) : self.re.match(text, start)
    if m == nil { if moves { self.lastIndex = 0 } return nil }
    if moves { self.lastIndex = m.end }
    return matchArray(m, text, self.hasIndices)
  }
  fn test(s: any): bool { return self.exec(s) != nil }
  fn toString(): str { return "/{self.source}/{self.flags}" }
  // The matches replace() and match() use: from lastIndex 0 when global (which they reset), else the next one.
  fn found(text: str): list {
    if !self.global {
      var m = self.sticky ? self.re.matchAt(text, int(self.lastIndex)) : self.re.match(text, 0)
      if self.sticky { self.lastIndex = m == nil ? 0 : m.end }
      return m == nil ? [] : [m]
    }
    self.lastIndex = 0
    if self.sticky {
      var out = []
      var at = 0
      while at <= len(text) {
        var m = self.re.matchAt(text, at)
        if m == nil { break }
        out.push(m)
        at = m.end > m.start ? m.end : m.end + 1
      }
      return out
    }
    return self.re.all(text)
  }
  // JS s.replace(this, with) / replaceAll: with a str ($ patterns) or f(match, g1.., index, s, groups).
  fn replaceIn(s: str, with: any): str {
    var parts = []
    var at = 0
    for m in self.found(s) {
      parts.push(s.slice(at, m.start))
      if typeOf(with) == "string" { parts.push(regex.expand(with, m, s)) }
      else {
        var args = [...m.groups, m.start, s]
        if len(m.named) > 0 { args.push(m.named) }
        var most = arity(with)[1]
        if most != nil && most < len(args) { args = args.slice(0, most) }
        parts.push(string(with(...args)))
      }
      at = m.end
    }
    parts.push(s.slice(at, len(s)))
    return parts.join("")
  }
}

// A std/regex match as JS's match array: a map of "0".."n-1" (the match, then its groups), length, index, input,
// groups (the named ones, or nil), and indices when asked for.
fn matchArray(m: map, s: str, indices: bool): map {
  var out = {}
  for i in 0..len(m.groups) { out[numberText(i)] = m.groups[i] }
  out.length = len(m.groups)
  out.index = m.start
  out.input = s
  out.groups = len(m.named) > 0 ? m.named : nil
  if indices { out.indices = m.spans }
  return out
}

// JS s.match(re): the first match array, or with a global RegExp the matched texts (nil if none). A str is made a
// RegExp.
pub fn match(s: str, re: any): any {
  var r = isa(re, RegExp) ? re : RegExp(re)
  if !r.global { return r.exec(s) }
  var out = []
  for m in r.found(s) { out.push(m.text) }
  return len(out) == 0 ? nil : out
}

// JS s.matchAll(re) (re global): every match array, in a list.
pub fn matchAll(s: str, re: any): list {
  var r = isa(re, RegExp) ? re : RegExp(re, "g")
  if !r.global { throw TypeError("String.prototype.matchAll called with a non-global RegExp argument") }
  var out = []
  for m in r.re.all(s) { out.push(matchArray(m, s, r.hasIndices)) }
  return out
}

// JS s.search(re): where the first match starts, or -1.
pub fn search(s: str, re: any): num {
  var r = isa(re, RegExp) ? re : RegExp(re)
  var m = r.re.match(s, 0)
  return m == nil ? -1 : m.start
}

// ---- the event loop: promises, microtasks and timers, in Node's order. runEvents() (the translated main()) runs it after
// the top level: all microtasks, then each timer as it comes due, the microtasks it queues after each.

var PENDING = 0
var FULFILLED = 1
var REJECTED = 2
var micro = []         // queued jobs (fn()), taken from microAt
var microAt = 0
var timers = []        // active Timeouts, by due then seq
var timerSeq = 0
var running = []       // the async functions' fibers, innermost last
var unhandled = []     // rejected promises nothing has handled yet

pub class Promise {
  var state: num = 0
  var value: any = nil
  var reactions: list = []
  var handled: bool = false
  // JS new Promise((resolve, reject) => ...): a throw in it rejects.
  fn init(executor?: any) {
    if executor == nil { return }
    var fns = resolvers(self)
    try { call(executor, most(executor), fns[0], fns[1], nil, nil) } catch e { fns[1](caught(e)) }
  }
  fn then(onFulfilled?: any, onRejected?: any): Promise {
    var next = Promise()
    react(self, onFulfilled, onRejected, next)
    return next
  }
  fn catch_(onRejected?: any): Promise { return self.then(nil, onRejected) }
  // f runs either way; the result is this promise's, unless f throws or returns a promise that rejects.
  fn finally(f?: any): Promise {
    if typeOf(f) != "function" { return self.then(f, f) }
    return self.then(fn(v) { return promiseResolve(f()).then(fn() { return v }) },
      fn(e) { return promiseResolve(f()).then(fn() { throw thrown(e) }) })
  }
}

// The resolve and reject functions handed to an executor: the first call of either counts.
fn resolvers(p: Promise): list {
  var used = [false]
  var res = fn(v?: any) { if used[0] { return } used[0] = true resolveWith(p, v) }
  var rej = fn(e?: any) { if used[0] { return } used[0] = true settle(p, REJECTED, e) }
  return [res, rej]
}

// Resolving with a promise (or any thenable) follows it, a job later.
fn resolveWith(p: Promise, v: any) {
  if v == p { settle(p, REJECTED, TypeError("Chaining cycle detected for promise #<Promise>")) return }
  if isa(v, Promise) {
    var fns = resolvers(p)
    micro.push(fn() { v.then(fns[0], fns[1]) })
    return
  }
  if typeOf(v) == "map" && typeOf(v["then"]) == "function" {
    var fns = resolvers(p)
    var then = v["then"]
    micro.push(fn() { try { call(then, most(then), fns[0], fns[1], nil, nil) } catch e { fns[1](caught(e)) } })
    return
  }
  settle(p, FULFILLED, v)
}

fn settle(p: Promise, state: num, v: any) {
  if p.state != PENDING { return }
  p.state = state
  p.value = v
  var rs = p.reactions
  p.reactions = []
  for r in rs { queueReaction(r, state, v) }
  if state == REJECTED && !p.handled { unhandled.push(p) }
}

fn react(p: Promise, onOk: any, onErr: any, next: any) {
  var r = {ok: onOk, err: onErr, next: next}
  if p.state == PENDING { p.reactions.push(r) }
  else {
    if p.state == REJECTED && !p.handled { forget(p) }
    queueReaction(r, p.state, p.value)
  }
  p.handled = true
}
fn forget(p: Promise) { unhandled = dropFrom(unhandled, p) }
fn dropFrom(xs: list, x: any): list {
  var out = []
  for y in xs { if y != x { out.push(y) } }
  return out
}

fn queueReaction(r: map, state: num, v: any) { micro.push(fn() { reaction(r, state, v) }) }
fn reaction(r: map, state: num, v: any) {
  var h = state == FULFILLED ? r.ok : r.err
  var next = r.next
  if typeOf(h) != "function" {
    if next != nil { if state == FULFILLED { resolveWith(next, v) } else { settle(next, REJECTED, v) } }
    return
  }
  var out = nil
  try { out = most(h) == 0 ? h() : h(v) } catch e {
    if next == nil { throw e }
    settle(next, REJECTED, caught(e))
    return
  }
  if next != nil { resolveWith(next, out) }
}

// JS Promise.resolve(v): v if it's a promise, else one fulfilled with it (following a thenable).
pub fn promiseResolve(v?: any): Promise {
  if isa(v, Promise) { return v }
  var p = Promise()
  resolveWith(p, v)
  return p
}
// JS Promise.reject(e)
pub fn promiseReject(e?: any): Promise {
  var p = Promise()
  settle(p, REJECTED, e)
  return p
}

// JS Promise.all / allSettled / race / any over a list (or anything for x of reads).
pub fn promiseAll(xs: any): Promise { return combine(xs, "all") }
pub fn promiseAllSettled(xs: any): Promise { return combine(xs, "allSettled") }
pub fn promiseAny(xs: any): Promise { return combine(xs, "any") }
pub fn promiseRace(xs: any): Promise {
  var p = Promise()
  var fns = resolvers(p)
  for x in iter(xs) { promiseResolve(x).then(fns[0], fns[1]) }
  return p
}
fn combine(xs: any, how: str): Promise {
  var p = Promise()
  var fns = resolvers(p)
  var items = iter(xs)
  var n = len(items)
  var out = []
  for i in 0..n { out.push(nil) }
  var left = [n]
  if n == 0 {
    if how == "any" { fns[1](AggregateError([], "All promises were rejected")) } else { fns[0](out) }
    return p
  }
  for i in 0..n {
    var ok = fn(v) {
      if how == "any" { fns[0](v) return }
      out[i] = how == "allSettled" ? {status: "fulfilled", value: v} : v
      left[0] -= 1
      if left[0] == 0 { fns[0](out) }
    }
    var bad = fn(e) {
      if how == "all" { fns[1](e) return }
      out[i] = how == "allSettled" ? {status: "rejected", reason: e} : e
      left[0] -= 1
      if left[0] == 0 { if how == "any" { fns[1](AggregateError(out, "All promises were rejected")) } else { fns[0](out) } }
    }
    promiseResolve(items[i]).then(ok, bad)
  }
  return p
}

pub class AggregateError : Error {
  var errors: list = []
  fn init(errors?: any, message?: any) { super.init(message) self.name = "AggregateError" self.errors = errors == nil ? [] : iter(errors) }
}

// JS queueMicrotask(f)
pub fn queueMicrotask(f: fn) { micro.push(f) }

// ---- async functions: each runs in a fiber, synchronously up to its first await; await yields the promise to
// the fiber's driver, which resumes it a job after the promise settles.

// An async function's body: fn f(a) { return js.async(fn() { ... }) }. Its promise has what body returns or throws.
pub fn async(body: fn): Promise {
  var p = Promise()
  var fb = fiber(fn(x) { return body() })
  drive(fb, p, nil)
  return p
}
fn drive(fb: any, p: Promise, input: any) {
  running.push(fb)
  var out = nil
  try { out = input == nil ? fb.resume() : fb.send(input) } catch e {
    running.pop()
    settle(p, REJECTED, caught(e))
    return
  }
  running.pop()
  if fb.done() { resolveWith(p, out) return }
  react(out, fn(v) { drive(fb, p, {ok: true, v: v}) }, fn(e) { drive(fb, p, {ok: false, v: e}) }, nil)
}

// JS await v. Outside an async function (a module's top level) it runs the loop until v settles.
pub fn await(v?: any): any {
  var w = isa(v, Promise) ? v : promiseResolve(v)
  if len(running) == 0 { return block(w) }
  var r = yield w
  if !r.ok { throw thrown(r.v) }
  return r.v
}
fn block(w: Promise): any {
  w.handled = true
  forget(w)
  while w.state == PENDING {
    if !tick() { throw "await: the promise never settles (nothing is left to run)" }
  }
  if w.state == REJECTED { throw thrown(w.value) }
  return w.value
}

// ---- timers

pub class Timeout {
  var due: num = 0
  var seq: num = 0
  var f: any = nil
  var args: list = []
  var every: any = nil   // ms, for an interval
  var refed: bool = true
  var active: bool = true
  fn ref(): Timeout { self.refed = true return self }
  fn unref(): Timeout { self.refed = false return self }
  fn hasRef(): bool { return self.refed }
  fn refresh(): Timeout { if self.active { unschedule(self) schedule(self, self.every ?? self.ms) } return self }
  fn close(): Timeout { clearTimeout(self) return self }
  var ms: num = 1
}

fn nowMs(): num { return clock() * 1000 }
fn delay(ms: any): num {
  if typeOf(ms) != "number" || ms != ms || ms < 1 || ms > 2147483647 { return 1 }
  return floor(ms)
}
fn schedule(t: Timeout, ms: num) {
  t.due = nowMs() + ms
  timerSeq += 1
  t.seq = timerSeq
  var lo = 0
  var hi = len(timers)
  while lo < hi {
    var mid = floor((lo + hi) / 2)
    if timers[mid].due <= t.due { lo = mid + 1 } else { hi = mid }
  }
  timers.push(t)
  var i = len(timers) - 1
  while i > lo { timers[i] = timers[i - 1] i -= 1 }
  timers[lo] = t
}
fn unschedule(t: Timeout) { timers = dropFrom(timers, t) }

// JS setTimeout(f, ms, ...args)
pub fn setTimeout(f: any, ms?: any, ...args): Timeout {
  var t = Timeout()
  t.f = f
  t.args = args
  t.ms = delay(ms)
  schedule(t, t.ms)
  return t
}
// JS setInterval(f, ms, ...args)
pub fn setInterval(f: any, ms?: any, ...args): Timeout {
  var t = setTimeout(f, ms, ...args)
  t.every = t.ms
  return t
}
// JS clearTimeout(t) / clearInterval(t)
pub fn clearTimeout(t?: any) {
  if !isa(t, Timeout) || !t.active { return }
  t.active = false
  unschedule(t)
}
pub fn clearInterval(t?: any) { clearTimeout(t) }

fn fire(t: Timeout) {
  unschedule(t)
  if t.every != nil { schedule(t, t.every) } else { t.active = false }
  var f = t.f
  var k = arity(f)[1]
  var a = t.args
  if k != nil && k < len(a) { a = a.slice(0, k) }
  f(...a)
}

// One step of the loop: a microtask if any is queued; else a fetch's result if one is in; else the next timer once
// it's due (waiting for it, or for a fetch). false: nothing is left that keeps the loop going.
fn tick(): bool {
  if microAt < len(micro) {
    var job = micro[microAt]
    micro[microAt] = nil
    microAt += 1
    if microAt == len(micro) {
      micro = []
      microAt = 0
      job()
      if microAt == len(micro) { unhandledCheck() }
      return true
    }
    job()
    return true
  }
  if backgroundIn() { return true }
  var alive = false
  for b in background { if b.refed { alive = true break } }
  for x in timers { if x.refed { alive = true break } }
  if !alive { return false }
  if len(timers) > 0 && timers[0].due <= nowMs() { fire(timers[0]) return true }
  var wait = len(timers) > 0 ? timers[0].due - nowMs() : 1000000000
  if len(background) > 0 {
    // until the next timer, unless a background call is back first
    var t = waitAny(backgroundTasks(), wait > 0 ? wait / 1000 : 0)
    if t != nil { backgroundDone(t) }
    return true
  }
  if wait > 0 { sleep(wait / 1000) }
  return true
}

// A rejection nothing handled by the time the microtasks ran out ends the program, as in Node.
fn unhandledCheck() {
  if len(unhandled) == 0 { return }
  var e = unhandled[0]
  unhandled = []
  throw "Uncaught (in promise) " + inspect(e.value, 0)
}

// JS's event loop, until nothing is left: the microtasks, then each timer as it comes due and each fetch as it
// answers (the microtasks after each). A translated module's main() calls it, after the entry module's top level.
pub fn runEvents() {
  unhandledCheck()
  while tick() { }
}

// JS Promise.withResolvers(): {promise, resolve, reject}
pub fn withResolvers(): map {
  var p = Promise()
  var fns = resolvers(p)
  return {promise: p, resolve: fns[0], reject: fns[1]}
}

// ---- fetch: each request is a background call (spawn fetch(req)); the loop takes each answer as it comes, with
// waitAny, and an abort cancels its task.

// ---- background calls (spawn fetch(...), spawn readLine(), spawn exec(...)) the loop waits on, with waitAny: each
// one's done(result) runs when it's back. One that isn't refed (a stdin reader, say) doesn't keep the loop alive.
var background = []  // {task, done, refed}, oldest first

// Waits in the loop for task (a spawn of a host builtin); done(its result) runs then. Gives its entry: set .refed
// false so it doesn't keep the program running, or give it to backgroundDrop to stop waiting.
pub fn backgroundCall(task: any, done: fn): map {
  var b = {task: task, done: done, refed: true}
  background.push(b)
  return b
}
fn backgroundTasks(): list {
  var ts = []
  for b in background { ts.push(b.task) }
  return ts
}
// Stops waiting for task (and cancels it); true if the loop was waiting for it.
pub fn backgroundDrop(task: any): bool {
  var found = false
  var rest = []
  for b in background { if b.task == task { found = true } else { rest.push(b) } }
  background = rest
  if found { task.cancel() }
  return found
}
fn backgroundDone(t) {
  var found = nil
  var rest = []
  for b in background { if b.task == t { found = b } else { rest.push(b) } }
  background = rest
  if found != nil { found.done(t.join()) }
}
// Takes in the calls that are back; true if any were.
fn backgroundIn(): bool {
  var any = false
  while len(background) > 0 {
    var t = waitAny(backgroundTasks(), 0)
    if t == nil { break }
    any = true
    backgroundDone(t)
  }
  return any
}

// JS fetch(input, init) (fetch_, as fut has a fetch): a Promise of a Response; a network failure rejects with TypeError("fetch failed"), an abort
// with the signal's reason. Without a signal that times out, it waits as long as Node's does (300 s for an answer).
pub fn fetch_(input: any, init?: any): Promise {
  var url = isa(input, URL) ? input.href : string(input)
  var o = typeOf(init) == "map" ? init : {}
  var p = Promise()
  var fns = resolvers(p)
  var sig = o["signal"]
  if sig != nil && sig.aborted { fns[1](sig.reason) return p }
  var body = o["body"]
  var hs = Headers(o["headers"])
  if body != nil && typeOf(body) != "string" {
    if isa(body, URLSearchParams) { if !hs.has("content-type") { hs.set("content-type", "application/x-www-form-urlencoded;charset=UTF-8") } body = body.toString() }
    else if typeOf(body) == "list" { body = u8s(body) }
    else if typeOf(body) == "u8s" { }  // (fetch sends a u8s's bytes as they are)
    else { body = string(body) }
  } else if typeOf(body) == "string" && !hs.has("content-type") { hs.set("content-type", "text/plain;charset=UTF-8") }
  var secs = 300
  // a signal that times out ends it (its timer aborts, which cancels the task); the request's own limit is a second later
  if sig != nil && sig.deadline != nil { secs = (sig.deadline - nowMs()) / 1000 + 1 if secs < 1 { secs = 1 } }
  var req = {url: url, method: o["method"] != nil ? strings.upper(string(o["method"])) : "GET", headers: hs.toMap(), timeout: secs, idleTimeout: secs}
  if body != nil { req.body = body }
  var t = spawn fetch(req)
  backgroundCall(t, fn(res) {
    if res.status == 0 {
      var e = TypeError("fetch failed")
      e.cause = Error(res.error ?? "network error")
      fns[1](e)
    } else {
      fns[0](responseOf(res, url))
    }
  })
  if sig != nil {
    sig.addEventListener("abort", fn() { if backgroundDrop(t) { fns[1](sig.reason) } }, {once: true})
  }
  return p
}
// UTF-8 bytes as text (a bad sequence: U+FFFD).
fn bytesText(b: list): str {
  var out = []
  var i = 0
  var n = len(b)
  while i < n {
    var c = b[i]
    var k = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : -1
    if k < 0 || i + k >= n { out.push(char(0xFFFD)) i += 1 continue }
    if k == 0 { out.push(char(c)) i += 1 continue }
    var cp = k == 1 ? c & 0x1F : k == 2 ? c & 0x0F : c & 0x07
    var ok = true
    for j in 1..k + 1 {
      var d = b[i + j]
      if d < 0x80 || d > 0xBF { ok = false break }
      cp = cp * 64 + (d & 0x3F)
    }
    if !ok || (k == 2 && cp < 0x800) || (k == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp < 0xE000) { out.push(char(0xFFFD)) i += 1 continue }
    out.push(char(cp))
    i += k + 1
  }
  return out.join("")
}

var statusTexts = {200: "OK", 201: "Created", 202: "Accepted", 204: "No Content", 301: "Moved Permanently", 302: "Found",
  304: "Not Modified", 400: "Bad Request", 401: "Unauthorized", 403: "Forbidden", 404: "Not Found", 405: "Method Not Allowed",
  408: "Request Timeout", 409: "Conflict", 410: "Gone", 413: "Payload Too Large", 422: "Unprocessable Entity",
  429: "Too Many Requests", 500: "Internal Server Error", 501: "Not Implemented", 502: "Bad Gateway",
  503: "Service Unavailable", 504: "Gateway Timeout"}

fn responseOf(r: map, url: str): Response {
  var res = Response(r.body, {status: r.status, statusText: statusTexts[r.status] ?? "", headers: r.headers ?? {}})
  res.url = url
  return res
}

// JS Response: what fetch gives, or new Response(body, {status, statusText, headers}).
pub class Response {
  var status: num = 200
  var statusText: str = ""
  var ok: bool = true
  var headers: any = nil
  var url: str = ""
  var redirected: bool = false
  var type: str = "default"
  var bodyUsed: bool = false
  var data: any = nil
  fn init(body?: any, init?: any) {
    var o = typeOf(init) == "map" ? init : {}
    self.data = body == nil ? "" : typeOf(body) == "string" ? body : typeOf(body) == "list" ? u8s(body).text() : typeOf(body) == "u8s" ? body.text() : string(body)
    self.status = o["status"] ?? 200
    self.statusText = o["statusText"] ?? ""
    self.ok = self.status >= 200 && self.status < 300
    self.headers = Headers(o["headers"])
    if body != nil && typeOf(body) == "string" && !self.headers.has("content-type") { self.headers.set("content-type", "text/plain;charset=UTF-8") }
  }
  fn take(): any {
    if self.bodyUsed { return nil }
    self.bodyUsed = true
    return self.data
  }
  fn text(): Promise {
    var t = self.take()
    if t == nil { return promiseReject(TypeError("Body is unusable: Body has already been read")) }
    return promiseResolve(t)
  }
  fn json(): Promise {
    var t = self.take()
    if t == nil { return promiseReject(TypeError("Body is unusable: Body has already been read")) }
    try { return promiseResolve(parse(t)) } catch e { return promiseReject(caught(e)) }
  }
  // The body's bytes, a u8s (a Uint8Array, and what new Uint8Array(...) of an ArrayBuffer holds).
  fn arrayBuffer(): Promise {
    var t = self.take()
    if t == nil { return promiseReject(TypeError("Body is unusable: Body has already been read")) }
    return promiseResolve(u8s(t))
  }
  fn bytes(): Promise { return self.arrayBuffer() }
  fn clone(): Response {
    var r = Response(self.data, {status: self.status, statusText: self.statusText, headers: self.headers})
    r.url = self.url
    return r
  }
}
// JS Response.json(data, init)
pub fn responseJson(data: any, init?: any): Response {
  var o = typeOf(init) == "map" ? assign({}, init) : {}
  var hs = Headers(o["headers"])
  if !hs.has("content-type") { hs.set("content-type", "application/json") }
  o.headers = hs
  return Response(stringify(data), o)
}

// JS Headers: names any case, kept lowercase; get gives nil (JS null) for one not there.
pub class Headers {
  var items: map = {}
  fn init(init?: any) {
    if init == nil { return }
    if isa(init, Headers) { for k in init.items.keys() { self.items[k] = init.items[k] } return }
    if typeOf(init) == "list" { for kv in init { self.append(kv[0], kv[1]) } return }
    if typeOf(init) == "map" { for k in init.keys() { if init[k] != nil { self.append(k, init[k]) } } }
  }
  fn get(name: any): any { return self.items[strings.lower(string(name))] }
  fn has(name: any): bool { return self.items.has(strings.lower(string(name))) }
  fn set(name: any, value: any) { self.items[strings.lower(string(name))] = string(value) }
  fn append(name: any, value: any) {
    var k = strings.lower(string(name))
    self.items[k] = self.items.has(k) ? self.items[k] + ", " + string(value) : string(value)
  }
  fn delete(name: any) { self.items.remove(strings.lower(string(name))) }
  fn keys(): list { return sortedKeys(self.items) }
  fn values(): list {
    var out = []
    for k in sortedKeys(self.items) { out.push(self.items[k]) }
    return out
  }
  fn entries(): list {
    var out = []
    for k in sortedKeys(self.items) { out.push([k, self.items[k]]) }
    return out
  }
  fn forEach(f: fn) { for k in sortedKeys(self.items) { call(f, most(f), self.items[k], k, self, nil) } }
  fn toMap(): map { return assign({}, self.items) }
}
fn sortedKeys(m: map): list {
  var ks = m.keys()
  return sort(ks, nil)
}

// ---- abort signals

// JS EventTarget, enough for AbortSignal: addEventListener(type, f, {once}), removeEventListener, dispatchEvent.
pub class EventTarget {
  var listeners: list = []
  fn addEventListener(type: any, f: any, options?: any) {
    if f == nil { return }
    for l in self.listeners { if l.type == type && l.f == f { return } }
    var once = typeOf(options) == "map" && truthy(options["once"])
    self.listeners.push({type: type, f: f, once: once})
  }
  fn removeEventListener(type: any, f: any, options?: any) {
    var keep = []
    for l in self.listeners { if !(l.type == type && l.f == f) { keep.push(l) } }
    self.listeners = keep
  }
  fn dispatchEvent(ev: any): bool {
    var type = ev["type"]
    for l in self.listeners.slice(0, len(self.listeners)) {
      if l.type != type { continue }
      if l.once { self.removeEventListener(type, l.f) }
      var f = l.f
      if typeOf(f) == "function" { if most(f) == 0 { f() } else { f(ev) } }
      else if f != nil { f.handleEvent(ev) }
    }
    return true
  }
}

// JS DOMException: an Error with a name (AbortError, TimeoutError, ...).
pub class DOMException : Error {
  fn init(message?: any, name?: any) { super.init(message) self.name = name == nil ? "Error" : string(name) }
}

pub class AbortSignal : EventTarget {
  var aborted: bool = false
  var reason: any = nil
  var onabort: any = nil
  var deadline: any = nil    // ms on clock(), for a timeout signal (or one that follows one)
  var dependents: list = []
  fn throwIfAborted() { if self.aborted { throw thrown(self.reason) } }
}
fn abortWith(s: AbortSignal, reason: any) {
  if s.aborted { return }
  s.aborted = true
  s.reason = reason == nil ? DOMException("This operation was aborted", "AbortError") : reason
  var ev = {type: "abort", target: s}
  s.dispatchEvent(ev)
  if typeOf(s.onabort) == "function" { var f = s.onabort if most(f) == 0 { f() } else { f(ev) } }
  for d in s.dependents { abortWith(d, s.reason) }
}

pub class AbortController {
  var signal: any = nil
  fn init() { self.signal = AbortSignal() }
  fn abort(reason?: any) { abortWith(self.signal, reason) }
}

// JS AbortSignal.timeout(ms): aborts with a TimeoutError then (its timer doesn't keep the loop going).
pub fn abortSignalTimeout(ms: num): AbortSignal {
  var s = AbortSignal()
  s.deadline = nowMs() + ms
  setTimeout(fn() { abortWith(s, DOMException("The operation was aborted due to timeout", "TimeoutError")) }, ms).unref()
  return s
}
// JS AbortSignal.any(signals): aborts when the first of them does, with its reason.
pub fn abortSignalAny(signals: any): AbortSignal {
  var s = AbortSignal()
  for x in iter(signals) {
    if x.aborted { s.aborted = true s.reason = x.reason return s }
    if x.deadline != nil && (s.deadline == nil || x.deadline < s.deadline) { s.deadline = x.deadline }
  }
  for x in iter(signals) { x.dependents.push(s) }
  return s
}
// JS AbortSignal.abort(reason)
pub fn abortSignalAbort(reason?: any): AbortSignal {
  var s = AbortSignal()
  abortWith(s, reason)
  return s
}

// ---- URLs

fn hexByte(b: num): str {
  var h = "0123456789ABCDEF"
  return "%" + h[floor(b / 16)] + h[b % 16]
}
fn utf8Bytes(s: str): list {
  var out = []
  for i in 0..s.len() { out.push(s.byte(i)) }
  return out
}
// Percent-encodes each byte of s but those keep says stay (a str of the characters).
fn pctEncode(s: str, keep: str): str {
  var out = []
  for i in 0..s.len() {
    var c = s.byte(i)
    var ch = c < 128 ? char(c) : ""
    if (c >= 48 && c <= 57) || (c >= 65 && c <= 90) || (c >= 97 && c <= 122) || (c < 128 && keep.has(ch)) { out.push(ch) }
    else { out.push(hexByte(c)) }
  }
  return out.join("")
}
fn hexVal(c: num): num { return c >= 48 && c <= 57 ? c - 48 : c >= 65 && c <= 70 ? c - 55 : c >= 97 && c <= 102 ? c - 87 : -1 }
// %XX sequences as the bytes they stand for (UTF-8); strict: a bad one throws URIError, else it stays as it is.
fn pctDecode(s: str, plus: bool, strict: bool): str {
  if !s.has("%") && !(plus && s.has("+")) { return s }
  var bytes = []
  var i = 0
  var n = s.len()
  while i < n {
    var c = s.byte(i)
    if c == 37 && i + 2 < n + 0 && hexVal(s.byte(i + 1)) >= 0 && hexVal(s.byte(i + 2)) >= 0 {
      bytes.push(hexVal(s.byte(i + 1)) * 16 + hexVal(s.byte(i + 2)))
      i += 3
      continue
    }
    if c == 37 && strict { throw thrown(URIError("URI malformed")) }
    bytes.push(plus && c == 43 ? 32 : c)
    i += 1
  }
  var t = bytesText(bytes)
  if strict && t.has(char(0xFFFD)) && !s.has(char(0xFFFD)) { throw thrown(URIError("URI malformed")) }
  return t
}

pub class URIError : Error {
  fn init(message?: any) { super.init(message) self.name = "URIError" }
}

pub fn encodeURIComponent(s: any): str { return pctEncode(string(s), "-_.!~*'()") }
pub fn encodeURI(s: any): str { return pctEncode(string(s), "-_.!~*'();/?:@&=+$,#") }
pub fn decodeURIComponent(s: any): str { return pctDecode(string(s), false, true) }
pub fn decodeURI(s: any): str { return pctDecode(string(s), false, true) }

var specialPorts = {"http:": "80", "https:": "443", "ws:": "80", "wss:": "443", "ftp:": "21", "file:": ""}

// JS URL: new URL(input, base). Its parts are fields; href, host and origin follow them when the URL changes
// through its methods or its searchParams.
pub class URL {
  var href: str = ""
  var protocol: str = ""
  var username: str = ""
  var password: str = ""
  var host: str = ""
  var hostname: str = ""
  var port: str = ""
  var pathname: str = ""
  var search: str = ""
  var hash: str = ""
  var origin: str = ""
  var searchParams: any = nil
  fn init(input: any, base?: any) {
    var s = trim(string(isa(input, URL) ? input.href : input))
    var u = nil
    if base != nil {
      var b = isa(base, URL) ? base : URL(base)
      u = parseUrl(resolveUrl(s, b))
    } else {
      u = parseUrl(s)
    }
    if u == nil { throw thrown(TypeError("Invalid URL")) }
    self.protocol = u.protocol self.username = u.username self.password = u.password self.hostname = u.hostname
    self.port = u.port self.pathname = u.pathname self.search = u.search self.hash = u.hash
    self.searchParams = URLSearchParams(self.search)
    self.searchParams.owner = self
    self.rebuild()
  }
  fn rebuild() {
    self.host = self.port == "" ? self.hostname : self.hostname + ":" + self.port
    var special = specialPorts.has(self.protocol)
    self.origin = special && self.protocol != "file:" ? self.protocol + "//" + self.host : "null"
    var auth = self.username != "" || self.password != "" ? self.username + (self.password != "" ? ":" + self.password : "") + "@" : ""
    var slashes = special || self.hostname != "" ? "//" : ""
    self.href = self.protocol + slashes + auth + self.host + self.pathname + self.search + self.hash
  }
  fn toString(): str { return self.href }
  fn toJSON(): str { return self.href }
}
// JS URL.canParse(input, base)
pub fn urlCanParse(input: any, base?: any): bool {
  try { URL(input, base) return true } catch e { return false }
}

fn schemeEnd(s: str): num {  // the index of the ':' after a scheme, or -1
  if s.len() == 0 { return -1 }
  var c = s.byte(0)
  if !((c >= 65 && c <= 90) || (c >= 97 && c <= 122)) { return -1 }
  for i in 1..s.len() {
    var d = s.byte(i)
    if d == 58 { return i }
    if !((d >= 65 && d <= 90) || (d >= 97 && d <= 122) || (d >= 48 && d <= 57) || d == 43 || d == 45 || d == 46) { return -1 }
  }
  return -1
}

fn resolveUrl(s: str, b: URL): str {
  var e = schemeEnd(s)
  if e >= 0 {
    var scheme = strings.lower(s.slice(0, e + 1))
    // http:x relative to an http base: a path
    if scheme == b.protocol && specialPorts.has(scheme) && !(s.slice(e + 1, s.len()).len() > 0 && (s[e + 1] == "/" || s[e + 1] == "\\")) { s = s.slice(e + 1, s.len()) }
    else { return s }
  }
  var auth = b.username != "" ? b.username + (b.password != "" ? ":" + b.password : "") + "@" : ""
  var root = b.protocol + "//" + auth + b.host
  if strings.startsWith(s, "//") || strings.startsWith(s, "\\\\") { return b.protocol + s }
  if strings.startsWith(s, "/") || strings.startsWith(s, "\\") { return root + s }
  if s == "" { return root + b.pathname + b.search }
  if strings.startsWith(s, "?") { return root + b.pathname + s }
  if strings.startsWith(s, "#") { return root + b.pathname + b.search + s }
  var dir = b.pathname
  var cut = -1
  for i in 0..dir.len() { if dir[i] == "/" { cut = i } }
  return root + (cut >= 0 ? dir.slice(0, cut + 1) : "/") + s
}

// "." and ".." taken out of a path.
fn dotless(path: str): str {
  var parts = path.split("/")
  var out = []
  for i in 0..len(parts) {
    var p = parts[i]
    var last = i == len(parts) - 1
    var low = strings.lower(p)
    if p == "." || low == "%2e" {
      if last { out.push("") }
      continue
    }
    if p == ".." || low == ".%2e" || low == "%2e." || low == "%2e%2e" {
      if len(out) > 1 { out.pop() }
      if last { out.push("") }
      continue
    }
    out.push(p)
  }
  var r = out.join("/")
  return r == "" ? "/" : r
}

fn parseUrl(s: str): any {
  var e = schemeEnd(s)
  if e < 0 { return nil }
  var u = {protocol: strings.lower(s.slice(0, e + 1)), username: "", password: "", hostname: "", port: "", pathname: "", search: "", hash: ""}
  var rest = s.slice(e + 1, s.len())
  // fragment and query
  var h = rest.find("#")
  if h >= 0 { u.hash = rest.slice(h, rest.len()) rest = rest.slice(0, h) if u.hash == "#" { u.hash = "" } else { u.hash = pctEncode(u.hash, "#-_.!~*'();/?:@&=+$,%[]") } }
  var q = rest.find("?")
  if q >= 0 { u.search = rest.slice(q, rest.len()) rest = rest.slice(0, q) if u.search == "?" { u.search = "" } else { u.search = pctEncode(u.search, "?-_.!~*'();/:@&=+$,%[]") } }
  var special = specialPorts.has(u.protocol)
  rest = strings.replace(rest, "\\", "/")
  if special || strings.startsWith(rest, "//") {
    var i = 0
    while i < rest.len() && rest[i] == "/" { i += 1 }
    if !special && i != 2 { u.pathname = rest return u }
    rest = rest.slice(i, rest.len())
    var slash = rest.find("/")
    var auth = slash >= 0 ? rest.slice(0, slash) : rest
    var path = slash >= 0 ? rest.slice(slash, rest.len()) : ""
    var at = -1
    for j in 0..auth.len() { if auth[j] == "@" { at = j } }
    if at >= 0 {
      var info = auth.slice(0, at)
      auth = auth.slice(at + 1, auth.len())
      var colon = info.find(":")
      u.username = pctEncode(colon >= 0 ? info.slice(0, colon) : info, "-_.!~*'();&=+$,%")
      u.password = colon >= 0 ? pctEncode(info.slice(colon + 1, info.len()), "-_.!~*'();&=+$,%") : ""
    }
    var host = auth
    var port = ""
    var lastColon = -1
    for j in 0..auth.len() { if auth[j] == ":" { lastColon = j } }
    if lastColon >= 0 && !(strings.startsWith(auth, "[") && auth.slice(lastColon, auth.len()).has("]")) {
      host = auth.slice(0, lastColon)
      port = auth.slice(lastColon + 1, auth.len())
      for j in 0..port.len() { if port.byte(j) < 48 || port.byte(j) > 57 { return nil } }
      if port != "" { port = numberText(toNumber(port)) if toNumber(port) > 65535 { return nil } }
    }
    if specialPorts.has(u.protocol) && specialPorts[u.protocol] == port { port = "" }
    host = strings.lower(pctDecode(host, false, false))
    if host == "" && u.protocol != "file:" && special { return nil }
    for j in 0..host.len() { var c = host[j] if c == " " || c == "<" || c == ">" || c == "^" || c == "|" || c == "%" { return nil } }
    u.hostname = host
    u.port = port
    u.pathname = dotless(path == "" ? "/" : pctEncode(path, "/-_.!~*'();:@&=+$,%[]|"))
    return u
  }
  u.pathname = pctEncode(rest, "/-_.!~*'();:@&=+$,%[]|")
  return u
}

// JS URLSearchParams: from "?a=1&b=2", a map, [[k, v]...] or another; kept in order. size is a field.
pub class URLSearchParams {
  var items: list = []
  var size: num = 0
  var owner: any = nil
  fn init(init?: any) {
    if init == nil { return }
    if isa(init, URLSearchParams) { for kv in init.items { self.items.push([kv[0], kv[1]]) } }
    else if typeOf(init) == "list" { for kv in init { self.items.push([string(kv[0]), string(kv[1])]) } }
    else if typeOf(init) == "map" { for k in init.keys() { self.items.push([string(k), string(init[k])]) } }
    else {
      var s = string(init)
      if strings.startsWith(s, "?") { s = s.slice(1, s.len()) }
      for part in s.split("&") {
        if part == "" { continue }
        var eq = part.find("=")
        var k = eq >= 0 ? part.slice(0, eq) : part
        var v = eq >= 0 ? part.slice(eq + 1, part.len()) : ""
        self.items.push([pctDecode(k, true, false), pctDecode(v, true, false)])
      }
    }
    self.size = len(self.items)
  }
  fn changed() {
    self.size = len(self.items)
    if self.owner != nil {
      var t = self.toString()
      self.owner.search = t == "" ? "" : "?" + t
      self.owner.rebuild()
    }
  }
  fn get(k: any): any { var key = string(k) for kv in self.items { if kv[0] == key { return kv[1] } } return nil }
  fn getAll(k: any): list { var key = string(k) var out = [] for kv in self.items { if kv[0] == key { out.push(kv[1]) } } return out }
  fn has(k: any, v?: any): bool {
    var key = string(k)
    for kv in self.items { if kv[0] == key && (v == nil || kv[1] == string(v)) { return true } }
    return false
  }
  fn append(k: any, v: any) { self.items.push([string(k), string(v)]) self.changed() }
  fn set(k: any, v: any) {
    var key = string(k)
    var out = []
    var done = false
    for kv in self.items {
      if kv[0] != key { out.push(kv) continue }
      if !done { out.push([key, string(v)]) done = true }
    }
    if !done { out.push([key, string(v)]) }
    self.items = out
    self.changed()
  }
  fn delete(k: any, v?: any) {
    var key = string(k)
    var out = []
    for kv in self.items { if !(kv[0] == key && (v == nil || kv[1] == string(v))) { out.push(kv) } }
    self.items = out
    self.changed()
  }
  fn sort() {
    self.items = sort(self.items, fn(a, b) { return a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0 })
    self.changed()
  }
  fn keys(): list { var out = [] for kv in self.items { out.push(kv[0]) } return out }
  fn values(): list { var out = [] for kv in self.items { out.push(kv[1]) } return out }
  fn entries(): list { var out = [] for kv in self.items { out.push([kv[0], kv[1]]) } return out }
  fn forEach(f: fn) { for kv in self.items { call(f, most(f), kv[1], kv[0], self, nil) } }
  fn toString(): str {
    var out = []
    for kv in self.items { out.push(formEncode(kv[0]) + "=" + formEncode(kv[1])) }
    return out.join("&")
  }
}
fn formEncode(s: str): str {
  var out = []
  for part in s.split(" ") { out.push(pctEncode(part, "*-._")) }
  return out.join("+")
}

// JS's comma operator (a, b, c): each evaluated in order; the last's value.
pub fn seq(...xs): any ! { return len(xs) == 0 ? nil : xs[len(xs) - 1] }

// JS Uint8Array, as fut's u8s: new Uint8Array(n | list | u8s).
pub fn Uint8Array(x?: any): any {
  if x == nil { return u8s(0) }
  if typeOf(x) == "number" { return u8s(x) }
  if typeOf(x) == "u8s" { return u8s(x) }
  return u8s(iter(x))
}
pub fn isBytes(x: any): bool ! { return typeOf(x) == "u8s" }

// A call of a function value with JS's leniency: arguments past the ones f takes are dropped.
pub fn fcall(f: any, ...args): any {
  var k = arity(f)[1]
  if k == nil || k >= len(args) { return f(...args) }
  return f(...args.slice(0, k))
}

// ---- Node's process, for a translated command-line program

// An object literal whose methods use this: f(o) fills in o, a new map, its methods' this.
pub fn withThis(f: fn): map { return f({}) }

// for await (x of xs): xs's values, each awaited, in order (a stream: its chunks).
pub fn awaitEach(xs: any): list {
  if isa(xs, Readable) { return xs.chunks() }
  var out = []
  for v in iter(xs) { out.push(await(v)) }
  return out
}

// console.error / console.warn: as console.log, to stderr.
pub fn logErr(...xs) {
  var parts = []
  for x in xs { parts.push(typeOf(x) == "string" ? x : inspect(x, 0)) }
  printErr(parts.join(" "))
}

// process.stdout and process.stderr: write(text) adds no newline, so a partial line waits for the rest (or the end).
pub class Writable {
  var err: bool
  var partial: str = ""
  fn init(err: bool) { self.err = err }
  fn write(text: any, ...rest): bool {
    var lines = (self.partial + string(text)).split("\n")
    self.partial = lines.pop()
    for l in lines { if self.err { printErr(l) } else { print(l) } }
    for r in rest { if typeOf(r) == "function" { queueMicrotask(r) } }  // write(text, done)
    return true
  }
  fn flush() {
    if self.partial == "" { return }
    var l = self.partial
    self.partial = ""
    if self.err { printErr(l) } else { print(l) }
  }
}

// process.stdin, a line at a time (readLine): for await gives its lines' text as chunks; on("data", f) gets each
// line ("\n" kept) as it comes, on("end", f) the end, while the event loop runs (it doesn't keep the loop alive).
pub class Readable {
  var listeners: map = {}
  var reading: any = nil
  var ended: bool = false
  fn chunks(): list {
    var out = []
    var l = readLine()
    while l != nil { out.push(l + "\n") l = readLine() }
    self.ended = true
    return out
  }
  fn on(ev: str, f: fn): any {
    if !self.listeners.has(ev) { self.listeners[ev] = [] }
    self.listeners[ev].push(f)
    if ev == "data" || ev == "end" { self.read() }
    return self
  }
  fn once(ev: str, f: fn): any { return self.on(ev, f) }
  fn setEncoding(e: any): any { return self }
  fn resume(): any { self.read() return self }
  fn pause(): any { return self }
  fn unref(): any { if self.reading != nil { self.reading.refed = false } return self }
  fn emit(ev: str, v: any) { if self.listeners.has(ev) { for f in self.listeners[ev] { fcall(f, v) } } }
  fn read() {
    if self.reading != nil || self.ended { return }
    var me = self
    self.reading = backgroundCall(spawn readLine(), fn(l) {
      me.reading = nil
      if l == nil { me.ended = true me.emit("end", nil) me.emit("close", nil) return }
      me.emit("data", l + "\n")
      me.read()
    })
  }
}

pub class Process {
  var argv: list = []
  var platform: str = "darwin"
  var exitCode: any = nil
  var stdin: any = nil
  var stdout: any = nil
  var stderr: any = nil
  var signals: map = {}   // "SIGINT" -> its listeners
  var waiting: any = nil  // the background waitSignal for them
  fn init() {
    self.argv = ["fut", "", ...args()]
    self.stdin = Readable()
    self.stdout = Writable(false)
    self.stderr = Writable(true)
  }
  fn cwd(): str { return cwd() }
  // ends the program: process.exit(code), else process.exitCode, else 0
  fn exit(code?: any): any {
    self.stdout.flush()
    self.stderr.flush()
    exit(code ?? self.exitCode ?? 0)
  }
  // process.on("SIGINT", f): fut's waitSignal in the background (it doesn't keep the program running, as in Node).
  // A signal with no listener left ends the program as it would have. Other events ("exit", ...) aren't sent.
  fn on(ev: str, f: fn): any {
    if ev.slice(0, 3) != "SIG" { return self }
    if !self.signals.has(ev) { self.signals[ev] = [] }
    self.signals[ev].push(f)
    self.listen()
    return self
  }
  fn once(ev: str, f: fn): any {
    var me = self
    var g = [nil]  // (a closure copies what it captures: the list is shared)
    g[0] = fn(...a) { me.off(ev, g[0]) fcall(f, ...a) }
    return self.on(ev, g[0])
  }
  fn off(ev: str, f: any): any {
    if self.signals.has(ev) { self.signals[ev] = filter(self.signals[ev], fn(x) { return x != f }) }
    return self
  }
  fn removeListener(ev: str, f: any): any { return self.off(ev, f) }
  fn removeAllListeners(ev?: any): any {
    if ev == nil { self.signals = {} } else if self.signals.has(ev) { self.signals[ev] = [] }
    return self
  }
  fn listen() {
    if self.waiting != nil { backgroundDrop(self.waiting.task) self.waiting = nil }
    var names = self.signals.keys()
    if len(names) == 0 { return }
    var me = self
    self.waiting = backgroundCall(spawn waitSignal(names), fn(name) {
      me.waiting = nil
      if name == nil { return }
      var fs = me.signals[name] ?? []
      if len(fs) == 0 {
        me.stdout.flush()
        me.stderr.flush()
        exit(128 + (name == "SIGINT" ? 2 : name == "SIGTERM" ? 15 : name == "SIGHUP" ? 1 : 0))
      }
      for f in fs.slice(0, len(fs)) { fcall(f, name) }
      me.listen()
    })
    self.waiting.refed = false
  }
  fn envMap(): map {  // process.env as a value (every variable; env(name) reads one)
    var r = exec(["/usr/bin/env"])
    var m = {}
    for line in r.out.split("\n") {
      var i = line.find("=")
      if i > 0 { m[line.slice(0, i)] = line.slice(i + 1, line.len()) }
    }
    return m
  }
  fn pid(): num { return processId() }
  fn ppid(): num { return parseNum(exec(["/bin/ps", "-o", "ppid=", "-p", str(self.pid())]).out.trim()) }
  fn execPath(): str { return exec(["/bin/ps", "-o", "comm=", "-p", str(self.pid())]).out.trim() }
  fn getuid(): num { return parseNum(exec(["/usr/bin/id", "-u"]).out.trim()) }
  fn kill(pid: num, sig?: any): bool {
    if !killProcess(pid, sig ?? "SIGTERM") {
      var e = Error("kill ESRCH")
      e.name = "Error"
      throw e
    }
    return true
  }
  fn hrtime(): list { var t = clock() return [floor(t), floor((t - floor(t)) * 1e9)] }
  fn uptime(): num { return clock() }
}
pub var process = Process()

// A translated program's entry module says first which file it is: process.argv[1].
pub fn entry(file: str) { process.argv[1] = file }

// A translated program's main(): the event loop runs; then it ends with process.exitCode.
pub fn main() {
  runEvents()
  process.stdout.flush()
  process.stderr.flush()
  if process.exitCode != nil && process.exitCode != 0 { exit(process.exitCode) }
}

// ---- Date: a time in ms since 1970, UTC; local time through the system's offset (date +%z)

pub class Date {
  var ms: num
  fn init(v?: any) {
    if v == nil { self.ms = floor(time() * 1000) }
    else if typeOf(v) == "number" { self.ms = v }
    else if isa(v, Date) { self.ms = v.ms }
    else { self.ms = parseDate(string(v)) }
  }
  fn getTime(): num { return self.ms }
  fn valueOf(): num { return self.ms }
  fn toISOString(): str {
    if self.ms != self.ms { throw RangeError("Invalid time value") }
    var c = civil(self.ms)
    return (c.y < 0 || c.y > 9999 ? (c.y < 0 ? "-" : "+") + digits(abs(c.y), 6) : digits(c.y, 4)) + "-" + digits(c.mo, 2) + "-" + digits(c.d, 2) + "T" +
      digits(c.h, 2) + ":" + digits(c.mi, 2) + ":" + digits(c.s, 2) + "." + digits(c.ms, 3) + "Z"
  }
  fn toJSON(): any { return self.ms != self.ms ? nil : self.toISOString() }
  fn getUTCFullYear(): num { return civil(self.ms).y }
  fn getUTCMonth(): num { return civil(self.ms).mo - 1 }
  fn getUTCDate(): num { return civil(self.ms).d }
  fn getUTCHours(): num { return civil(self.ms).h }
  fn getUTCMinutes(): num { return civil(self.ms).mi }
  fn getUTCSeconds(): num { return civil(self.ms).s }
  fn getTimezoneOffset(): num { return -localOffset(self.ms) / 60000 }
  // en-US: 3:04:05 PM
  fn toLocaleTimeString(...rest): str {
    var c = civil(self.ms + localOffset(self.ms))
    var h = c.h % 12
    return str(h == 0 ? 12 : h) + ":" + digits(c.mi, 2) + ":" + digits(c.s, 2) + (c.h < 12 ? " AM" : " PM")
  }
  // en-US: 1/2/2026
  fn toLocaleDateString(...rest): str {
    var c = civil(self.ms + localOffset(self.ms))
    return "{c.mo}/{c.d}/{c.y}"
  }
  fn toLocaleString(...rest): str { return self.toLocaleDateString() + ", " + self.toLocaleTimeString() }
}
fn digits(n: num, k: num): str ! {
  var s = str(n)
  while s.len() < k { s = "0" + s }
  return s
}
// ms since 1970 -> the UTC calendar date and time (Howard Hinnant's days_from_civil, inverted)
fn civil(ms: num): map ! {
  var days = floor(ms / 86400000)
  var t = ms - days * 86400000
  var z = days + 719468
  var era = floor(z / 146097)
  var doe = z - era * 146097
  var yoe = floor((doe - floor(doe / 1460) + floor(doe / 36524) - floor(doe / 146096)) / 365)
  var doy = doe - (365 * yoe + floor(yoe / 4) - floor(yoe / 100))
  var mp = floor((5 * doy + 2) / 153)
  var d = doy - floor((153 * mp + 2) / 5) + 1
  var mo = mp < 10 ? mp + 3 : mp - 9
  var y = yoe + era * 400 + (mo <= 2 ? 1 : 0)
  return {y: y, mo: mo, d: d, h: floor(t / 3600000), mi: floor(t / 60000) % 60, s: floor(t / 1000) % 60, ms: t % 1000}
}
fn daysFrom(y: num, mo: num, d: num): num ! {
  var yy = mo <= 2 ? y - 1 : y
  var era = floor(yy / 400)
  var yoe = yy - era * 400
  var doy = floor((153 * (mo > 2 ? mo - 3 : mo + 9) + 2) / 5) + d - 1
  var doe = yoe * 365 + floor(yoe / 4) - floor(yoe / 100) + doy
  return era * 146097 + doe - 719468
}
// An ISO date (2026-01-02, 2026-01-02T03:04:05.678Z, with an offset +01:00 or none: UTC), else NaN.
fn parseDate(s: str): num {
  var m = RegExp("^(\\d\{4\})-(\\d\{2\})-(\\d\{2\})(?:T(\\d\{2\}):(\\d\{2\})(?::(\\d\{2\})(?:\\.(\\d\{1,3\})\\d*)?)?(Z|[+-]\\d\{2\}:\\d\{2\})?)?$", "").exec(s)
  if m == nil { return 0 / 0 }
  var n = fn(i) { return m[str(i)] == nil ? 0 : parseNum(m[str(i)]) }
  var frac = m["7"] == nil ? 0 : parseNum((m["7"] + "00").slice(0, 3))
  var ms = daysFrom(n(1), n(2), n(3)) * 86400000 + n(4) * 3600000 + n(5) * 60000 + n(6) * 1000 + frac
  var z = m["8"]
  if z != nil && z != "Z" {
    var off = parseNum(z.slice(1, 3)) * 3600000 + parseNum(z.slice(4, 6)) * 60000
    ms = z[0] == "+" ? ms - off : ms + off
  }
  return ms
}
// The system's offset from UTC at ms, in ms (east positive).
fn localOffset(ms: num): num {
  var r = exec(["/bin/date", "-r", str(floor(ms / 1000)), "+%z"])
  var z = r.out.trim()
  if r.code != 0 || z.len() != 5 { return 0 }
  var off = parseNum(z.slice(1, 3)) * 3600000 + parseNum(z.slice(3, 5)) * 60000
  return z[0] == "-" ? -off : off
}

// ---- Buffer (Node's): bytes, as fut's u8s (a Uint8Array, as Node's Buffer is one)

var B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"

// Buffer.from(text, encoding) (utf8, base64, base64url, hex, latin1) or Buffer.from(bytes | list).
pub fn bufferFrom(x: any, enc?: any): any {
  if typeOf(x) == "string" { var e = enc ?? "utf8" return e == "utf8" || e == "utf-8" ? u8s(x) : u8s(textBytes(x, e)) }
  return Uint8Array(x)
}
// Buffer.concat(list): one buffer of them all (a chunk may be text: its UTF-8).
pub fn bufferConcat(xs: list, n?: num): any {
  var parts = []
  for x in xs { parts.push(typeOf(x) == "string" ? x : typeOf(x) == "u8s" ? x.text() : u8s(x).text()) }
  var b = u8s(parts.join(""))
  return n != nil && n < len(b) ? b.slice(0, n) : b
}
pub fn bufferAlloc(n: num): any { return u8s(n) }
pub fn bufferByteLength(x: any, enc?: any): num {
  if typeOf(x) != "string" { return len(x) }
  var e = enc ?? "utf8"
  return e == "utf8" || e == "utf-8" ? x.len() : len(textBytes(x, e))
}
// buf.toString(encoding)
pub fn bufferText(b: any, enc?: any): str {
  var e = enc ?? "utf8"
  if typeOf(b) != "u8s" { b = u8s(b) }
  if e == "utf8" || e == "utf-8" { return utf8(b) ? b.text() : bytesText(b.toList()) }
  if e == "hex" {
    var out = []
    for x in b { out.push("0123456789abcdef"[x >> 4] + "0123456789abcdef"[x & 15]) }
    return out.join("")
  }
  if e == "base64" || e == "base64url" { return base64(b, e == "base64url") }
  if e == "latin1" || e == "binary" || e == "ascii" { var out = [] for x in b { out.push(char(e == "ascii" ? x & 127 : x)) } return out.join("") }
  throw TypeError("Unknown encoding: " + string(e))
}
// Are these bytes UTF-8 as it should be (so they're the text as they are; else a bad sequence reads as U+FFFD)?
fn utf8(b: any): bool {
  var i = 0
  var n = len(b)
  while i < n {
    var c = b[i]
    if c < 0x80 { i += 1 continue }
    var k = c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 0
    if k == 0 || i + k >= n { return false }
    var cp = k == 1 ? c & 0x1F : k == 2 ? c & 0x0F : c & 0x07
    for j in 1..k + 1 {
      var d = b[i + j]
      if d < 0x80 || d > 0xBF { return false }
      cp = cp * 64 + (d & 0x3F)
    }
    if (k == 2 && cp < 0x800) || (k == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp < 0xE000) { return false }
    i += k + 1
  }
  return true
}
fn textBytes(s: str, enc: any): list {
  if enc == "utf8" || enc == "utf-8" { return u8s(s).toList() }
  if enc == "hex" {
    var out = []
    var i = 0
    while i + 1 < s.len() {
      var v = parseInt(s.slice(i, i + 2), 16)
      if v != v { break }
      out.push(v)
      i += 2
    }
    return out
  }
  if enc == "base64" || enc == "base64url" { return unbase64(s) }
  if enc == "latin1" || enc == "binary" || enc == "ascii" { var out = [] for c in chars(s) { out.push(charCodeAt(c, 0) & 255) } return out }
  throw TypeError("Unknown encoding: " + string(enc))
}
fn base64(l: any, url: bool): str {  // (l: a list or a u8s)
  var out = []
  var i = 0
  var n = len(l)
  while i < n {
    var a = l[i]
    var b = i + 1 < n ? l[i + 1] : 0
    var c = i + 2 < n ? l[i + 2] : 0
    out.push(B64[a >> 2] + B64[((a & 3) << 4) | (b >> 4)])
    out.push(i + 1 < n ? B64[((b & 15) << 2) | (c >> 6)] : url ? "" : "=")
    out.push(i + 2 < n ? B64[c & 63] : url ? "" : "=")
    i += 3
  }
  var t = out.join("")
  return url ? strings.replace(strings.replace(t, "+", "-"), "/", "_") : t
}
fn unbase64(s: str): list {
  var out = []
  var acc = 0
  var bits = 0
  for i in 0..s.len() {
    var c = s.byte(i)
    var v = c >= 65 && c <= 90 ? c - 65 : c >= 97 && c <= 122 ? c - 71 : c >= 48 && c <= 57 ? c + 4 : c == 43 || c == 45 ? 62 : c == 47 || c == 95 ? 63 : -1
    if v < 0 { continue }
    acc = ((acc << 6) | v) & 0xFFFFFF
    bits += 6
    if bits >= 8 { bits -= 8 out.push((acc >> bits) & 255) }
  }
  return out
}

// structuredClone(v): a deep copy of data (lists, maps, Date, Map, Set; class instances as they are)
pub fn structuredClone(v: any): any {
  var t = typeOf(v)
  if t == "list" { var out = [] for x in v { out.push(structuredClone(x)) } return out }
  if t == "map" { var out = {} for k in v.keys() { out[k] = structuredClone(v[k]) } return out }
  if t == "u8s" { return u8s(v.toList()) }
  if isa(v, Date) { return Date(v.ms) }
  if isa(v, Map) { var m = Map() for kv in v.entries() { m.set(structuredClone(kv[0]), structuredClone(kv[1])) } return m }
  if isa(v, Set) { var s = Set() for x in v.values() { s.add(structuredClone(x)) } return s }
  return v
}

// Atomics.wait(..., ms) as code uses it to pause: sleeps; "timed-out"
pub fn sleepMs(ms: any): str {
  if typeOf(ms) == "number" && ms > 0 { sleep(ms / 1000) }
  return "timed-out"
}
