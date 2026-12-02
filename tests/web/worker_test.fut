// Cloudflare Workers (web/worker.mjs): a serve bundle and libraries boot from a patch, with no sources, and answer
// requests; test bundles (in shards, with run() children, std imports and std/ui's JavaScript module) boot each file
// and child from a patch, with no sources, and pass; all under Node with code generation off, as in a Worker. A module
// the patch installs that the bundle lacks fails loudly. With wrangler on PATH, the serve bundle also answers a request
// in workerd (wrangler dev).
import "web.fut" as w

var WORKER = w.ROOT + "/web/worker.mjs"

fn sourcesIn(dir: str): list {
  var out = []
  for f in w.files(dir) { if w.endsWith(f, ".fut") || w.endsWith(f, ".txt") { out.push(f) } }
  return out
}

test "worker: a serve bundle boots from a patch and answers; a module it lacks is a clear 500" {
  var d = w.scratch("worker-serve")
  var b = w.node([WORKER, "build", w.ROOT + "/examples/worker/hello.fut", d])
  expect w.failed(b) == ""
  var r1 = w.node([WORKER, "run", d, "/"])
  expect r1.out == "200 application/json\n\{\"hello\":\"from fut\",\"hits\":1}\n"
  var r2 = w.node([WORKER, "run", d, "/echo", "--method", "POST", "--body", "hi"])
  expect r2.out.has("\"method\":\"POST\"") && r2.out.has("\"body\":\"hi\"")
  expect sourcesIn(d) == [] && fileInfo(d + "/patch.bin") != nil
  // a patch whose module isn't in the bundle
  var bundle = parseJson(readFile(d + "/bundle.json"))
  var gone = bundle.modules.pop()
  writeFile(d + "/bundle.json", json(bundle))
  var bad = w.node([WORKER, "run", d, "/"])
  expect w.startsWith(bad.out, "500") && bad.out.has("module {gone} is not in the bundle")
  if exec(["which", "wrangler"]).code != 0 { return }
  bundle.modules.push(gone)
  writeFile(d + "/bundle.json", json(bundle))
  var port = httpListen(0)  // a free port
  httpClose(port)
  var pid = startProcess({cmd: ["wrangler", "dev", "--port", "{port}"], cwd: d})
  var body = nil
  for i in 0..120 {
    var r = fetch({url: "http://127.0.0.1:{port}/", timeout: 5})
    if r.status == 200 { body = r.body break }
    sleep(0.5)
  }
  killProcess(pid, "SIGTERM")
  waitProcess(pid)
  expect body == "\{\"hello\":\"from fut\",\"hits\":1}"
}

test "worker: test bundles in shards boot each file from a patch and pass" {
  var d = w.scratch("worker-tests")
  var specs = []
  for f in ["bits.fut", "try.fut", "err_arity.fut", "imports.fut", "isolates.fut", "keep.fut", "syntax2.fut"] {
    specs.push(w.ROOT + "/tests/specs/" + f)
  }
  var t = w.node([WORKER, "build", "--tests", "--shards", "2", "--root", w.ROOT + "/tests", d] + specs)
  expect w.failed(t) == ""
  expect len(parseJson(readFile(d + "/manifest.json")).shards) == 2
  var r = w.node([WORKER, "test", d, "--json"])
  expect w.failed(r) == ""
  var outs = r.out.trim().split("\n")
  var last = parseJson(outs[len(outs) - 1])
  expect (last.failed ?? 0) == 0 && (last.errors ?? 0) == 0 && last.passed >= 44
  // no sources; patches; and keep.fut's std/ui externs brought std/ui's JavaScript module
  var all = w.files(d)
  expect sourcesIn(d) == []
  var patches = 0
  var dom = 0
  for f in all {
    if w.startsWith(f, "shard-") && f.has("/p/") && w.endsWith(f, ".bin") { patches += 1 }
    if w.startsWith(f, "shard-") && w.endsWith(f, "/std/ui/dom.js") { dom += 1 }
  }
  expect patches > 0 && dom > 0
}

test "worker: libraries (--library, --durable) boot from a patch, with no sources" {
  var r = w.node(["--test", w.ROOT + "/tests/worker-program.mjs"])
  expect w.failed(r) == ""
}
