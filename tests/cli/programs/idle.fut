// fetch_test.fut's client: args() the stalled and the trickling server's ports
var t = clock()
var rs = fetchAll([{url: "http://127.0.0.1:{args()[0]}/", timeout: 30, idleTimeout: 1}, {url: "http://127.0.0.1:{args()[1]}/", timeout: 30, idleTimeout: 0.8}])
var dt = clock() - t
print([rs[0].status, rs[0].error, dt >= 0.9, dt < 4])
print([rs[1].status, rs[1].body])
