// fut lsp, driven over stdio as an editor drives it (lsp.fut's client): diagnostics and their debounce, hover,
// completion, outlines, formatting; navigation, references and rename across files; views; flat outlines.
import "cli.fut" as cli
import "lsp.fut" as lsp
import "std/lists" as lists
import "std/strings" as strings

fn codes(ds: list): list {
  var out = []
  for d in ds { out.push(d.code) }
  return out
}

// [code, range] for each diagnostic
fn coded(ds: list): list {
  var out = []
  for d in ds { out.push([d.code, d.range]) }
  return out
}

fn byLabel(items: list): map {
  var m = {}
  for i in items { m[i.label] = i }
  return m
}

test "fut lsp: diagnostics, hover, completion, outlines, imports, std, gpu warnings, deep source and formatting" {
  var c = lsp.Client()
  var folder = cli.scratch("lsp-exercise")
  // a request before initialize; then initialize's capabilities; an unknown method
  c.send({id: 17, method: "textDocument/documentSymbol"})
  expect c.receive(fn(m) { return m.id == 17 }).error.code == -32002
  var caps = c.ask("initialize", {capabilities: {textDocument: {documentSymbol: {hierarchicalDocumentSymbolSupport: true},
                                                                publishDiagnostics: {relatedInformation: true}}}}).capabilities
  expect caps.textDocumentSync.change == 1 && caps.positionEncoding == "utf-16"
  expect caps.documentSymbolProvider && caps.hoverProvider && caps.documentFormattingProvider
  expect lists.contains(caps.completionProvider.triggerCharacters, ".")
  c.notify("initialized")
  c.send({id: 18, method: "textDocument/unknown"})
  expect c.receive(fn(m) { return m.id == 18 }).error.code == -32601

  // a file whose name needs encoding, CRLF lines, a 🦊 before the error (UTF-16 columns), sent in fragments
  var local = lsp.uri(folder + "/hello # world.fut")
  var bad = "fn twice(x) \{ return x * 2 }\r\nvar note = \"🦊\"; twice(missing)\r\n"
  c.open(local, bad, true)
  var ds = c.diagnostics(local, 1)
  expect len(ds) == 1
  expect ds[0].code == "undefined-name"
  expect ds[0].range == lsp.span(1, 23, 30)
  expect ds[0].data.explanation != nil
  var explain = c.doc("hover", local, 1, 25).contents.value
  expect explain.has("undefined name 'missing'") && explain.has("Fix:")

  // Two edits arriving together debounce into one check. Checking neither loads externs nor runs code.
  var fixed = strings.replace(bad, "missing", "3") + "extern \"{folder}/missing.dylib\" fn outside(): void\n" +
              "test \"check only\" \{ throw \"must not run tests\" }\nprint(note)\nthrow \"must not execute\"\n"
  c.change(local, 2, bad + "oops\n")
  c.change(local, 3, fixed)
  expect c.diagnostics(local, 3) == []
  expect !c.pendingDiagnostics(local, 2)
  c.save(local)
  expect c.diagnostics(local, 3) == []
  expect c.doc("hover", local, 0, 5).contents.value == "fn twice(x)"
  var items = byLabel(c.doc("completion", local, 0, 0))
  expect items.fn.kind == 14 && items.twice.kind == 3 && items.note.kind == 6

  // several errors, each where it is; fixing one leaves the others
  var multiple = lsp.uri(folder + "/multiple.fut")
  var broken = "fn broken() \{\n  var damaged = )\n  print(missing)\n}\nfn target(x) \{ return x }\nfn later() \{\n  return target()\n}\n"
  c.open(multiple, broken)
  expect coded(c.diagnostics(multiple, 1)) == [["syntax", lsp.span(1, 16, 17)], ["undefined-name", lsp.span(2, 8, 15)], ["arity", lsp.span(6, 9, 15)]]
  c.change(multiple, 2, strings.replace(broken, "damaged = )", "damaged = 1"))
  expect coded(c.diagnostics(multiple, 2)) == [["undefined-name", lsp.span(2, 8, 15)], ["arity", lsp.span(6, 9, 15)]]

  // an outline is fut map's declarations, nested
  var bench = cli.ROOT + "/examples/bench.fut"
  var benchText = readFile(bench)
  var benchUri = lsp.uri(bench)
  c.open(benchUri, benchText)
  expect c.diagnostics(benchUri, 1) == []
  var outline = c.doc("documentSymbol", benchUri)
  var want = []
  for d in cli.jsonLines(cli.fut(["map", "--json", bench], {cwd: cli.ROOT}).out) {
    if d.line != nil { want.push([d["in"] ?? "", d.name, d.line, d.end]) }
  }
  var got = []
  fn flatten(nodes, owner) {
    for node in nodes {
      got.push([owner, node.name, node.range.start.line + 1, node.range.end.line + 1])
      flatten(node.children ?? [], node.name)
    }
  }
  flatten(outline, "")
  expect got == want
  var vec = lists.find(outline, fn(d) { return d.name == "Vec" })
  expect len(vec.children) == 2
  expect [vec.children[0].name, vec.children[1].name] == ["init", "add"]
  expect vec.children[1].selectionRange.start == {line: 4, character: 5}
  var benchLines = cli.lines(benchText)
  var memberLine = benchLines[len(benchLines) - 2]
  var members = c.doc("completion", benchUri, len(benchLines) - 2, memberLine.find("v.add") + 2)
  expect lists.any(members, fn(i) { return i.label == "add" && i.kind == 2 })

  // imports: an imported file's errors on the import lines, related to where they are; fixed, and closed
  var root = folder + "/root.fut"
  var lib = folder + "/lib.fut"
  writeFile(folder + "/inner.fut", "import \"./lib.fut\"\n")
  writeFile(lib, "pub fn fromLib() \{ return badName }\nfn other() \{ return alsoBad }\n")
  c.open(lsp.uri(lib), readFile(lib))
  expect coded(c.diagnostics(lsp.uri(lib), 1)) == [["undefined-name", lsp.span(0, 26, 33)], ["undefined-name", lsp.span(1, 20, 27)]]
  c.open(lsp.uri(root), "\n  import \"./inner.fut\"\nimport \"./inner.fut\"\n")
  var imported = c.diagnostics(lsp.uri(root), 1)
  expect len(imported) == 2
  expect imported[0].range.start == {line: 1, character: 2}
  expect imported[1].range.start == {line: 2, character: 0}
  for d in imported {
    expect len(d.relatedInformation) == 1
    expect d.relatedInformation[0].location == {uri: lsp.uri(lib), range: lsp.span(0, 26, 33)}
  }
  expect lists.any(c.doc("completion", lsp.uri(root), 0, 0), fn(i) { return i.label == "fromLib" })
  c.change(lsp.uri(lib), 2, "pub fn fromLib() \{ return 42 }\n")
  expect c.diagnostics(lsp.uri(lib), 2) == []
  expect c.diagnostics(lsp.uri(root), 1) == []
  c.close(lsp.uri(lib))
  expect c.diagnostics(lsp.uri(lib), nil) == []
  expect codes(c.diagnostics(lsp.uri(root), 1)) == ["undefined-name", "undefined-name"]

  // Resolve an import to a newly created buffer before the editor writes it to disk.
  var fresh = lsp.uri(folder + "/new.fut")
  c.change(lsp.uri(root), 2, "import \"./new.fut\"\nfromNew()\n")
  expect c.diagnostics(lsp.uri(root), 2)[0].code == "import"
  c.open(fresh, "pub fn fromNew() \{ return 1 }\nfn hidden() \{ return nil }\n")
  expect c.diagnostics(fresh, 1) == []
  expect c.diagnostics(lsp.uri(root), 2) == []
  var plain = byLabel(c.doc("completion", lsp.uri(root), 1, 0))
  expect plain.fromNew != nil && plain.hidden == nil

  // std: completion after a module's dot, while the buffer doesn't compile
  var std = lsp.uri(folder + "/with-std.fut")
  var validStd = "import \"std/lists\" as l\nvar sorted = l.sort([3, 1])\n"
  c.open(std, validStd)
  expect c.diagnostics(std, 1) == []
  c.change(std, 2, strings.replace(validStd, "l.sort([3, 1])", "l."))
  expect len(c.diagnostics(std, 2)) > 0
  var stdItems = byLabel(c.doc("completion", std, 1, 15))
  expect stdItems.sort.kind == 3 && cli.startsWith(stdItems.sort.detail, "pub fn sort(")
  c.change(std, 3, validStd)
  expect c.diagnostics(std, 3) == []

  // A gpu fn's performance warnings (severity 2) where they are, not on the files that import them; its uniformity errors.
  var gpu = folder + "/gpu.fut"
  var halves = []
  for i in 0..32 { halves.push("{i}.5") }
  var gather = "type Io = \{out: storage<list<f32>>}\ngpu var T = [" + halves.join(", ") +
               "]\ngpu compute(64) fn f(c: ComputeIn, io: Io) \{\n  io.out[c.x] = T[c.x % 32]\n}\n"
  var bitcast = strings.replace(gather, "\n}\n", "\n  var bits: u32 = f32Bits(io.out[c.x] + -io.out[c.x])\n}\n")
  writeFile(gpu, bitcast)
  c.open(lsp.uri(gpu), bitcast)
  var notes = c.diagnostics(lsp.uri(gpu), 1)
  expect len(notes) == 2
  var cpuNotes = []
  var warnings = []
  for note in notes {
    if note.code == "gpu-cpu" { cpuNotes.push(note) }
    else { warnings.push(note) }
  }
  expect len(cpuNotes) == 1 && cpuNotes[0].severity == 3 && cpuNotes[0].message.has("dispatch uses a bitcast")
  expect len(warnings) == 1
  expect warnings[0].code == "gpu-gather" && warnings[0].severity == 2 && warnings[0].data.explanation != nil
  expect warnings[0].range.start == {line: 3, character: 16}
  var user = lsp.uri(folder + "/gpu-user.fut")
  c.open(user, "import \"./gpu.fut\"\n")
  expect c.diagnostics(user, 1) == []
  c.change(lsp.uri(gpu), 2, strings.replace(bitcast, "+ -io.out[c.x]", "+ 1"))
  var updated = c.diagnostics(lsp.uri(gpu), 2)
  expect len(updated) == 1 && updated[0].code == "gpu-gather"
  c.change(lsp.uri(gpu), 3, strings.replace(gather, "io.out[c.x] = T[c.x % 32]", "if c.x > 3 \{ workgroupBarrier() }"))
  var errors = c.diagnostics(lsp.uri(gpu), 3)
  expect len(errors) == 1
  expect errors[0].code == "gpu-uniformity" && errors[0].severity == 1
  expect errors[0].range.start == {line: 3, character: 15}
  c.change(lsp.uri(gpu), 4, "gpu compute(4) fn f(c: ComputeIn) \{ var bits: u32 = f32Bits(f32(c.x) + 1) }\n")
  var dispatchNotes = c.diagnostics(lsp.uri(gpu), 4)
  expect len(dispatchNotes) == 1 && dispatchNotes[0].code == "gpu-cpu" && dispatchNotes[0].message.has("CPU dispatch")
  c.change(lsp.uri(gpu), 5, "type Io = \{input: storage<list<f32>>, output: storage<list<f32>>}\n" +
    "gpu compute(4) fn f(c: ComputeIn, io: Io) \{ var color = io.input[c.x] io.output[c.x] = color * 2 }\n")
  expect c.diagnostics(lsp.uri(gpu), 5) == []

  // Malformed or very deeply nested source must leave the protocol process alive.
  var deep = lsp.uri(folder + "/deep.fut")
  c.open(deep, "var deep = " + strings.repeat("(", 60000) + "1" + strings.repeat(")", 60000) + "\n")
  c.diagnostics(deep, 1)
  c.change(deep, 2, "fn recovered() \{ return 1 }\n")
  expect c.diagnostics(deep, 2) == []
  expect c.doc("documentSymbol", deep)[0].name == "recovered"

  // Formatting: one whole-buffer edit (its end in UTF-16 units), none for formatted or unlexable text.
  var messy = lsp.uri(folder + "/messy.fut")
  c.open(messy, "fn f(a,b)\{\nreturn a+b // 🦊\n}")
  c.diagnostics(messy, 1)
  var edits = c.doc("formatting", messy)
  expect len(edits) == 1
  expect edits[0].newText == "fn f(a, b) \{\n  return a + b // 🦊\n}\n"
  expect edits[0].range == {start: {line: 0, character: 0}, end: {line: 2, character: 1}}
  c.change(messy, 2, edits[0].newText)
  expect c.doc("formatting", messy) == []
  c.change(messy, 3, "var s = \"unclosed")
  expect c.doc("formatting", messy) == []
  expect c.stop() == 0
}

test "fut lsp: definition, hover, references, highlights and rename across files, from open buffers" {
  var c = lsp.Client()
  var folder = cli.scratch("lsp-navigation")
  var caps = c.ask("initialize").capabilities
  expect caps.definitionProvider && caps.referencesProvider && caps.documentHighlightProvider
  expect caps.renameProvider.prepareProvider
  var lib = folder + "/nav # library.fut"
  var app = folder + "/nav app.fut"
  var other = folder + "/nav other.fut"
  var library = "pub var count: num = 3\npub fn increment(n: num): num \{ return n + count }\npub class Bucket \{\n" +
                "  var value: num = 0\n  fn read(): num \{ return self.value }\n  fn twice(): num \{ return self.read() * 2 }\n}\n" +
                "pub enum Shape \{ Circle(radius: num), Empty }\npub type Size = num\npub effect Log \{ fn emit(value: num) }\n"
  var program = "import \"./nav # library.fut\" as m\nimport \"std/lists\" as l\nvar count = 12\n" +
                "fn inspect(arg: m.Bucket, measure: m.Size): num \{\n  var obj = m.Bucket()\n  var typed: m.Bucket = obj\n" +
                "  var shape: m.Shape.Circle = m.Shape.Circle(1)\n  var scale: num = 2\n  \{ var count = 5; print(count) }\n" +
                "  fn capture(x: num) \{ return x + scale }\n  print(\"🦊 \{count} \{m.count} \{capture(1)}\")\n" +
                "  print(typed.value, obj.read(), arg.read(), m.Bucket.read, shape.radius)\n  m.Log.emit(measure)\n" +
                "  return m.increment(count)\n}\nvar sorted = l.sort([3, 1])\n"
  var sibling = "import \"./nav # library.fut\"\nvar answer = increment(count)\n"
  // Disk holds an older declaration. Navigation and rename must use the open buffer.
  writeFile(lib, "\n\npub var count = 0\n")
  c.open(lsp.uri(lib), library)
  c.open(lsp.uri(app), program)
  c.open(lsp.uri(other), sibling)
  for p in [lib, app, other] { expect c.diagnostics(lsp.uri(p), 1) == [] }

  fn at(method, path, text, line, word, after?, params?) {
    var s = lsp.site(text, line, word, after)
    return c.doc(method, lsp.uri(path), s[0], s[1], params)
  }
  fn errorAt(method, path, text, line, word, after?, params?) {
    var s = lsp.site(text, line, word, after)
    return c.docError(method, lsp.uri(path), s[0], s[1], params)
  }
  fn definition(line, word, after?) { return at("definition", app, program, line, word, after) }

  expect definition(13, "count") == lsp.loc(app, program, 2, "count")
  expect definition(8, "count", "print(") == lsp.loc(app, program, 8, "count")
  expect definition(9, "scale") == lsp.loc(app, program, 7, "scale")
  expect definition(12, "measure") == lsp.loc(app, program, 3, "measure")
  expect definition(4, "Bucket") == lsp.loc(lib, library, 2, "Bucket")
  expect definition(3, "Size") == lsp.loc(lib, library, 8, "Size")
  expect definition(6, "Circle", "= ") == lsp.loc(lib, library, 7, "Circle")
  expect definition(11, "radius") == lsp.loc(lib, library, 7, "radius")
  expect definition(11, "value") == lsp.loc(lib, library, 3, "value")
  expect definition(11, "read", "obj.") == lsp.loc(lib, library, 4, "read")
  expect definition(11, "read", "arg.") == lsp.loc(lib, library, 4, "read")
  expect definition(11, "read", "Bucket.") == lsp.loc(lib, library, 4, "read")
  expect definition(12, "Log") == lsp.loc(lib, library, 9, "Log")
  expect definition(12, "emit") == lsp.loc(lib, library, 9, "emit")
  expect at("definition", lib, library, 4, "value") == lsp.loc(lib, library, 3, "value")
  expect at("definition", lib, library, 5, "read") == lsp.loc(lib, library, 4, "read")
  expect definition(10, "m", "\{") == lsp.loc(app, program, 0, "m", " as ")
  expect definition(10, "count", "m.") == lsp.loc(lib, library, 0, "count")
  var std = cli.ROOT + "/std/lists/lists.fut"
  var stdDef = definition(15, "sort", "l.")
  expect stdDef.uri == lsp.uri(std)
  expect cli.startsWith(cli.lines(readFile(std))[stdDef.range.start.line], "pub fn sort(")

  for h in [[3, "arg", "(", "arg: m.Bucket"], [7, "scale", "", "var scale: num"], [9, "scale", "", "var scale: num"],
            [12, "measure", "", "measure: m.Size"], [9, "x", "return ", "x: num"], [10, "count", "m.", "var count: num"],
            [11, "typed", "", "var typed: m.Bucket"], [13, "increment", "", "fn increment(n: num): num"]] {
    expect at("hover", app, program, h[0], h[1], h[2]).contents.value == h[3]
  }

  var refs = [lsp.loc(app, program, 10, "count", "m."), lsp.loc(lib, library, 1, "count"), lsp.loc(other, sibling, 1, "count")]
  var key = fn(x) { return json(x) }
  expect lists.sortBy(at("references", lib, library, 0, "count", "", {context: {includeDeclaration: false}}), key) == lists.sortBy(refs, key)
  expect lists.sortBy(at("references", lib, library, 0, "count", "", {context: {includeDeclaration: true}}), key) ==
         lists.sortBy(refs + [lsp.loc(lib, library, 0, "count")], key)
  expect at("documentHighlight", app, program, 10, "count") == [{range: lsp.range(program, 2, "count"), kind: 3},
    {range: lsp.range(program, 10, "count"), kind: 2}, {range: lsp.range(program, 13, "count"), kind: 2}]
  expect at("prepareRename", app, program, 10, "count", "m.") == {range: lsp.range(program, 10, "count", "m."), placeholder: "count"}

  var renamed = at("rename", lib, library, 0, "count", "", {newName: "total"}).changes
  var want = {}
  want[lsp.uri(app)] = [{range: lsp.range(program, 10, "count", "m."), newText: "total"}]
  want[lsp.uri(lib)] = [{range: lsp.range(library, 0, "count"), newText: "total"}, {range: lsp.range(library, 1, "count"), newText: "total"}]
  want[lsp.uri(other)] = [{range: lsp.range(sibling, 1, "count"), newText: "total"}]
  expect renamed == want
  var local = {}
  local[lsp.uri(app)] = [{range: lsp.range(program, 2, "count"), newText: "tally"}, {range: lsp.range(program, 10, "count"), newText: "tally"},
                         {range: lsp.range(program, 13, "count"), newText: "tally"}]
  expect at("rename", app, program, 2, "count", "", {newName: "tally"}).changes == local
  expect errorAt("rename", app, program, 7, "scale", "", {newName: "x"}).message.has("collid")
  expect errorAt("rename", lib, library, 0, "count", "", {newName: "while"}).message.has("keyword")
  expect errorAt("rename", lib, library, 0, "count", "", {newName: "match"}).message.has("keyword")
  expect errorAt("rename", app, program, 15, "sort", "l.", {newName: "order"}).message.has("standard library")
  expect errorAt("prepareRename", app, program, 15, "sort", "l.").message.has("standard library")

  // Check a changed import immediately, before the diagnostics debounce fires.
  c.change(lsp.uri(lib), 2, "\n" + library)
  expect definition(10, "count", "m.") == lsp.loc(lib, "\n" + library, 1, "count")
  var broken = program + "var unrelated = missing\n"
  c.change(lsp.uri(app), 2, broken)
  expect len(c.diagnostics(lsp.uri(app), 2)) > 0
  expect at("definition", app, broken, 13, "increment") == lsp.loc(lib, "\n" + library, 2, "increment")
  expect at("definition", app, broken, 16, "missing") == nil

  // Open dependencies take precedence, and a closed dependency is rechecked if its disk version changes.
  c.close(lsp.uri(lib))
  expect c.diagnostics(lsp.uri(lib), nil) == []
  writeFile(lib, "\n\n" + library)
  expect at("definition", app, broken, 10, "count", "m.") == lsp.loc(realPath(lib), "\n\n" + library, 2, "count")

  // a parameter in a contract; collisions with a local and with an import's name; a global's highlights
  var scope = folder + "/scope.fut"
  var scoped = "var total = 0\nfn set(a: num, b: num)\n  requires a >= 0\n\{\n  total = a\n  var a = 4\n  total += a\n}\nimport \"std/lists\"\nvar spare = 1\n"
  c.open(lsp.uri(scope), scoped)
  expect c.diagnostics(lsp.uri(scope), 1) == []
  expect at("definition", scope, scoped, 2, "a", "requires ") == lsp.loc(scope, scoped, 1, "a")
  expect errorAt("rename", scope, scoped, 1, "a", "", {newName: "b"}).message.has("collid")
  expect errorAt("rename", scope, scoped, 9, "spare", "", {newName: "lists"}).message.has("collid")
  expect at("documentHighlight", scope, scoped, 0, "total") == [{range: lsp.range(scoped, 0, "total"), kind: 3},
    {range: lsp.range(scoped, 4, "total"), kind: 3}, {range: lsp.range(scoped, 6, "total"), kind: 3}]

  // a field through typed vars and inherited fields, not another class's field of the same name
  var model = folder + "/model.fut"
  var nested = "class Pointer \{ var hover }\nclass Other \{ var hover }\nclass Base \{ var pointer: Pointer }\nclass Game : Base \{}\n" +
               "fn use(g: Game, o: Other, unknown) \{\n  var p = g.pointer\n  p.hover = g.pointer.hover\n  o.hover = 1\n  p = unknown\n  p.hover = 2\n}\n"
  c.open(lsp.uri(model), nested)
  var modelNotes = c.diagnostics(lsp.uri(model), 1)
  expect len(modelNotes) == 1 && modelNotes[0].code == "slow-untyped" && modelNotes[0].severity == 3
  expect modelNotes[0].range.start == lsp.range(nested, 4, "unknown").start
  var field = lsp.loc(model, nested, 0, "hover")
  expect at("definition", model, nested, 6, "hover", "g.pointer.") == field
  expect at("definition", model, nested, 6, "hover") == field
  expect at("rename", model, nested, 0, "hover", "", {newName: "hovered"}).changes[lsp.uri(model)] ==
         [{range: lsp.range(nested, 0, "hover"), newText: "hovered"}, {range: lsp.range(nested, 6, "hover"), newText: "hovered"},
          {range: lsp.range(nested, 6, "hover", "g.pointer."), newText: "hovered"}]
  expect c.stop() == 0
}

test "fut lsp: views: definitions, outline kinds, hover, highlights, rename and errors in a view" {
  var c = lsp.Client()
  var folder = cli.scratch("lsp-views")
  c.ask("initialize")
  var path = folder + "/widget.fut"
  var uri = lsp.uri(path)
  var source = "state count = 1\nfn compute(x) \{ return x + count }\nview Widget(title) \{\n  state local = 0\n" +
               "  button title on click \{ local += compute(count) }\n  text \"🌱 \{title}: \{local}\"\n" +
               "  for item in [1, 2] key item \{ text \"\{item}\" }\n}\nfn buildWidget() \{ return Widget(\"leaf\") }\n"
  c.open(uri, source)
  expect c.diagnostics(uri, 1) == []

  // word's range on line: its first, or (last) its last
  fn bounds(text, line, word, last?) {
    var row = cli.lines(text)[line]
    var at = row.find(word)
    if last == true {
      var next = lsp.findFrom(row, word, at + 1)
      while next >= 0 {
        at = next
        next = lsp.findFrom(row, word, at + 1)
      }
    }
    var col = lsp.utf16(row.slice(0, at))
    return lsp.span(line, col, col + lsp.utf16(word))
  }
  fn ask(method, line, word, last?, params?) {
    var b = bounds(source, line, word, last)
    return c.doc(method, uri, b.start.line, b.start.character, params)
  }
  for d in [[4, "compute", 1, false], [5, "title", 2, false], [5, "local", 3, false], [6, "item", 6, true], [8, "Widget", 2, true]] {
    expect ask("definition", d[0], d[1], d[3]) == {uri: uri, range: bounds(source, d[2], d[1])}
  }
  var kinds = {}
  for d in c.doc("documentSymbol", uri) { kinds[d.name] = d.kind }
  expect kinds.Widget == 12 && kinds.count == 13
  expect ask("hover", 8, "Widget", true).contents.value == "view Widget(title)"
  expect ask("documentHighlight", 5, "local") == [{range: bounds(source, 3, "local"), kind: 3}, {range: bounds(source, 4, "local"), kind: 3},
                                                  {range: bounds(source, 5, "local"), kind: 2}]
  var want = {}
  want[uri] = [{range: bounds(source, 2, "title"), newText: "caption"}, {range: bounds(source, 4, "title"), newText: "caption"},
               {range: bounds(source, 5, "title"), newText: "caption"}]
  expect ask("rename", 5, "title", false, {newName: "caption"}).changes == want

  var changed = strings.replace(strings.replace(source, "\{title}", "\{missing}"), "compute(count)", "unknown(count)")
  c.change(uri, 2, changed)
  expect coded(c.diagnostics(uri, 2)) == [["undefined-name", bounds(changed, 4, "unknown")], ["undefined-name", bounds(changed, 5, "missing")]]
  expect c.stop() == 0
}

test "fut lsp: a flat outline (no hierarchy support): methods name their class" {
  var c = lsp.Client()
  c.ask("initialize")
  var uri = lsp.uri(cli.ROOT + "/examples/bench.fut")
  var add = lists.find(c.doc("documentSymbol", uri), fn(d) { return d.name == "add" })
  expect add.containerName == "Vec" && add.location.uri == uri
  expect c.stop() == 0
}
