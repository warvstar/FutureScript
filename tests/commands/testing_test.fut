// fut test itself: --json's statuses and details, the text report, a filter, a compile error, tests written before
// the code (pending), todo() bodies, and a feature beside its tests of the same name
import "commands.fut" as c

test "fut test --json: each test's status, a failure's details, the output it captured" {
  var r = c.fut(["test", "--json"], c.ROOT + "/tests/fixtures/runner.fut")
  var recs = c.jsonLines(r.out)
  var tests = {}
  for t in recs { if t.type == "test" { tests[t.name] = t } }
  var want = {passes: "pass", fails: "fail", throws: "pass", "nothing thrown": "fail", pending: "pending", errors: "error",
              deep: "fail", "caught failure still fails": "fail", module: "pass"}
  var wrong = []
  for k in want { if tests[k]?.status != want[k] { wrong.push(k) } }
  expect wrong == [] && len(tests.keys()) == len(want.keys())
  expect r.code == 1 && !r.out.has("main does not run")
  var f = tests["fails"]
  expect f.output == "built\n" && f.expect.line == 15 && f.expect.left.expr == "c.total()" && f.expect.left.value == "6"
  expect tests["nothing thrown"].expect.reason == "nothing was thrown"
  expect c.startsWith(tests["pending"].reason, "undefined name 'discount'")
  expect tests["errors"].message == "number has no field 'b'"
  expect tests["deep"].expect.diff.at == ".items[0].qty" && tests["deep"].expect.diff.what == "3 vs 4"
  var s = recs[len(recs) - 1]
  expect s.type == "summary" && s.passed == 3 && s.failed == 4 && s.errors == 1 && s.pending == 1
}

test "fut test: tests first are pending, then pass; a filter; a compile error; todo() bodies; a feature and its tests" {
  var d = c.scratch("testing")
  var f = d + "/s.fut"
  var spec = "test \"doubles\" \{ expect double(2) == 4 }\ntest \"halves\" \{ expect half(4) == 2 }\n"
  writeFile(f, spec)
  var a = c.fut(["test"], f)
  expect a.code == 1 && a.out.has("2 tests: 0 passed, 2 pending") && len(("\n" + a.out).split("\npending ")) == 3
  writeFile(f, "fn double(n) \{ return n * 2 }\nfn half(n) \{ return n / 2 }\n" + spec)
  var b = c.fut(["test"], f)
  expect b.code == 0 && c.startsWith(b.out, "ok      doubles\nok      halves\n2 tests: 2 passed")
  expect c.startsWith(c.fut(["test", "--filter", "dou"], f).out, "ok      doubles\n1 test: 1 passed")
  writeFile(f, "test \"x\" \{ expect 1 == }\n")
  var e = c.fut(["test", "--json"], f)
  var err = c.jsonLines(e.out)[0] ?? {}
  expect e.code == 2 && err.type == "compile_error" && err.line == 1 && err.message == "unexpected '}'"
  // a function whose body is todo() is pending: its signature and contract are written, its code isn't yet
  writeFile(f, "class Box \{\n  fn open()\n    requires true\n  \{\n    todo()\n  }\n}\nfn triple(n)\n  ensures result == n * 3\n\{ todo() }\n" +
               "test \"t\" \{ expect throws \{ triple(1) } == \"triple() is not implemented yet\" }\n")
  var p = c.fut(["test"], f)
  expect p.code == 1 && c.startsWith(p.out, "ok      t\npending Box.open() (s.fut:2): Box.open() is not implemented yet\n" +
                                            "pending triple() (s.fut:8): triple() is not implemented yet\n")
  // a feature and its tests can have the same file name
  writeFile(d + "/tests/s.fut", "test \"nested\" \{ expect false }\n")
  writeFile(f, "import \"./tests/s.fut\" as specs\n")
  var nested = c.fut(["test"], f)
  expect nested.code == 1 && nested.out.has("(tests/s.fut:1)\n  tests/s.fut:1: expect false")
  c.removeTree(d)
}

test "args() is the command line after the program's file, flags too (a -- right after it dropped); listDir a directory's entries, sorted" {
  var d = c.scratch("args")
  writeFile(d + "/dir/sub/x", "")
  writeFile(d + "/dir/b.txt", "")
  writeFile(d + "/dir/a.fut", "")
  var f = d + "/main.fut"
  writeFile(f, "print(args())\nprint(listDir(\"{d}/dir\"))\nprint(listDir(\"{d}/none\"))\n")
  var a = c.fut([], f, ["x", "--y", "z w"])
  expect a.code == 0 && a.out == "[\"x\", \"--y\", \"z w\"]\n[\"a.fut\", \"b.txt\", \"sub\"]\nnil\n"
  expect c.startsWith(c.fut([], f, ["--", "-v"]).out, "[\"-v\"]\n") && c.startsWith(c.fut([], f).out, "[]\n")
  expect c.startsWith(c.fut([], f, ["--old", "-v", "--", "-w"]).out, "[\"--old\", \"-v\", \"--\", \"-w\"]\n")
  expect c.startsWith(c.fut([], f, ["--", "--", "x"]).out, "[\"--\", \"x\"]\n")
  c.removeTree(d)
}
