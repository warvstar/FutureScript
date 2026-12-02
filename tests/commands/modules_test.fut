// Foreign modules in a package (programs/mods/app/fut.pkg). In wasm: a JavaScript module and a wasm module, from the
// main isolate and from spawned ones, and a module declared main. Natively: a C library, and a JavaScript module's stub.
import "commands.fut" as c

var APP = c.program("mods/app/")

test "foreign modules: js, wasm, c" {
  if !c.WASM {
    var cr = c.fut([], APP + "c.fut")
    expect cr.out == "3\n"
    var j = c.fut([], APP + "j.fut")
    expect j.code != 0 && j.out == "compiled\n"
    expect j.err.has("util.info() is JavaScript (package app's util.js), which only the wasm build loads") && j.err.has("add a C version")
    return
  }
  var r = c.fut([], APP + "main.fut")
  expect c.lines(r.out) == ["\{keys: [\"n\", \"s\"], n: 42, list: [1, [2]], ok: true, none: nil}", "[10, 20]", "[true, nil]",
    "boom(): kaboom", "2", "<js value>", "5", "8000000000"]
  var i = c.fut([], APP + "iso.fut")
  var want = []
  for k in 0..4 { want.push("[{2 * k}, [{k + 1}], {k}, 2, \"here\", {k + 1}]") }
  expect c.lines(i.out) == want
  var bad = c.fut([], c.program("mods/bad/bad.fut"))
  expect bad.err.has("js <name> <file> [main]")
}
