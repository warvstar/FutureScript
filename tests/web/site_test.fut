// web/site.mjs: a page's program as a static site, its first view prerendered. The site's own files (files.json, its
// JavaScript modules, fut.js and fut.wasm) run it, here under Node with std/ui's document of its own; a program that
// doesn't compile fails the build.
import "web.fut" as w

test "web/site.mjs: a page as a static site that runs from its own files" {
  var d = w.scratch("site")
  var b = w.node([w.ROOT + "/web/site.mjs", "--title", "Tasks <&>", w.ROOT + "/examples/views.fut", d + "/ok"])
  expect w.failed(b) == ""
  var files = parseJson(readFile(d + "/ok/files.json"))
  expect files["/app/views.fut"] != nil && files["/std/ui/ui.fut"] != nil && fileInfo(d + "/ok/std/ui/dom.js") != nil
  var html = readFile(d + "/ok/index.html")
  expect html.has("<title>Tasks &lt;&amp;&gt;</title>") && html.has("\"/app/views.fut\"") && html.has("<style data-prerendered>")
  expect html.has("<div id=\"ui\"><div class=\"column page\"><div class=\"text title\">")
  // the site's files alone run it
  var at = d + "/ok"
  var js = "import \{ readFileSync } from \"node:fs\";\n"
    + "import \{ createFut } from \"{at}/fut.js\";\n"
    + "const at = (p) => new URL(\"{at}/\" + p, \"file://\");\n"
    + "const files = JSON.parse(readFileSync(at(\"files.json\"), \"utf8\")), enc = new TextEncoder(), err = [];\n"
    + "const fut = await createFut(\{ wasm: readFileSync(at(\"fut.wasm\")), std: \"/std\", verbose: false,\n"
    + "  read: (p) => (files[p] == null ? null : enc.encode(files[p])), importModule: (p) => import(at(p.slice(1)).href),\n"
    + "  write: (fd, b) => err.push(Buffer.from(b).toString()) });\n"
    + "const st = await fut.run(\"/app/views.fut\", false);\n"
    + "const dom = await import(at(\"std/ui/dom.js\").href);\n"
    + "console.log(st, dom.html(dom.query(\"body\")).length, err.join(\"\"));\n"
  var r = w.node(["--input-type=module", "-e", js])
  var got = r.out.split(" ")
  expect w.failed(r) == ""
  expect got[0] == "0" && (parseNum(got[1]) ?? 0) >= 500
  // a program that doesn't compile: no site
  writeFile(d + "/bad.fut", "import \"std/ui\"\nvar x = \n")
  var bad = w.node([w.ROOT + "/web/site.mjs", d + "/bad.fut", d + "/bad"])
  expect bad.code == 2 && bad.err.has("did not compile")
}
