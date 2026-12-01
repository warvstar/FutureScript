// background_test.fut's server: each request answered with its path, /slow 1.5 s later (the others meanwhile).
// Writes its port, then a port nothing listens on, to stderr; ends at /stop.
var port = httpListen(0)
var dead = httpListen(0)
httpClose(dead)
printErr("{port} {dead}")
var slow = []  // [{id, at}], in the order they're due
var next = spawn httpAccept(port)
while true {
  var wait = len(slow) > 0 ? slow[0].at - clock() : nil
  if wait == nil || wait > 0 {
    if waitAny([next], wait) != nil {
      var r = next.join()
      if r.path == "/stop" {
        httpRespond(r.id, "stopping")
        break
      }
      if r.path == "/slow" { slow.push({id: r.id, at: clock() + 1.5}) } else { httpRespond(r.id, r.path) }
      next = spawn httpAccept(port)
    }
  }
  while len(slow) > 0 && slow[0].at <= clock() {
    httpRespond(slow[0].id, "/slow")  // (false if the client gave up: cancelled)
    slow = slow.slice(1, len(slow))
  }
}
httpClose(port)
