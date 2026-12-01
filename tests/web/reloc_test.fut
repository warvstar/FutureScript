// Reloads compiled by a server (tools/wasm-reloc): a client that has no sources applies the server's patches and ends
// up as a client that compiled them, in state and output; and the server's code and state are the compiling client's,
// whatever its program did meanwhile.
import "web.fut" as w
import "std/lists" as lists

var TOOLS = w.ROOT + "/tools/wasm-reloc"

test "reloc: the cases, and a last step with more new bodies than a block of cells holds" {
  var cases = []
  for f in lists.sort(listDir(TOOLS + "/cases")) {
    if w.startsWith(f, "step") && w.endsWith(f, ".fut") { cases.push(TOOLS + "/cases/" + f) }
  }
  expect len(cases) >= 9
  // each compiles but step5, whose reload is a compile error (a name that becomes a builtin turns a case into one)
  for f in cases {
    var c = run({args: ["check"], file: f, timeout: 60})
    expect [f, c.code == 0] == [f, !w.endsWith(f, "step5.fut")]
  }
  // made after the client has run: more new bodies than a 4096-byte block of cells holds
  var many = readFile(cases[len(cases) - 1])
  for i in 0..4300 { many += "fn many{i}(x) \{ return x * {i} }\n" }
  var big = w.scratch("reloc-cases") + "/many.fut"
  writeFile(big, many)
  var r = w.node([TOOLS + "/reloc.mjs"] + cases + [big])
  expect w.failed(r) == ""
}

test "reloc: real programs (std's ui, its DOM externs) load, gain a function and lose it" {
  var d = w.scratch("reloc-examples")
  for ex in ["hello-ui", "views"] {
    var src = w.ROOT + "/examples/{ex}.fut"
    var edited = d + "/{ex}.fut"
    writeFile(edited, readFile(src) + "\nfn relocExtra(x) \{ return x * 7 }\nvar relocV = print(\"extra \{relocExtra(6)}\")\n")
    var r = w.node([TOOLS + "/reloc.mjs", src, edited, src])
    expect [ex, w.failed(r)] == [ex, ""]
  }
}

test "reloc: a first run that fails isn't undone, and a missing method's call interns no symbol" {
  // what a run alone does, a server doesn't: the next compile numbers its names as the client's runtime does
  // (src/rt.cpp, rtInit)
  var d = w.scratch("reloc-runs")
  var caught = "var z = nil\ntry \{ z.foo() } catch e \{ print(\"caught\") }\n"
  writeFile(d + "/run0.fut", "var z = nil\nprint(\"first\")\nz.foo()\n")
  writeFile(d + "/run1.fut", caught)
  writeFile(d + "/run2.fut", caught + "fn brandNew(q) \{ return q + 1 }\nprint(brandNew(41))\n")
  var r = w.node([TOOLS + "/reloc.mjs", "--loose", d + "/run0.fut", d + "/run1.fut", d + "/run2.fut"])
  expect w.failed(r) == ""
}

test "reloc: the live relay streams a publisher's patches to pages, late ones too" {
  var r = w.node([TOOLS + "/relay-check.mjs"])
  expect w.failed(r) == ""
}

test "reloc: web/site.mjs --patches shows what a site with the sources shows" {
  var r = w.node([TOOLS + "/site-check.mjs", w.ROOT + "/examples/hello-ui.fut"])
  expect w.failed(r) == ""
}

test "reloc: web/patch-serve.mjs serves a client with no sources its edits, a rollback and a compile error" {
  var r = w.node([TOOLS + "/serve-test.mjs"], {timeout: 120})
  expect w.failed(r) == ""
}
