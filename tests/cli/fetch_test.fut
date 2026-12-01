// fetch's idleTimeout, natively and in wasm (with Node's fetch): a server that takes the request and then sends
// nothing fails in about idleTimeout, long before timeout; one that keeps sending (a byte every 0.3 s) runs past it
import "cli.fut" as cli

test "fetch idleTimeout: a silent server fails fast, a trickling one doesn't; a bad idleTimeout is an error" {
  var pid = startProcess([futPath(), cli.program("trickle.fut")])
  var err = ""
  while !err.has("\n") { err += (readOutput(pid) ?? {err: "?\n"}).err }
  var ports = err.split("\n")[0].split(" ")
  var want = "[0, \"idle timeout: no data for 1 s (idleTimeout)\", true, true]\n[200, \"hello\"]\n"
  var native = cli.fut([cli.program("idle.fut")] + ports)
  expect native.out == want
  var wasm = cli.ROOT + "/build/fut.wasm"
  if readFile(wasm) != nil && exec(["which", "node"]).code == 0 {  // (the wasm build, when there is one)
    var e = environment()
    e.FUT_WASM = wasm
    var w = exec({cmd: ["node", cli.ROOT + "/web/run.mjs", cli.program("idle.fut")] + ports, env: e, timeout: 60})
    expect w.out == want
  }
  killProcess(pid, "SIGTERM")
  waitProcess(pid)
  var bad = run({source: "fetch(\{url: \"http://127.0.0.1:9/\", idleTimeout: 0})\n"})
  expect bad.code != 0 && bad.err.has("idleTimeout must be a positive number")
}
