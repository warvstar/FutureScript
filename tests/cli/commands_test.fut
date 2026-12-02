// fut's commands, natively: fut init, --record and --replay, fut test's parallel runs, fut bundle, --publish
import "cli.fut" as cli

fn starts(s: str, p: str): bool { return s.slice(0, len(p)) == p }

test "fut init: a package that runs and passes its test; a name from the directory; nothing overwritten" {
  var d = cli.scratch("init")
  var a = cli.fut(["init", "my-app"], {cwd: d})
  var p = d + "/my-app"
  var r = cli.fut(["my_app.fut"], {cwd: p})
  var t = cli.fut(["test", "my_app.fut"], {cwd: p})
  var again = cli.fut(["init", "my-app"], {cwd: d})
  makeDir(d + "/old")
  writeFile(d + "/old/.gitignore", "node_modules")
  var b = cli.fut(["init"], {cwd: d + "/old"})
  expect a.code == 0 && starts(readFile(p + "/fut.pkg") ?? "", "name my_app\n") && cli.exists(p + "/my_app.api")
  expect r.out == "hello, world\n" && t.code == 0 && t.out.has("1 passed")
  expect again.code == 1 && again.err.has("already exists")
  expect b.code == 0 && readFile(d + "/old/.gitignore") == "node_modules\n.fut-cache/\n" && cli.exists(d + "/old/old.fut")
  cli.removeTree(d)
}

test "fut --record and --replay: the replay answers clock, random and the rest from the log; a changed program differs" {
  var d = cli.scratch("replay")
  var src = d + "/r.fut"
  var log = d + "/r.log"
  writeFile(src, readFile(cli.program("replay.fut")))
  var rec = cli.fut(["--record", log, src])
  var t = clock()
  var rep = cli.fut(["--replay", log, src])
  var took = clock() - t  // (the program sleeps 0.3 s: a replay skips it)
  writeFile(src, readFile(cli.program("replay_changed.fut")))
  var bad = cli.fut(["--replay", log, src])
  expect rec.code == 0 && rep.code == 0 && rec.out != "" && rep.out == rec.out && rep.out.has("after 0.3s") && took < 0.3
  expect bad.err.has("[replay]") && bad.err.has("operation 6: it calls random(), the recording sleep()")
  expect (readFile(log) ?? "").has("\nenv !\n") && rep.out.has("must be a string")  // (env(3) raised, and raises again)
  cli.removeTree(d)
}

test "fut test's jobs: tests in their own processes, a crash and a hang each an error, output captured, effects once" {
  var d = cli.scratch("parallel")
  cli.copyTree(cli.program("parallel"), d)
  var result = cli.fut(["test", "--json", "--timeout", "1", "jobs.fut"], {cwd: d})
  var reports = cli.all(cli.jsonLines(result.out), "test")
  var got = []
  for t in reports { got.push(t.name + ":" + t.status) }
  expect result.code == 1
  expect got == ["slow:pass", "untouched:pass", "effect:pass", "crash:error", "hang:error", "after:pass", "pending:pending"]
  expect reports[2].output == "captured\n" && reports[3].message.has("crashed") && reports[4].message.has("timed out")
  expect readFile(d + "/marker") == "once\n"
  // a missing binding fails before any test runs, even if nothing calls it
  var binding = cli.fut(["test", "--json", "binding.fut"], {cwd: d})
  expect binding.code == 2 && binding.out.has("no C function")
  var multi = cli.fut(["test", "--json", "seed.fut", "seed.fut"], {cwd: d})
  expect multi.code == 0 && len(multi.out.split("\"status\":\"pass\"")) == 3
  cli.removeTree(d)
}

test "fut bundle: an app that runs from a patch on the libraries in it, the originals gone; another's patch refused" {
  var d = cli.scratch("bundle")
  cli.copyTree(cli.program("bundle"), d)
  var lib = d + "/lib"
  makeDir(lib)
  writeFile(d + "/app.fut", cli.replaced(readFile(d + "/app.fut.in"), "LIB", lib + "/libtwice.dylib"))
  expect exec(["clang", "-shared", "-o", lib + "/libtwice.dylib", d + "/twice.c"]).code == 0
  expect exec(["clang", "-shared", "-o", lib + "/libtwice_extra.dylib", d + "/extra.c"]).code == 0
  var b = cli.fut(["bundle", "-o", d + "/App.app", d + "/app.fut"])
  cli.removeTree(lib)
  removeFile(d + "/app.fut")
  var app = d + "/App.app/Contents/MacOS/app"
  var r = exec([app])
  expect b.code == 0 && r.code == 0 && r.out == "[2, 4, 6] 4 6\n"
  expect listDir(d + "/App.app/Contents/MacOS") == ["app", "libtwice.dylib", "libtwice_extra.dylib"]
  // a patch from other sources: its build's mark changed
  var patch = d + "/App.app/Contents/Resources/app.patch"
  var bytes = readFile(patch)
  var at = bytes.find("FUTN2 ")
  writeFile(patch, bytes.slice(0, at) + "FUTN2 0" + bytes.slice(at + 6, len(bytes)))
  var other = exec([app])
  expect at >= 0 && other.code == 1 && other.err.has("other sources")
  cli.removeTree(d)
}

// until f is there and has text (30 s at most)
fn waitFor(f: str, text: str, log: list): bool {
  var end = clock() + 30
  while clock() < end {
    var now = readFile(f)
    if now != nil && now.has(text) { return true }
    sleep(0.02)
  }
  log.push("no {json(text)} in {f}: {readFile(f) ?? "(none)"}")
  return false
}

// pairs: old, new, ... in one write, so the publisher can't compile between them (one patch)
fn edit(src: str, pairs: list) {
  sleep(0.05)  // (a change within the publisher's mtime check)
  var text = readFile(src)
  for i in 0..len(pairs) / 2 { text = cli.replaced(text, pairs[2 * i], pairs[2 * i + 1]) }
  writeFile(src, text)
}

fn sh(cmd: str): num { return startProcess(["/bin/sh", "-c", cmd]) }

test "fut --publish: a chain of patches fut-run follows: a function, reload(), a failed compile and reload, a restart, the end" {
  var d = cli.scratch("publish")
  var src = d + "/app.fut"
  var chain = d + "/chain"
  var out = d + "/out"
  var err = d + "/err"
  writeFile(src, readFile(cli.program("publish.fut")))
  var log = []
  var pubCmd = "exec '{futPath()}' --publish '{chain}' '{src}' > /dev/null 2> '{d}/pub'"
  var pub = sh(pubCmd)
  var client = nil
  var ok = waitFor(chain + "/0.patch", "", log)
  client = sh("exec '{cli.futRun()}' '{chain}' > '{out}' 2> '{err}'")
  ok = ok && waitFor(out, "a 0", log)
  edit(src, ["return \"a\"", "return \"b\""])
  ok = ok && waitFor(out, "\nb ", log)
  edit(src, ["fn step()", "var extra = 1000000\nfn reload() \{ count += extra \}\nfn step()", "return \"b\"", "return \"c\""])
  ok = ok && waitFor(out, "\nc 1", log)
  edit(src, ["fn step()", "fn broken( \{\nfn step()"])
  ok = ok && waitFor(d + "/pub", "a failed compile's state", log)
  edit(src, ["fn broken( \{\n", "", "count += extra", "count += 5000000 throw \"no\"", "return \"c\"", "return \"d\""])
  ok = ok && waitFor(err, "reload failed: its data is as it was", log) && waitFor(out, "\nd 1", log)
  killProcess(pub, "SIGTERM")
  waitProcess(pub)
  edit(src, ["return \"d\"", "return \"z\""])
  pub = sh(pubCmd)
  ok = ok && waitFor(err, "a new chain: starting again", log) && waitFor(out, "z 0", log)
  edit(src, ["return \"z\"", "return \"end\""])
  var ended = ok ? waitProcess(client) : nil
  killProcess(pub, "SIGKILL")
  if !ok { killProcess(client, "SIGKILL") }
  var words = []
  for w in cli.replaced(readFile(out) ?? "", "\n", " ").split(" ") { if w != "" { words.push(w) } }
  var d1 = -1
  for i in 0..len(words) - 1 { if words[i] == "d" { d1 = parseNum(words[i + 1]) ?? -1 } }
  expect log == []
  expect ok && ended?.code == 0
  expect d1 >= 1000000 && d1 < 5000000  // (the failed reload's data went back)
  cli.removeTree(d)
}
