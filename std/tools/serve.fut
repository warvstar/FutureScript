// fut serve [port]: fut in the browser (fut runs this: fut std/tools/serve.fut [port]). Then open
// http://localhost:8000/?file=examples/paddle.fut. Files are served from the repository root (fut reads them with
// synchronous requests); /events streams the paths of changed files (server-sent events) so the page hot-reloads
// them (fut files, fut.pkg manifests, js and wasm modules). Port 0: one free (the first line says which).

fn dirOf(p: str): str {
  var i = len(p) - 1
  while i > 0 && p[i] != "/" { i -= 1 }
  return p.slice(0, i)
}

fn endsWith(s: str, end: str): bool { return len(s) >= len(end) && s.slice(len(s) - len(end), len(s)) == end }

var ROOT = dirOf(dirOf(dirOf(programPath())))  // (std/tools/serve.fut)
var TYPES = {".html": "text/html", ".js": "text/javascript", ".mjs": "text/javascript", ".wasm": "application/wasm",
             ".css": "text/css", ".json": "application/json", ".svg": "image/svg+xml", ".png": "image/png"}
// Cross-origin isolated: the page may share memory (SharedArrayBuffer), so it runs fut-mt.wasm, a worker each thread
var ISOLATED = {"cross-origin-opener-policy": "same-origin", "cross-origin-embedder-policy": "require-corp"}

fn contentType(file: str): str {
  for ext in TYPES { if endsWith(file, ext) { return TYPES[ext] } }
  return "text/plain; charset=utf-8"
}

// a program's files, its packages' manifests and modules: what a page reloads
fn reloads(rel: str): bool {
  return endsWith(rel, ".fut") || endsWith(rel, ".js") || endsWith(rel, ".wasm") || rel == "fut.pkg" || endsWith(rel, "/fut.pkg")
}

var clients = []  // the requests of /events, answered a part at a time

fn serve(r: map) {
  if r.path == "/events" {
    httpRespondPart(r.id, {headers: {"content-type": "text/event-stream", "cache-control": "no-store"}, body: ": hi\n\n"})
    clients.push(r.id)
    return
  }
  var p = r.path == "/" ? "/web/index.html" : r.path
  if p.slice(0, 1) != "/" || ("/" + p + "/").has("/../") || p.has("\0") {
    httpRespond(r.id, {status: 403})
    return
  }
  var file = ROOT + p
  var info = fileInfo(file)
  if info == nil || info.kind != "file" {
    httpRespond(r.id, {status: 404})
    return
  }
  // The browser may keep a file but asks each time whether it changed (an edit shows at once): a copy it has is
  // answered 304, so a page loaded again doesn't download fut.wasm again (on a slow link, most of its start)
  var tag = "\"{info.size}-{info.modified}\""
  var head = {"content-type": contentType(file), "cache-control": "no-cache", etag: tag}
  for k in ISOLATED { head[k] = ISOLATED[k] }
  if r.headers["if-none-match"] == tag {
    httpRespond(r.id, {status: 304, headers: head})
    return
  }
  var body = readFile(file)
  httpRespond(r.id, body == nil ? {status: 404} : {headers: head, body: body})
}

fn changed(paths: list) {
  var text = ""
  for f in paths {
    if f.slice(0, len(ROOT) + 1) == ROOT + "/" && reloads(f.slice(len(ROOT) + 1, len(f))) { text += "data: {f.slice(len(ROOT), len(f))}\n\n" }
  }
  if text == "" { return }
  var still = []
  for id in clients { if httpRespondPart(id, text) { still.push(id) } }  // (false: the page has gone)
  clients = still
}

fn main() {
  var port = httpListen({port: parseNum(args()[0] ?? "8000") ?? 8000, host: "127.0.0.1"})
  var watch = watchFiles(ROOT)
  printErr("fut: http://localhost:{port}/?file=examples/paddle.fut")
  var request = spawn httpAccept(port)
  var change = spawn fileChanges(watch)
  while true {
    var done = waitAny([request, change], nil)
    if done == request {
      serve(request.join())
      request = spawn httpAccept(port)
    } else {
      changed(change.join() ?? [])
      change = spawn fileChanges(watch)
    }
  }
}
