// fetch_test.fut's servers: one that takes requests and never answers, and one that answers "hello" a byte every
// 0.3 s. Writes their ports to stderr.
var stalled = httpListen(0)
var trickle = httpListen(0)
printErr("{stalled} {trickle}")
while true {
  var r = httpAccept(trickle)
  if r == nil { break }
  httpRespondPart(r.id, {headers: {"content-length": "5"}, body: ""})
  for ch in ["h", "e", "l", "l", "o"] {
    sleep(0.3)
    httpRespondPart(r.id, ch)
  }
  httpRespond(r.id, "")
}
