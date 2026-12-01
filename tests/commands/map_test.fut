// fut map: packages, files and declarations with line ranges; --pub, --json, names; hashes; --effects; --budget
import "commands.fut" as c

fn pkgTree(name: str): str {
  var d = c.scratch(name)
  c.copyTree(c.program("pkg"), d)
  return d
}

// a line of text with a, then spaces (at least one), then b at its end: a declaration and its aligned comment
fn aligned(text: str, a: str, b: str): bool {
  for l in text.split("\n") {
    var at = l.find(a)
    if at < 0 { continue }
    var rest = l.slice(at + len(a), len(l))
    var t = rest.trim()
    if len(rest) > len(t) && rest.slice(0, 1) == " " && t == b { return true }
  }
  return false
}

// what the line declaring k says after its line range (`k   // 3-5, does io` -> "does io"), or nil
fn said(text: str, k: str) {
  for l in text.split("\n") {
    var at = l.find(k + " ")
    if at < 0 { continue }
    var rest = l.slice(at + len(k), len(l)).trim()
    if rest.slice(0, 3) != "// " { continue }
    var i = 3
    while i < len(rest) && (rest[i] == "-" || (rest[i] >= "0" && rest[i] <= "9")) { i += 1 }
    if i > 3 && rest.slice(i, i + 2) == ", " { return rest.slice(i + 2, len(rest)) }
  }
  return nil
}

fn records(out: str): list { return c.jsonLines(out) }
fn named(recs: list, name: str): map {
  for r in recs { if r.name == name { return r } }
  return {}
}

test "fut map: packages, files, declarations and line ranges; --pub; --json; a filter; contracts take no room; hashes" {
  var d = pkgTree("map")
  var main = d + "/app/main.fut"
  var t = c.fut(["map"], main)
  var p = c.fut(["map", "--pub"], main)
  var j = c.fut(["map", "--json"], main)
  var f = c.fut(["map"], main, ["geom"])
  var none = c.fut(["map"], main, ["nothing"])
  var recs = records(j.out)
  var area = named(recs, "area")
  var ln = named(recs, "len")
  expect t.code == 0 && t.out.has("pkg app 0.0.0  // fut.pkg") && t.out.has("pkg geom 0.3.0  // ../geom/fut.pkg")
  expect t.out.has("  geom.fut  // root") && t.out.has("    fn hidden()") && t.out.has("      fn len()") && aligned(t.out, "pub class Vec", "// 1-4")
  expect !p.out.has("hidden") && !p.out.has("util.fut") && p.out.has("pub fn area(r)")
  expect area.package == "geom" && area.line == 3 && area.pub == true && ln.in == "Vec" && ln.line == 3 && ln.end == 3
  expect !f.out.has("pkg app") && f.out.has("pkg geom") && none.code == 1 && !(t.out + j.out).has("does")
  var geom = readFile(d + "/geom/geom.fut")
  var vec = readFile(d + "/geom/vec.fut")
  writeFile(d + "/geom/geom.fut", c.replaced(geom, "pub fn area(r) \{", "pub fn area(r)\n  requires r >= 0\n\{"))
  writeFile(d + "/geom/vec.fut", c.replaced(vec, "pub class Vec \{\n", "pub class Vec \{\n  invariant self.x != nil\n"))
  var marked = c.fut(["map"], main, ["geom"]).out  // contracts take no room: the map shows declarations only
  var recs2 = records(c.fut(["map", "--json"], main).out)
  expect aligned(marked, "pub fn area(r)", "// 3-5") && aligned(marked, "pub class Vec", "// 1-5") && !marked.has("invariant")
  // a declaration's hash changes with its text, not with where it is; its deep hash with its text or what it calls
  var h1 = named(recs, "area").hash ?? ""
  expect len(h1) == 12 && h1 != named(recs2, "area").hash && named(recs, "len").hash == named(recs2, "len").hash
  expect named(recs, "hidden").hash == named(recs2, "hidden").hash
  var d1 = named(recs, "area").deep ?? ""
  expect len(d1) == 12 && d1 != named(recs2, "area").deep && named(recs, "hidden").deep == named(recs2, "hidden").deep
  c.removeTree(d)
}

test "fut map --effects: what each function that declares none does, followed through its calls" {
  var f = c.program("effects.fut")
  var t = c.fut(["map", "--effects"], f)
  var recs = {}
  for r in records(c.fut(["map", "--json", "--effects"], f).out) { if r.type == "fn" || r.type == "method" { recs[r.name] = r } }
  var want = {"hit(n: num)": "does nothing", "shout()": "does io", "override fn shout()": "does io, Log", "add(a, b)": "does nothing",
              "says(h)": "does nothing; .shout() may do io, Log", "tick(h: Hero)": "does io, Log", "apply(xs, f)": "does what f does",
              "shows()": "does io", "passOn(g)": "does what g does", "stored(m)": "does what it calls through values", "later()": "does clock",
              "roll()": "does random", "captured()": "does nothing", "sends(c)": "does chan", "spawner()": "does spawn"}
  var wrong = []
  for k in want { if said(t.out, k) != want[k] { wrong.push("{k}: {said(t.out, k)}") } }
  expect wrong == []
  var quiet = ""
  for l in t.out.split("\n") { if l.has("quiet() !") { quiet = l } }
  expect quiet != "" && !quiet.has("does")
  expect recs.apply.doesWhatParams == ["f"] && recs.says.mayDo == ["io", "Log"] && recs.says.mayVia == ["shout"]
  expect recs.stored.callsValues == true && recs.quiet.does == nil
}

// as fut map counts tokens: 2.3 characters a token, a run of spaces as one
fn tokens(out: str): num {
  var n = 0
  var space = false
  for i in 0..len(out) {
    if out[i] != " " || !space { n += 1 }
    space = out[i] == " "
  }
  return int((n * 10 + 22) / 23)
}
fn body(out: str): str {  // without the notes a budget adds
  var keep = []
  for l in out.split("\n") { if !c.startsWith(l, "// the whole map") && !c.startsWith(l, "// For more") { keep.push(l) } }
  return keep.join("\n")
}

test "fut map --budget and names: less detail past the budget; several names, parts of names, letters in order, globs; read from the source when it doesn't compile" {
  var d = pkgTree("mapbudget")
  writeFile(d + "/solo.fut", "fn draw() \{ }\nfn drawAll() \{ }\nclass Pen \{\n  var ink = 0\n  fn draw() \{ }\n}\n")
  var main = d + "/app/main.fut"
  fn map(args: list, names?): map { return c.fut(["map"] + args, main, names ?? []) }
  var full = map([])
  expect full.out == map(["--budget", "0"]).out && !c.startsWith(full.out, "//")
  var top = map(["--budget", str(tokens(full.out) - 1)])
  expect top.out.has("shows top-level declarations") && aligned(top.out, "pub class Vec", "// 1-4, 2 methods") && !top.out.has("fn len()")
  expect !top.out.has("import \"./util.fut\"") && top.out.has("pub import \"./vec.fut\"")
  var files = map(["--budget", str(tokens(body(top.out)) - 1)])
  expect files.out.has("shows files only") && files.out.has("  geom.fut  // root, 4 lines, 4 declarations\n") && !files.out.has("fn ")
  var pkgs = map(["--budget", str(tokens(body(files.out)) - 1)])
  expect pkgs.out.has("shows packages only") && pkgs.out.has("pkg geom 0.3.0  // ../geom/fut.pkg, 3 files, 10 lines, ") && !pkgs.out.has(".fut  //")
  expect map(["--budget", "1"]).out.has("and still doesn't fit") && !pkgs.out.has("and still")
  var two = map([], ["len", "hidden"]).out
  expect two.has("fn len()") && two.has("fn hidden()") && two.has("pub class Vec") && !two.has("area") && !two.has("fn init")
  var member = map([], ["Vec.len"]).out
  expect member.has("fn len()") && member.has("pub class Vec") && !member.has("init")
  var part = map([], ["uni"]).out
  expect part.has("pub fn unit()") && !part.has("len")
  var letters = map([], ["hddn"]).out
  expect letters.has("letters in order") && letters.has("fn hidden()") && !letters.has("area")
  var glob = map([], ["*it"]).out
  expect glob.has("fn init(x, y)") && glob.has("pub fn unit()") && !glob.has("len")
  var some = map([], ["len", "zzz"])
  expect some.code == 0 && some.out.has("// nothing matches 'zzz'") && some.out.has("fn len()")
  var exact = c.fut(["map"], d + "/solo.fut", ["draw"]).out
  expect aligned(exact, "fn draw()", "// 1") && aligned(exact, "fn draw()", "// 5") && !exact.has("fn drawAll()") && !exact.has("var ink")
  expect exact.has("1 more name contains 'draw' (*draw* shows them): drawAll")
  var kinds = []
  for r in records(map(["--json"], ["len"]).out) { if r.type == "class" || r.type == "method" { kinds.push(r.name) } }
  var k = kinds.join(",")
  expect k == "Vec,len" || k == "len,Vec"
  writeFile(d + "/geom/util.fut", "pub fn sq(x) \{ return x * }\n")  // it doesn't compile: the map is read from the source
  var broken = map([])
  var brokenPub = map(["--pub"])
  var brokenJson = map(["--json"])
  if !c.WASM {  // (natively: fut check's compile)
    expect broken.code == 0 && c.startsWith(broken.out, "// it doesn't compile (fut check ") && broken.err.has("util.fut:1:")
    expect broken.out.slice(broken.out.find("\n") + 1, len(broken.out)) == full.out
    expect !brokenPub.out.has("util.fut") && !brokenPub.out.has("hidden") && brokenPub.out.has("pub fn area(r)")
    var allJson = true
    for l in c.lines(brokenJson.out) { allJson = allJson && c.startsWith(l, "\{") }
    expect brokenJson.err.has("read from the source alone") && allJson
  }
  c.removeTree(d)
}
