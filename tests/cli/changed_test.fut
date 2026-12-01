// fut test --changed reruns only what an edit can affect: a function's callers, a base method's callers on a subclass
// that now overrides it, a var's readers; effectful tests always; a save with no code change, nothing. Each edit
// makes the tests it affects fail, so the failures listed are exactly the tests that ran again. (Native only: in
// wasm one process runs every test, so nothing is traced and --changed runs them all.)
import "cli.fut" as cli
import "std/lists" as lists

test "fut test --changed: what each edit affects, and only that, runs again" {
  var d = cli.scratch("changed")
  var main = d + "/main.fut"
  writeFile(main, readFile(cli.program("changed.fut")))
  fn step(old: str, new: str): str {
    if old != "" { writeFile(main, cli.replaced(readFile(main), old, new)) } else { writeFile(main, readFile(main)) }  // (a save)
    var ls = cli.lines(cli.fut(["test", "--changed", main]).out)
    var failed = []
    for l in ls {
      if l.slice(0, 5) == "FAIL " { failed.push(l.slice(5, len(l)).trim().split(" ")[0]) }  // FAIL    name (main.fut:n)
    }
    return (len(ls) > 0 ? ls[0].split(" (")[0] : "") + " " + json(lists.sort(failed))
  }
  var got = [step("", ""),                                                    // no cache yet: everything runs
             step("", ""),                                                    // a save with no change: only the clock test
             step("var unused = 1", "var unused = 1  // never read"),         // a comment, and a var nothing reads
             step("return a * b", "return a * b + 1"),                        // one function: only its test
             step("return a * b + 1", "return a * b"),
             step("self.s = s }", "self.s = s }\n  override fn area() \{ return self.s * self.s }"),  // an override
             step("var rate = 2", "var rate = 5"),                            // a var's initializer: its reader
             step("var rate = 5", "var rate = 2")]
  expect got == ["6 run, 0 cached, 0 failed []", "1 run, 5 cached, 0 failed []", "1 run, 5 cached, 0 failed []",
                 "2 run, 4 cached, 1 failed [\"mul\"]", "2 run, 4 cached, 0 failed []", "2 run, 4 cached, 1 failed [\"area\"]",
                 "3 run, 3 cached, 2 failed [\"area\",\"scale\"]", "3 run, 3 cached, 1 failed [\"area\"]"]
  var j = cli.jsonLines(cli.fut(["test", "--changed", "--json", main]).out)
  var s = j[len(j) - 1]
  expect len(j) == 2 && j[0].name == "area" && s.run == 2 && s.cached == 4 && s.failed == 1
  cli.removeTree(d)
}
