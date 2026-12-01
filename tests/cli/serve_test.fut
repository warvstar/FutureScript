// listen, accept, respond and respondPart (http_server.fut, answering fetch); watchFiles and fileChanges
import "cli.fut" as cli
import "std/strings" as strings
import "std/lists" as lists

test "a server: requests as maps, responses with a status and headers, in parts, refusals; closed, accept is nil" {
  var pid = startProcess([futPath(), cli.program("http_server.fut")])
  var err = ""
  while !err.has("\n") { err += (readOutput(pid) ?? {err: "?\n"}).err }
  var s = "http://127.0.0.1:" + err.split("\n")[0]
  var echo = fetch({url: s + "/a%20b?x=1+2&y=%26&z", method: "POST", headers: {"X-Thing": "one"}, body: "hello"})
  var r = parseJson(echo.body)
  expect echo.status == 201 && echo.headers["x-method"] == "POST" && echo.headers["content-type"] == "text/plain; charset=utf-8"
  expect r.method == "POST" && r.url == "/a%20b?x=1+2&y=%26&z" && r.path == "/a b" && r.query == {x: "1 2", y: "&", z: ""}
  expect r.headers["x-thing"] == "one" && r.body == "hello" && r.id > 0
  var head = fetch({url: s + "/h", method: "HEAD"})
  expect head.status == 201 && head.body == "" && head.headers["content-length"] != "0"
  var parts = fetch(s + "/parts")
  expect parts.status == 202 && parts.body == "abc" && parts.headers["transfer-encoding"] == "chunked"
  expect fetch(s + "/twice").body == "once"
  expect fetch(s + "/again").status == 204
  var all = fetchAll([s + "/1", s + "/2", s + "/3"])
  expect parseJson(all[2].body).path == "/3"
  expect fetch(s + "/stop").body == "stopping"
  var out = ""
  while true {
    var o = readOutput(pid)
    if o == nil { break }
    out += o.out
  }
  expect waitProcess(pid).code == 0
  var notes = cli.lines(out)
  expect len(notes) == 4 && notes[0] == "true" && notes[3] == "nil"
  expect notes[1].has("no request") && notes[1].has("answered already") && notes[2].has("already listens on port")
  expect fetch({url: s + "/", timeout: 2}).status == 0  // (closed)
}

test "a bad request is answered 400 and the connection closed" {
  var pid = startProcess([futPath(), cli.program("http_server.fut")])
  var err = ""
  while !err.has("\n") { err += (readOutput(pid) ?? {err: "?\n"}).err }
  var port = err.split("\n")[0]
  var bad = exec({cmd: ["nc", "127.0.0.1", port], input: "NONSENSE\r\n\r\n", timeout: 10})
  var big = exec({cmd: ["nc", "127.0.0.1", port], input: "GET / HTTP/1.1\r\nx: " + strings.repeat("y", 70000) + "\r\n\r\n", timeout: 10})
  fetch("http://127.0.0.1:{port}/stop")
  waitProcess(pid)
  expect bad.out.slice(0, 24) == "HTTP/1.1 400 Bad Request"
  expect big.out.slice(0, 12) == "HTTP/1.1 431"
}

test "watchFiles: fileChanges has the paths changed under the directory, given as it was asked for" {
  var d = cli.scratch("watch")
  makeDir(d + "/sub")
  var w = watchFiles(d)
  sleep(0.1)
  writeFile(d + "/sub/a.fut", "1")
  writeFile(d + "/b.txt", "2")
  var got = []
  var end = clock() + 10
  while clock() < end && !(lists.contains(got, d + "/sub/a.fut") && lists.contains(got, d + "/b.txt")) { got += fileChanges(w) }
  expect lists.contains(got, d + "/sub/a.fut") && lists.contains(got, d + "/b.txt")
  unwatchFiles(w)
  expect fileChanges(w) == nil
  cli.removeTree(d)
}

test "bad arguments" {
  var d = cli.scratch("serve_bad")
  var bad = {port: ["httpListen(70000)", "a whole number 0 to 65535"], opt: ["httpListen(\{prt: 1\})", "unknown option 'prt'"],
             accept: ["httpAccept(1)", "nothing listens on port 1"], respond: ["httpRespond(1, \"x\")", "no request 1 waits"],
             watch: ["watchFiles(\"/no/such/dir\")", "can't watch /no/such/dir"], fc: ["fileChanges(7)", "expects a watch"],
             status: ["var p = httpListen(0)\nhttpRespond(1, \{status: 1\})", "status must be a whole number 100 to 999"]}
  var got = []
  for k in bad {
    writeFile("{d}/{k}.fut", bad[k][0] + "\n")
    var r = cli.fut(["{d}/{k}.fut"])
    if r.code == 0 || !r.err.has(bad[k][1]) { got.push("{k}: {r.code} {r.err}") }
  }
  expect got == []
  cli.removeTree(d)
}

test "fut serve: the repository's files, cross-origin isolated, 304 for a copy the browser has; changes as events" {
  var pid = startProcess([futPath(), "serve", "0"])
  var err = ""
  while !err.has("\n") { err += (readOutput(pid) ?? {err: "?\n"}).err }
  var s = "http://127.0.0.1:" + err.split("localhost:")[1].split("/")[0]
  var page = fetch(s + "/")
  expect page.status == 200 && page.headers["content-type"] == "text/html" && page.body == readFile(cli.ROOT + "/web/index.html")
  expect page.headers["cross-origin-opener-policy"] == "same-origin" && page.headers["cross-origin-embedder-policy"] == "require-corp"
  var js = fetch(s + "/web/fut.js")
  expect js.headers["content-type"] == "text/javascript"
  expect fetch({url: s + "/web/fut.js", headers: {"if-none-match": js.headers.etag}}).status == 304
  expect fetch(s + "/no/such.fut").status == 404 && fetch(s + "/web").status == 404
  var up = exec(["curl", "-s", "--path-as-is", "-o", "/dev/null", "-w", "%\{http_code}", s + "/../etc/passwd"])
  expect up.out == "403"
  var events = startProcess(["curl", "-s", "-N", s + "/events"])
  var got = ""
  while !got.has(": hi") { got += (readOutput(events) ?? {out: ": hi"}).out }
  var f = "build/serve-test-{processId()}"
  writeFile(cli.ROOT + "/" + f + ".txt", "not one a page reloads")
  writeFile(cli.ROOT + "/" + f + ".fut", "print(1)")
  var end = clock() + 10
  while clock() < end && !got.has(f + ".fut") { got += (readOutput(events) ?? {out: f + ".fut"}).out }
  removeFile(cli.ROOT + "/" + f + ".txt")
  removeFile(cli.ROOT + "/" + f + ".fut")
  killProcess(events, "SIGTERM")
  killProcess(pid, "SIGTERM")
  waitProcess(events)
  waitProcess(pid)
  expect got.has("data: /" + f + ".fut\n\n") && !got.has(f + ".txt")
}
