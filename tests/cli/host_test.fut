// The host's files, stdin, processes and signals (native only: the wasm build has none of them), and fut check and
// fut refs (natively: they compile without running)
import "cli.fut" as cli

test "files, stdin's lines, stderr and exit(): fileInfo makeDir removeFile appendFile realPath cwd readLine printErr" {
  var d = cli.scratch("files")
  writeFile(d + "/main.fut", readFile(cli.program("files.fut")))
  // stdin: a line (\r\n), then a second later two more, the last without a line break
  var feed = "(printf 'one\\r\\n'; sleep 1; printf 'two\\nlast') | '{futPath()}' main.fut '{d}'"
  var r = exec({cmd: ["/bin/sh", "-c", feed], cwd: d, timeout: 60})
  expect r.code == 3 && r.err == "to stderr\n"
  expect r.out == "true\ndir nil\ntrue file 4 true\ntrue nil\ntrue false\nfull\nnot a dir\none\nnil\ntwo last nil\nbye\n"
  cli.removeTree(d)
}

test "processes and signals: startProcess readOutput writeInput closeInput waitProcess killProcess processId waitSignal; bytes to exec and files" {
  var d = cli.scratch("procs")
  var r = cli.fut([cli.program("procs.fut"), d], {cwd: d})
  expect r.code == 0
  expect r.out == "u8s[0, 1, 255] 3\nx.\n\n" +
                  "[\{out: \"one\\n\", err: \"\"}, \{out: \"\", err: \"two\\n\"}, \{out: \"three\", err: \"\"}] \{code: 0, signal: nil}\n" +
                  "nil true \{code: nil, signal: \"SIGTERM\"} nil false\ntrue false\nnil\nSIGTERM\nSIGUSR1\n" +
                  "waitSignal(): SIGKILL can't be caught\n" +
                  "startProcess(): could not start '{d}/nope': No such file or directory\n" +
                  "true hi \ntrue false false\nok \{code: 0, signal: nil}\nfalse\n" +
                  "startProcess(): input or pipeInput, not both (writeInput writes a piped stdin)\n" +
                  "exec(): unknown option 'pipeInput' (cmd, cwd, env, input, timeout, group)\n"
  cli.removeTree(d)
}

test "fut check and fut refs: field writes found without running the program" {
  var d = cli.scratch("refs")
  var src = d + "/refs.fut"
  var text = "class Game \{ var pointer: Pointer }\nclass Pointer \{ var hover }\nclass Other \{ var hover }\nfn use(g: Game, o: Other, dynamic) \{\n" +
             "  var p = g.pointer\n  p.hover = g.pointer.hover\n  o.hover = 1\n  dynamic.hover = 2\n}\nthrow \"top level ran\"\n"
  writeFile(src, text)
  var check = cli.fut(["check", src])
  expect check.code == 0 && check.out == "" && check.err.has("parameter 'dynamic' has no type") && check.err.has("[slow-untyped]")
  var writes = cli.fut(["refs", src, "Pointer.hover", "--writes"])
  var real = realPath(src)
  expect writes.code == 0 && cli.lines(writes.out) == ["{real}:6:5: write Pointer.hover", "{real}:8:11: possible write Pointer.hover"]
  expect cli.fut(["refs", src, "Game.missing"]).code == 2
  writeFile(src, cli.replaced(text, "g.pointer.hover", "g.pointer.hovre"))
  var bad = cli.fut(["check", src])
  expect bad.code == 1 && bad.err.has("[no-field]")
  cli.removeTree(d)
}
