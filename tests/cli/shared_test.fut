// fut test --shard i/n runs every nth test, so n machines split a file's tests between them; fut test --cache dir|url
// shares passes between checkouts: another clone, in another place, with the same fut and the same code, has them
// cached, and an edit there reruns only what it affects, as --changed does with its own. (A URL is the same object
// by GET and PUT: tests/cli has no server, so this uses a directory.)
import "cli.fut" as cli
import "std/lists" as lists

fn summary(out: str): str {  // its first line without the time: "1 run, 5 cached (5 shared), 0 failed"
  var ls = cli.lines(out)
  if len(ls) == 0 { return "" }
  var parts = ls[0].split(" (")
  return parts.slice(0, len(parts) - 1).join(" (")
}

test "fut test --cache: passes recorded in one checkout are cached passes in another" {
  var d = cli.scratch("shared")
  var cache = d + "/cache"
  for c in ["a", "b"] {
    makeDir(d + "/" + c)
    writeFile(d + "/" + c + "/.git", "gitdir: elsewhere")  // (each is a project root)
    writeFile(d + "/" + c + "/main.fut", readFile(cli.program("changed.fut")))
  }
  var a = cli.fut(["test", "--cache", cache, d + "/a/main.fut"])
  expect a.code == 0 && summary(a.out.split("\n")[6]) == "6 tests: 6 passed"
  expect summary(cli.fut(["test", "--changed", "--cache", cache, d + "/b/main.fut"]).out) == "1 run, 5 cached (5 shared), 0 failed"
  expect summary(cli.fut(["test", "--changed", "--cache", cache, d + "/b/main.fut"]).out) == "1 run, 5 cached, 0 failed"  // (kept)
  var b = d + "/b/main.fut"
  writeFile(b, cli.replaced(readFile(b), "return a * b", "return a * b + 1"))
  var j = cli.jsonLines(cli.fut(["test", "--changed", "--json", "--cache", cache, b]).out)
  var s = j[len(j) - 1]
  expect j[0].name == "mul" && s.run == 2 && s.cached == 4 && s.shared == 0 && s.failed == 1
  // Without --cache, or with FUT_TEST_CACHE=none, nothing is shared.
  makeDir(d + "/c")
  writeFile(d + "/c/.git", "gitdir: elsewhere")
  writeFile(d + "/c/main.fut", readFile(cli.program("changed.fut")))
  expect summary(cli.fut(["test", "--changed", d + "/c/main.fut"], {env: {FUT_TEST_CACHE: "none"}}).out) == "6 run, 0 cached, 0 failed"
  cli.removeTree(d)
}

test "fut test --shard i/n: every test in exactly one shard" {
  var names = []
  for i in 1..4 {
    var j = cli.jsonLines(cli.fut(["test", "--json", "--shard", "{i}/3", cli.program("changed.fut")]).out)
    for r in j { if r.type == "test" { names.push(r.name) } }
    expect j[len(j) - 1].passed == 2
  }
  expect lists.sort(names) == ["add", "area", "clock", "mul", "name", "scale"]
  var bad = cli.fut(["test", "--shard", "4/3", cli.program("changed.fut")])
  expect bad.code == 2 && bad.err.has("--shard takes i/n")
}
