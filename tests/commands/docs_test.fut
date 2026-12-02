// docs/spec.md is executable: each ```fut block passes fut test (its top-level expects are assertions)
import "commands.fut" as c

test "docs/spec.md: every fut block passes" {
  var d = c.scratch("specdoc")
  var parts = readFile(c.ROOT + "/docs/spec.md").split("```fut\n")
  var bad = []
  for i in 1..len(parts) {
    var block = parts[i].split("```")[0]
    var f = "{d}/block{i}.fut"
    writeFile(f, block)
    var r = c.fut(["test"], f)
    if r.code != 0 { bad.push("block {i} ({block.split("\n")[0]}): {(r.out + r.err).trim()}") }
  }
  expect len(parts) > 6 && bad == []
  c.removeTree(d)
}

test "std: import \"std/x\" needs no dep line, in a package or not; std/x beside the program's own package x; std's contracts not property-tested in programs; an extern declared ! performs nothing" {
  var d = c.scratch("std")
  c.writeTree(d, {"loose.fut": "import \"std/strings\"\nimport \"std/math\" as m\nprint(strings.upper(\"ok\"))\nfn f(): num ! \{ return m.pow(2, 3) }\nprint(f())\n",
                  "app/fut.pkg": "name app\ndep strings ../strings\n",
                  "app/main.fut": "import \"strings\"\nimport \"std/strings\" as s\nprint(strings.mine() + s.upper(\"x\"))\n",
                  "strings/fut.pkg": "name strings\n",
                  "strings/strings.fut": "pub fn mine() \{ return \"mine\" }\n",
                  "t.fut": "import \"std/lists\"\ntest \"t\" \{ expect lists.sort([2, 1]) == [1, 2] }\n",
                  "bad.fut": "import \"std/nope\"\n",
                  "io.fut": "extern fn hypot(num, num): num\nfn f(): num ! \{ return hypot(3, 4) }\nprint(f())\n"})
  expect c.fut([], d + "/loose.fut").out == "OK\n8\n"
  expect c.fut([], d + "/app/main.fut").out == "mineX\n"
  var t = c.fut(["test"], d + "/t.fut")
  expect t.code == 0 && t.out.has("1 test: 1 passed")
  expect c.fut([], d + "/bad.fut").err.has("no standard library package 'std/nope'")
  expect c.fut([], d + "/io.fut").err.has("performs io")
  c.removeTree(d)
}
