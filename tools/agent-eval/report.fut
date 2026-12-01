// Summarize an agent-eval results folder (run.py --out): pass rates, cost, and the errors agents ran into.
//
//   fut tools/agent-eval/report.fut [build/agent-eval] [--kind feature|planted] [--by-task]
import "std/js" as js
import "std/lists" as lists
import "std/regex" as regex
import "std/strings" as strings

fn dirOf(p: str): str {
  var i = len(p) - 1
  while i > 0 && p[i] != "/" { i -= 1 }
  return p.slice(0, i)
}

var HERE = dirOf(realPath(programPath()))
var CHECKED = ["type", "no-field", "no-method", "arity", "effect"]  // codes some compile-time check reports

fn mean(xs: list): num { return len(xs) > 0 ? lists.sum(xs) / len(xs) : 0 }
// x with digits after the point, an exact tie to the even digit (76.5 -> "76"), as Python's format does
fn fixed(x: num, digits: num): str {
  var exact = js.toFixed(x, 100)  // (exact for these: no more fractional bits than that)
  var dot = exact.find(".")
  var rest = exact.slice(dot + 1 + digits, len(exact))
  var kept = exact.slice(0, digits == 0 ? dot : dot + 1 + digits)
  if rest[0] == "5" && strings.count(rest, "0") == len(rest) - 1 && (kept.byte(len(kept) - 1) - 48) % 2 == 0 { return kept }
  return js.toFixed(x, digits)
}
fn count(l: list, f: fn): num { return lists.count(l, f) }
fn checked(e: list): bool { return lists.contains(CHECKED, e[0]) }

// the first n characters of s (not bytes)
fn chars(s: str, n: num): str {
  var i = 0
  var seen = 0
  while i < len(s) {
    var b = s.byte(i)
    if b < 0x80 || b >= 0xc0 {  // a character starts here
      if seen == n { return s.slice(0, i) }
      seen += 1
    }
    i += 1
  }
  return s
}

var QUOTED = regex.compile("\"[^\"]*\"")
var SINGLE = regex.compile("'[^']*'")
var PARENS = regex.compile("\\([^)]*\\)")
var DIGITS = regex.compile("\\d+")

// an error message with its specifics blanked, to group the same mistake
fn shape(msg: str): str {
  msg = QUOTED.replace(msg, "\"…\"")
  msg = SINGLE.replace(msg, "'…'")
  msg = PARENS.replace(msg, "(…)")
  return chars(DIGITS.replace(msg, "N"), 110)
}

// rs grouped by the strings key(r) gives, in the order of their keys (as tuples compare): [[key, [r...]]]
fn groupBy(rs: list, key: fn): list {
  var at = {}
  var out = []
  for r in rs {
    var k = key(r)
    var id = k.join(char(1))
    if at[id] == nil {
      at[id] = len(out)
      out.push([k, []])
    }
    out[at[id]][1].push(r)
  }
  return lists.sortBy(out, fn(g) { return g[0].join(char(1)) })
}

fn main() {
  var a = args()
  var out = HERE + "/../../build/agent-eval"
  var kind = nil
  var byTask = false
  var i = 0
  while i < len(a) {
    if a[i] == "--kind" {
      kind = a[i + 1]
      i += 1
    } else if a[i] == "--by-task" {
      byTask = true
    } else {
      out = a[i]
    }
    i += 1
  }
  var R = parseJson(readFile(out + "/results.json") ?? "[]")
  if kind != nil { R = lists.filter(R, fn(r) { return r.kind == kind }) }
  var groups = groupBy(R, fn(r) { return [r.kind, r.model, r.compiler] })

  print("| kind | model | compiler | runs | passed | turns | cost | secs | own errors: compile (checked) | runtime (checked) | failed expects | left in final code |")
  print("|---|---|---|---|---|---|---|---|---|---|---|---|")
  for g in groups {
    var rs = g[1]
    var ce = []
    var re = []
    var lat = []
    var failed = 0
    for r in rs {
      ce = ce + r.seen.compile
      re = re + r.seen.runtime
      lat = lat + r.latent
      failed += r.seen.failed_expects
    }
    print("| {g[0][0]} | {g[0][1]} | {g[0][2]} | {len(rs)} | {count(rs, fn(r) { return r.passed })} | " +
          "{fixed(mean(lists.map(rs, fn(r) { return r.turns })), 1)} | " +
          "${fixed(mean(lists.map(rs, fn(r) { return r.cost })), 3)} | {fixed(mean(lists.map(rs, fn(r) { return r.seconds })), 0)} | " +
          "{len(ce)} ({count(ce, checked)}) | {len(re)} ({count(re, checked)}) | {failed} | {len(lat)} |")
  }
  print("\ntotal cost ${fixed(lists.sum(lists.map(R, fn(r) { return r.cost })), 2)} over {len(R)} runs")

  // Which runs met at least one error a compile-time check reports, and where they met it.
  print("\nRuns that met an error of a checked kind (" + CHECKED.join(", ") + "):")
  for g in groups {
    var rs = g[1]
    var hitC = count(rs, fn(r) { return lists.any(r.seen.compile, checked) })
    var hitR = count(rs, fn(r) { return lists.any(r.seen.runtime, checked) })
    print("  {strings.padEnd(g[0][0], 8, " ")} {strings.padEnd(g[0][1], 7, " ")} {strings.padEnd(g[0][2], 4, " ")}: " +
          "at compile time in {hitC}/{len(rs)}, at run time in {hitR}/{len(rs)}")
  }

  var seen = {}  // key -> [n, model, compiler, where, code, message], in the order first seen
  var order = []
  for r in R {
    for where in ["compile", "runtime"] {
      for e in r.seen[where] {
        var k = [r.model, r.compiler, where, e[0], shape(e[1])]
        var id = k.join(char(1))
        if seen[id] == nil {
          seen[id] = [0] + k
          order.push(id)
        }
        seen[id][0] += 1
      }
    }
  }
  print("\nMost common errors agents ran into (model, compiler, when, code: message):")
  var common = lists.sortBy(lists.map(order, fn(id) { return seen[id] }), fn(x) { return -x[0] })
  for x in common.slice(0, len(common) < 25 ? len(common) : 25) {
    print("  {strings.padStart(str(x[0]), 3, " ")}  {x[1]} {x[2]} {strings.padEnd(x[3], 7, " ")} [{x[4]}] {x[5]}")
  }

  if byTask {
    print("\n| task | model | old passed | new passed | old turns | new turns |")
    print("|---|---|---|---|---|---|")
    for g in groupBy(R, fn(r) { return [r.task, r.model] }) {
      var o = lists.filter(g[1], fn(r) { return r.compiler == "old" })
      var n = lists.filter(g[1], fn(r) { return r.compiler == "new" })
      print("| {g[0][0]} | {g[0][1]} | {count(o, fn(r) { return r.passed })}/{len(o)} | {count(n, fn(r) { return r.passed })}/{len(n)} | " +
            "{fixed(mean(lists.map(o, fn(r) { return r.turns })), 1)} | {fixed(mean(lists.map(n, fn(r) { return r.turns })), 1)} |")
    }
  }
}
