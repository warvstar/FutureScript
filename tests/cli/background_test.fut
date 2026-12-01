// spawn of a host builtin (docs/isolates.md, background calls), natively: a fast request comes back while a slow one
// runs; waitAny takes the first done, returns nil at 0 or after its limit; cancel ends a request, a sleep and a
// process at once, and join then raises [cancelled]; a failure is a result, as fetch's; a cancelled isolate stops and
// isn't reported; seeded, the calls are made at spawn; bad arguments raise. (In wasm the host makes each call at spawn.)
import "cli.fut" as cli

// server.fut, started: {pid, port, dead}
fn startServer(): map {
  var pid = startProcess([futPath(), cli.program("server.fut")])
  var err = ""
  while !err.has("\n") {
    var o = readOutput(pid)
    if o == nil { break }
    err += o.err
  }
  var ports = err.split("\n")[0].split(" ")
  return {pid: pid, port: ports[0], dead: ports[1] ?? "1"}
}

test "spawn fetch, exec, execAll, sleep and an isolate: waitAny, cancel, a failure as a result, a handler" {
  var s = startServer()
  var r = cli.fut([cli.program("background.fut"), s.port, s.dead])
  fetch("http://127.0.0.1:{s.port}/stop")
  var end = waitProcess(s.pid)
  expect cli.lines(r.out) == ["[true, \"/fast\", true]", "[nil, nil]", "[true, true]", "join(): the task was cancelled (t.cancel())",
                              "true", "[0, true]", "[\"a\\n\", \"b\\n\"]", "nil", "join(): the task was cancelled (t.cancel())", "handled x"]
  expect r.code == 0 && end.code == 0
}

test "seeded, background calls are made at spawn" {
  var r = cli.fut(["--seed", "2", cli.program("background_seeded.fut")])
  expect cli.lines(r.out) == ["[true, true, true]", "nil"] && r.code == 0
}

test "spawn's bad arguments raise" {
  var d = cli.scratch("background")
  var bad = {empty: ["waitAny([], 1)", "expects at least one task"], neg: ["waitAny([spawn sleep(0)], -1)", "how many seconds to wait at most"],
             notask: ["waitAny([1], 0)", "a list of tasks, and one is"], print: ["spawn print(1)", "can't run in the background"],
             arg: ["spawn fetch(1)", "fetch"], accept: ["spawn httpAccept(1)", "nothing listens on port 1"]}
  var got = []
  for k in bad {
    writeFile("{d}/{k}.fut", bad[k][0] + "\n")
    var r = cli.fut(["{d}/{k}.fut"])
    if r.code == 0 || !r.err.has(bad[k][1]) { got.push("{k}: {r.code} {r.err}") }
  }
  expect got == []
  cli.removeTree(d)
}
