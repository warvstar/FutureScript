// Interfaces: fut test fails until fut api writes the .api file, then again when a pub signature changes (text and
// JSON, with the declarations removed and added); private edits don't count; types, effects and an enum's variants
// are part of it. Packages: one .api each, and a breaking change (a contract's too) needs a version bump.
import "commands.fut" as c

var LIB = "// Squares a number.\npub fn sq(x) \{ return x * x }\nfn helper() \{ return 1 }\npub class P \{\n  var x = 0\n  fn init(x) \{ self.x = x }\n}\n"

test "fut api: written, checked by fut test; a pub signature's change, a type, an effect and an enum's variant" {
  var d = c.scratch("api")
  var main = d + "/main.fut"
  writeFile(d + "/lib.fut", LIB)
  writeFile(main, "import \"lib.fut\"\ntest \"sq\" \{ expect sq(3) == 9 }\n")
  var a = c.fut(["test"], main)
  expect a.code == 1 && a.out.has("API     lib.fut: has pub declarations but no lib.api yet")
  var w = c.fut(["api"], main)
  var api = readFile(d + "/lib.api") ?? ""
  expect w.code == 0 && w.out.has("wrote lib.api")
  expect api.has("// Squares a number.\npub fn sq(x)\n") && api.has("pub class P \{\n  var x = 0\n  fn init(x)\n}") && !api.has("helper")
  var b = c.fut(["test"], main)
  expect b.code == 0 && !b.out.has("API")
  writeFile(d + "/lib.fut", c.replaced(LIB, "fn helper()", "fn helper(y)"))  // private: not part of the interface
  expect c.fut(["test"], main).code == 0
  writeFile(d + "/lib.fut", c.replaced(LIB, "pub fn sq(x) \{ return x * x }", "pub fn sq(x, y) \{ return x * y }"))
  writeFile(main, "import \"lib.fut\"\ntest \"sq\" \{ expect sq(3, 3) == 9 }\n")
  var e = c.fut(["test"], main)
  expect e.code == 1 && e.out.has("its public interface changed") && e.out.has("  - fn sq(x)\n  + fn sq(x, y)\n")
  var rec = {}
  for r in c.jsonLines(c.fut(["test", "--json"], main).out) { if r.type == "api" { rec = r } }
  expect rec.status == "changed" && rec.removed == ["fn sq(x)"] && rec.added == ["fn sq(x, y)"]
  var k = c.fut(["api", "--check"], main)
  expect k.code == 1 && k.out.has("- fn sq(x)")
  writeFile(d + "/lib.fut", c.replaced(LIB, "pub fn sq(x)", "pub fn sq(x: num): num"))  // a type is part of it
  writeFile(main, "import \"lib.fut\"\ntest \"sq\" \{ expect sq(3) == 9 }\n")
  var t = c.fut(["test"], main)
  expect t.code == 1 && t.out.has("  - fn sq(x)\n  + fn sq(x: num): num\n")
  c.fut(["api"], main)  // so are effects: io added to a pub function changes it
  writeFile(d + "/lib.fut", c.replaced(LIB, "pub fn sq(x)", "pub fn sq(x: num): num ! io"))
  var fx = c.fut(["test"], main)
  expect fx.code == 1 && fx.out.has("  - fn sq(x: num): num\n  + fn sq(x: num): num ! io\n")
  var enum = LIB + "pub enum Op \{\n  Add(x: num)\n  Neg\n}\n"  // an enum lists its variants; a new one is a change
  writeFile(d + "/lib.fut", enum)
  c.fut(["api"], main)
  expect (readFile(d + "/lib.api") ?? "").has("pub enum Op \{\n  Add(x: num)\n  Neg\n}")
  writeFile(d + "/lib.fut", c.replaced(enum, "  Neg\n", "  Neg\n  Mul(x, y)\n"))
  var en = c.fut(["test"], main)
  expect en.code == 1 && en.out.has("  + Op variant Mul(x, y)\n")
  c.removeTree(d)
}

fn pkgTree(name: str): str {
  var d = c.scratch(name)
  c.copyTree(c.program("pkg"), d)
  return d
}

test "packages: imports by name, the root file's surface, what a dependency can't see, boundaries and cycles" {
  var d = pkgTree("pkg")
  var r = c.fut([], d + "/app/main.fut")
  expect c.lines(r.out) == ["5", "12", "1"]
  var util = readFile(d + "/geom/util.fut")
  var pkg = readFile(d + "/geom/fut.pkg")
  var vec = readFile(d + "/geom/vec.fut")
  fn err(src: str, setup: map): str {
    c.writeTree(d, setup)
    writeFile(d + "/app/e.fut", src)
    return c.fut([], d + "/app/e.fut").err
  }
  var cases = [[err("import \"geom\"\nprint(geom.sq(2))\n", {}), "is pub inside package geom but not part of its interface: only what geom.fut makes pub (or re-exports with pub import) is [not-in-interface]"],
               [err("import \"geom\"\nprint(geom.hidden())\n", {}), "package geom has no 'hidden' in its interface"],
               [err("import \"../geom/util.fut\"\n", {}), "is in package geom: import it by name"],
               [err("import \"nope\"\n", {}), "package app does not list 'nope'"],
               [err("import \"geom\"\nvar secret = 1\nprint(geom.area(1))\n", {"geom/util.fut": util + "pub fn peek() \{ return secret }\n"}), "not the program's"],
               [err("import \"geom\"\n", {"geom/util.fut": util, "geom/fut.pkg": pkg + "dep app ../app\n", "geom/vec.fut": "import \"app\"\n" + vec}),
                "packages can't depend on each other in a cycle: app -> geom -> app"]]
  c.writeTree(d, {"geom/fut.pkg": pkg, "geom/vec.fut": vec})
  writeFile(d + "/loose.fut", "import \"geom\"\n")
  cases.push([c.fut([], d + "/loose.fut").err, "is in no package"])
  var bad = []
  for k in cases { if !k[0].has(k[1]) { bad.push(k) } }
  expect bad == []
  c.removeTree(d)
}

test "packages: one .api each; a breaking change needs a version bump, a contract's too; an optional parameter added is compatible" {
  var d = pkgTree("pkgapi")
  var main = d + "/app/main.fut"
  var a = c.fut(["api"], main)
  var api = readFile(d + "/geom/geom.api") ?? ""
  expect a.code == 0 && api.has("package geom 0.3.0") && api.has("pub fn unit()") && api.has("pub class Vec \{")
  expect !api.has("sq") && !api.has("hidden") && readFile(d + "/app/main.api") == nil
  expect c.fut(["test"], main).code == 0
  writeFile(d + "/geom/vec.fut", c.replaced(readFile(d + "/geom/vec.fut"), "pub fn unit", "fn unit"))
  writeFile(main, c.replaced(readFile(main), "print(geom.unit().x)\n", ""))
  var b = c.fut(["test"], main)
  var held = c.fut(["api"], main)
  expect b.code == 1 && b.out.has("set 'version 0.4.0'") && held.code == 1 && held.out.has("not writing")
  writeFile(d + "/geom/fut.pkg", c.replaced(readFile(d + "/geom/fut.pkg"), "0.3.0", "0.4.0"))
  expect c.fut(["api"], main).code == 0 && (readFile(d + "/geom/geom.api") ?? "").has("package geom 0.4.0")
  // contracts are part of the interface: an ensures added is compatible, a requires breaking
  var geom = readFile(d + "/geom/geom.fut")
  writeFile(d + "/geom/geom.fut", c.replaced(geom, "pub fn area(r) \{", "pub fn area(r)\n  ensures result >= 0\n\{"))
  var ens = c.fut(["api"], main)
  expect ens.code == 0 && ens.out.has("+ area() ensures result >= 0") && (readFile(d + "/geom/geom.api") ?? "").has("pub fn area(r)\n  ensures result >= 0\n")
  writeFile(d + "/geom/geom.fut", c.replaced(geom, "pub fn area(r) \{", "pub fn area(r)\n  requires r >= 0\n  ensures result >= 0\n\{"))
  var req = c.fut(["test"], main)
  expect req.code == 1 && req.out.has("strengthened a contract") && req.out.has("set 'version 0.5.0'") && req.out.has("  + area() requires r >= 0")
  writeFile(d + "/geom/geom.fut", c.replaced(geom, "pub fn area(r) \{", "pub fn area(r, scale?)\n  ensures result >= 0\n\{"))
  expect c.fut(["api"], main).code == 0 && (readFile(d + "/geom/geom.api") ?? "").has("pub fn area(r, scale?)")
  c.removeTree(d)
}
