// serve_test.fut's server: echoes each request as JSON (status 201, x-method its method), with a few paths of its
// own; writes its port to stderr, and at /stop closes and prints what it saw
var port = httpListen({port: 0, host: "127.0.0.1"})
printErr(port)
var notes = []
while true {
  var r = httpAccept(port)
  if r == nil { break }
  if r.path == "/stop" {
    httpRespond(r.id, "stopping")
    httpClose(port)
    httpClose(port)  // (again: nothing)
  } else if r.path == "/parts" {
    notes.push(httpRespondPart(r.id, {status: 202, headers: {"content-type": "text/event-stream"}, body: "a"}))
    httpRespondPart(r.id, "")
    httpRespondPart(r.id, "b")
    httpRespond(r.id, "c")
  } else if r.path == "/twice" {
    httpRespond(r.id, "once")
    try { httpRespond(r.id, "again") } catch e { notes.push(e) }
  } else if r.path == "/again" {
    try { httpListen(port) } catch e { notes.push(e) }
    httpRespond(r.id, {status: 204})
  } else {
    httpRespond(r.id, {status: 201, headers: {"x-method": r.method}, body: json(r)})
  }
}
notes.push(httpAccept(port))
for n in notes { print(n) }
