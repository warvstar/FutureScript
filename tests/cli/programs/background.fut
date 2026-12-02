// spawn of host builtins (background_test.fut): run with server.fut's port and a port nothing listens on
var S = "http://127.0.0.1:{args()[0]}"
var t = clock()
var slow = spawn fetch({url: S + "/slow", timeout: 10})
var fast = spawn fetch(S + "/fast")
var a = waitAny([slow, fast], 5)
print([a == fast, fast.join().body, clock() - t < 1])
print([waitAny([slow], 0), waitAny([slow], 0.05)])
slow.cancel()
print([slow.done(), waitAny([slow, fast], nil) == slow])
try { slow.join() } catch e { print(e) }
var z = spawn sleep(30)
var p = spawn exec(["sleep", "30"])
z.cancel()
p.cancel()
print(clock() - t < 1)
var gone = spawn fetch({url: "http://127.0.0.1:{args()[1]}/", timeout: 5})
var r = gone.join()
print([r.status, r.error != nil])
var all = spawn execAll([["echo", "a"], ["echo", "b"]])
var rs = all.join()
print([rs[0].out, rs[1].out])
var w = spawn fn() { var c = channel(0) c.recv() }()
print(waitAny([w], 0.05))
w.cancel()
try { w.join() } catch e { print(e) }
handle { var h = spawn fetch("x") print(h.join()) } with fetch(q) { return "handled " + q }
