// fut -w: a running program's code and data change as its files do (tests/hot/hot.fut runs each, on the build
// FUT_HOT names). Each edit waits, where it can, for what the program writes once the edit has landed.
import "hot.fut" as h
import "std/lists" as lists

fn methods(v, tag) { return h.program("methods", {V: v, TAG: tag}) }

test "methods, errors, main restart: a patched method; a syntax error keeps the old code; editing main() restarts it" {
  var r = h.live([["a.fut", methods(1, "a")]],
                 [["a.fut", methods(2, "a"), "2a"], ["a.fut", methods("(", "a"), "error:"],
                  ["a.fut", methods(2, "b"), "2b"], ["a.fut", methods(3, "b"), "3b"]], {ready: "1a"})
  expect h.words(r.out) == ["1a", "2a", "2b", "3b"]
  expect r.err.has("restarting") && r.err.has("error: unexpected")
}

test "tests: a save reruns the tests it changed, or all of them if it changed code, each rolled back" {
  if h.SPLIT { return }  // (a split program's instance applies patches; the tests to rerun aren't in them yet)
  fn t(sq, nine, writes?) { return h.program("tested", {SQ: sq, NINE: nine, DIR: "/nonexistent", WRITES: writes ?? ""}) }
  // An edited test alone: it runs (and fails); code changed: all run, and "counts" passes again each time (its
  // n += 1 was rolled back); a test that writes a file is left to fut test.
  var r = h.live([["a.fut", t("x * x", 9)]],
                 [["a.fut", t("x * x", 10), "failed"], ["a.fut", t("x * x + 1", 9), "tests:"], ["a.fut", t("x * x", 9), "tests:"],
                  ["a.fut", t("x * x", 9, "test \"writes\" \{ note() }"), "tests:"]], {ready: "up", timeout: 0.5})
  expect r.err.has("[fut] FAIL    squares (a.fut:4)\n") && r.err.has("    sq(3) is 9\n")
  expect r.err.has("changed test \"squares\" (") && r.err.has("[fut] tests: 0 passed, 1 failed (")
  expect r.err.has("[fut] tests: 1 passed, 1 failed (") && r.err.has("[fut] tests: 2 passed (")
  expect r.err.has("changed test \"writes\"")
}

test "imports, no-op, hook, stale arity: an import's edit patches in, reload() runs after it; a stale call is an error" {
  var main = h.program("stale_main")
  var fixed = h.replaced(main, "f(1)", "f(1, 7)")
  // lib change -> patch + hook; no-op save; arity change alone fails to compile (m.fut still calls f(1)); fixing the
  // caller patches it, but spin()'s running frame is old code -> stale-call error; the next save reruns main() and
  // the new spin() prints 7.
  var r = h.live([["m.fut", main], ["lib.fut", "pub fn f(a) \{ return a }\n"]],
                 [["lib.fut", "pub fn f(a) \{ return a + 1 }\n", "hook"], ["m.fut", main, "no code changes"],
                  ["lib.fut", "pub fn f(a, b) \{ return b }\n", "expects 2 arguments"], ["m.fut", fixed, "stale call"],
                  ["m.fut", fixed + "\n", "7\n"]], {ready: "1", timeout: 1})
  var w = h.words(r.out)
  expect w.slice(0, 3) == ["1", "hook", "2"] && w[len(w) - 1] == "7"
  expect r.err.has("no code changes") && r.err.has("expects 2 arguments") && r.err.has("stale call to 'f'")
}

test "live REPL, var reset: lines typed run in the program; a var's edited declaration resets it; REPL fns outlive reloads" {
  // and after a runtime error the REPL can still inspect state
  var r = h.live([["g.fut", h.program("repl", {S: 5})]],
                 [["<stdin>", "p.hp\np.hp = 99\nfn twice(x) \{\n  return x * 2 }\n", "10"], ["<stdin>", "twice(speed)\n", "10"],
                  ["g.fut", h.program("repl", {S: 7}), "reset speed"], ["<stdin>", "twice(speed)\nhits > 0\n", "true"],
                  ["<wait>", "", "nil has no field"], ["<stdin>", "speed + 1\n", "8"]], {settle: 0.3, timeout: 1})
  expect h.words(r.out) == ["10", "10", "14", "true", "end", "99", "7", "8"]
  expect r.err.has("reset speed") && r.err.has("nil has no field")
}

test "code reclamation: many reloads of a running program don't grow its live code without bound" {
  var pad = []
  for i in 0..400 { pad.push("x = x + {i}") }
  var edits = []
  // (no until: close edits may come as one reload)
  for i in 1..25 { edits.push(["r.fut", h.program("reclaim", {N: i, PAD: pad.join(" ")})]) }
  var r = h.live([["r.fut", h.program("reclaim", {N: 0, PAD: pad.join(" ")})]], edits, {settle: 0.25, timeout: 1})
  var sizes = []
  var parts = r.err.split(" KB code")
  for k in 0..len(parts) - 1 {
    var p = parts[k]
    var i = len(p)
    while i > 0 && p.byte(i - 1) >= 48 && p.byte(i - 1) <= 57 { i -= 1 }
    sizes.push(parseNum(p.slice(i, len(p))))
  }
  var most = 0
  for s in sizes { if s > most { most = s } }
  expect len(sizes) >= 20 && most <= 2 * sizes[0] + 64
}

test "a failed reload rolls back its data and code; the next good one initializes the var the failed one added" {
  var head = "var hp = 10\nvar hist = []\n"
  var main = "fn main() \{ var last = 0\n  while true \{ var v = tick()\n    if v != last \{ print(\"v\{v} hp\{hp}\") last = v }\n" +
             "    if v == 3 \{ return }\n    sleep(0.01) } }\n"
  var bad = head + "fn fail() \{ hp = 0 hist.push(1) throw \"migration failed\" }\nvar boom = fail()\nfn tick() \{ return 2 }\n" + main
  var good = head + "var boom = 5\nfn tick() \{ return boom - 2 + len(hist) }\n" + main
  var r = h.live([["t.fut", head + "fn tick() \{ return 1 }\n" + main]],
                 [["t.fut", bad, "reload rolled back"], ["t.fut", good, "v3"]], {ready: "v1"})
  expect h.words(r.out) == ["v1", "hp10", "v3", "hp10"]
  expect r.err.has("migration failed") && r.err.has("reload rolled back")
}

test "a changed result type recompiles the callers compiled while it was declared : num" {
  var r = h.live([["r.fut", h.program("result_type", {SIG: ": num", BODY: "n / 2"})]],
                 [["r.fut", h.program("result_type", {SIG: ": str", BODY: "\"h\""}), "h1"]], {ready: "3"})
  expect h.words(r.out) == ["3", "h1"]
}

test "a function gains an optional parameter: callers, and the copy inlined into running optimized code, pass nil for it" {
  var r = h.live([["o.fut", h.program("optional", {P: "", BODY: "\"a\{x}\""})]],
                 [["o.fut", h.program("optional", {P: ", y?", BODY: "\"b\{x}\{y}\""}), "b1nil"]], {ready: "a1"})
  expect h.words(r.out) == ["a1", "b1nil"]
}

test "a function inlined into running optimized code changes: the next calls and the loop's next iteration see it" {
  var r = h.live([["inl.fut", h.program("inlined", {K: 1})]], [["inl.fut", h.program("inlined", {K: 7}), "21"]], {ready: "3"})
  expect h.words(r.out) == ["3", "21"]
  // and one reloaded while the loop is in a call (spin's, or sleep's): no iteration after it may run the old val()
  // inlined. ver() is called (it loops), so new from the next call on: a new ver() then an old val() is what's wrong.
  var r2 = h.live([["inl2.fut", h.program("inlined_call", {K: 1})]], [["inl2.fut", h.program("inlined_call", {K: 7}), "7"]], {ready: "1"})
  expect h.words(r2.out) == ["1", "7"]
}

test "a function in tier 2 changes: its new body starts nearly hot, back in tier 2 after 60 calls rather than 1000" {
  if h.SPLIT { return }  // (a split program's instance only applies patches: it has no tier 2)
  // (called through a list, so main's tier 2 doesn't inline it)
  var r = h.live([["w.fut", h.program("warm", {K: 1})]], [["w.fut", h.program("warm", {K: 7}), "done"]],
                 {ready: "tier 2: step", settle: 1.0, flags: ["-v"]})
  var after = r.err.split("patched step")
  expect h.words(r.out) == ["done"]
  expect len(after) == 2 && after[0].has("tier 2: step") && after[1].has("tier 2: step")
}

test "a method inlined into running optimized code (its receiver's class checked) changes: the loop sees it" {
  var r = h.live([["m.fut", h.program("inlined_method", {K: 1})]], [["m.fut", h.program("inlined_method", {K: 7}), "14"]], {ready: "2"})
  expect h.words(r.out) == ["2", "14"]
}

test "a class with optimized methods gains an invariant: the next outside call that breaks it raises" {
  var r = h.live([["acct.fut", h.program("invariant", {INV: ""})]],
                 [["acct.fut", h.program("invariant", {INV: "  invariant self.n >= 0\n"}), "caught"]], {ready: "ok"})
  var w = h.words(r.out)
  var only = true
  for x in w { if x != "ok" && x != "caught" { only = false } }
  expect len(w) > 0 && w[len(w) - 1] == "caught" && only
}

test "new collection fields on existing instances start as nil, and the reload says so" {
  var initial = h.program("collection")
  var updated = h.replaced(initial, "var ready", "var items = [] var ready") +
                "fn reload() \{ print(existing.items, State().items) existing.ready = true }\n"
  var r = h.live([["state.fut", initial]], [["state.fut", updated, "nil []"]])
  expect r.out.trim() == "nil []"
  expect r.err.has("State.items starts as [] on construction")
}

test "a var's type is checked at stores from the REPL too; changing it recompiles the functions that store" {
  var r = h.live([["v.fut", h.program("var_type", {SIG: ": num = 0"})]],
                 [["<stdin>", "level = \"x\"\nlevel\n", "0"], ["v.fut", h.program("var_type", {SIG: ": str = \"a\""}), "ok s"]])
  expect h.words(r.out) == ["0", "ok", "s"]
  expect r.err.has("var 'level' must be num, got a string [type]")  // (a literal: a compile error)
}

test "a changed effect declaration takes effect at the next call" {
  var r = h.live([["e.fut", h.program("effects", {SIG: " ! io"})]], [["e.fut", h.program("effects", {SIG: " ! io, clock"}), "ttrue"]],
                 {ready: "denied"})
  expect h.words(r.out) == ["denied", "ttrue"]
}

test "packages: a dependency's private addition recompiles only it; (wasm) an edited JS module replaces its functions" {
  var tag = h.WASM ? "extern tag fn tag(str): str" : "fn tag(s) \{ return s }"
  var files = [["hp/app/main.fut", h.program("packages", {TAG: tag})],
               ["hp/app/fut.pkg", "name app\ndep geom ../geom\n" + (h.WASM ? "js tag ./tag.js\n" : "")],
               ["hp/app/tag.js", "export const tag = (s) => s;\n"],
               ["hp/geom/fut.pkg", "name geom\n"], ["hp/geom/geom.fut", "pub fn area(r) \{ return r * 3 }\n"]]
  var edits = [["hp/geom/geom.fut", "pub fn area(r) \{ return r * 3 }\nfn extra() \{ return 1 }\n", "added"],
               ["hp/geom/geom.fut", "pub fn area(r) \{ return r * 4 }\nfn extra() \{ return 1 }\n", "4"]]
  if h.WASM {
    edits.push(["hp/app/tag.js", "export const tag = (s) => \{\n", "cannot load module"])
    edits.push(["hp/app/tag.js", "export const tag = (s) => s + '!';\n", "4!"])
  }
  var r = h.live(files, edits, {ready: "3", settle: 0.5, timeout: 8})
  var logs = []
  for l in h.lines(r.err) { if h.startsWith(l, "[fut] added") || h.startsWith(l, "[fut] patched") { logs.push(l) } }
  expect h.lines(r.out) == (h.WASM ? ["3", "4", "4!"] : ["3", "4"])
  expect len(logs) > 0 && logs[0].has("added geom/geom.extra") && !logs[0].has("main")
  expect !h.WASM || r.err.has("cannot load module")
}

test "isolates: each reloads in a transaction of its own, and all commit or all roll back" {
  // a part that fails in a worker only undoes the reload everywhere (main's reload() too), and the next one gives each
  // isolate its own new var and reload() run; main waits in recv() all along. (Not in fut.wasm: there isolates run on
  // one thread, and a reload waits until they have ended.)
  if h.WASM && !h.TARGET.has("fut-mt") { return }
  var report = "fn report(i, v) \{ return \"w\{i}:v\{v}\" }"
  var first = h.program("isolates", {PART: "fn tick() \{ return 1 }\n" + report})
  var bad = h.program("isolates", {PART: "fn fail() \{ if who != \"main\" \{ throw \"worker migration failed\" }  return 1 }\nvar boom = fail()\n" +
                                         "fn tick() \{ return 2 }\n" + report})
  var good = h.program("isolates", {PART: "var k = 7\nfn tick() \{ return 3 }\nfn report(i, v) \{ return \"w\{i}:v\{v}:k\{k}:r\{reloads}:\{who}\" }"})
  var r = h.live([["i.fut", first]], [["i.fut", bad, "reload rolled back"], ["i.fut", good, "main r1"]], {ready: "v1", settle: 0.6})
  var want = []
  for i in 0..3 { want.push("w{i}:v1") }
  for i in 0..3 { want.push("w{i}:v3:k7:r1:w{i}") }
  var ls = h.lines(r.out)
  var got = ls.slice(0, len(ls) - 1)
  for w in want { expect lists.contains(got, w) }
  expect len(got) == 6 && ls[len(ls) - 1] == "main r1"
  expect r.err.has("reload failed in isolate") && r.err.has("worker migration failed") && r.err.has("reload rolled back")
}

test "an enum's new variant: the reload fails while a match without else misses it, and patches in with its arm" {
  var r = h.live([["a.fut", h.program("enum", {EXTRA: "", ARM: "", OP: "Op.Inc"})]],
                 [["a.fut", h.program("enum", {EXTRA: " Twice", ARM: "", OP: "Op.Inc"}), "misses Twice"],
                  ["a.fut", h.program("enum", {EXTRA: " Twice", ARM: " Twice \{ return n * 2 }", OP: "Op.Twice"}), "10"]], {ready: "6"})
  expect h.words(r.out) == ["6", "10"]
  expect r.err.has("match on Op misses Twice")
}
