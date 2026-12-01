// fut fmt: the cases in programs/fmt (n.in formats to n.want, and that again to itself), the repository's .fut files
// formatted twice the same (each pass checks the compiler's tokens, comments and line breaks are kept), --check and
// directory modes, and what it refuses
import "cli.fut" as cli

fn fmt(args: list, input?): map { return cli.fut(["fmt"] + args, input == nil ? nil : {input: input}) }

test "fut fmt: each case, and its output again the same" {
  for i in 0..len(listDir(cli.program("fmt"))) / 2 {
    var src = readFile(cli.program("fmt/{i}.in"))
    var want = readFile(cli.program("fmt/{i}.want"))
    var r = fmt(["--stdin"], src)
    expect r.code == 0 && r.out == want
    var again = fmt(["--stdin"], r.out)
    expect again.code == 0 && again.out == r.out
  }
}

test "fut fmt: the repository's .fut files, formatted twice the same; the two with lexical errors refused" {
  var lexical = {"tests/err_char.fut": "line 1: this character can be in a string or a comment, not in code",
                 "tests/err_recovery_members.fut": "line 9: use '==' for equality"}
  var files = cli.lines(exec({cmd: ["git", "ls-files", "*.fut"], cwd: cli.ROOT}).out)
  expect len(files) > 100
  var bad = []
  var at = 0
  while at < len(files) {  // 16 at once
    var some = files.slice(at, at + 16)
    var cmds = []
    for f in some { cmds.push({cmd: [futPath(), "fmt", "--stdin"], input: readFile(cli.ROOT + "/" + f)}) }
    var firsts = execAll(cmds)
    var seconds = []
    for k in 0..len(some) {
      var f = some[k]
      var a = firsts[k]
      if lexical.has(f) {
        if a.code != 2 || a.out != "" || !a.err.has(lexical[f]) { bad.push("{f}: expected a lexical error, got {a.err}") }
      } else if a.code != 0 {
        bad.push("{f}: {a.err}")
      } else {
        seconds.push({f: f, out: a.out})
      }
    }
    var cmds2 = []
    for s in seconds { cmds2.push({cmd: [futPath(), "fmt", "--stdin"], input: s.out}) }
    var again = execAll(cmds2)
    for k in 0..len(seconds) {
      if again[k].code != 0 || again[k].out != seconds[k].out { bad.push("{seconds[k].f}: a second pass differs {again[k].err}") }
    }
    at += 16
  }
  expect bad == []
}

test "fut fmt --check and a directory: what would change listed, the rest rewritten in place, its mode kept; refusals" {
  var d = cli.scratch("fmt")
  var f = d + "/nested/x.fut"
  var other = d + "/x.txt"
  var src = readFile(cli.program("fmt/0.in"))
  var want = readFile(cli.program("fmt/0.want"))
  writeFile(f, src)
  exec(["chmod", "640", f])
  writeFile(other, src)
  var check = fmt(["--check", d, f])
  expect check.code == 1 && check.out == f + "\n" && readFile(f) == src
  var rewrite = fmt([d])
  expect rewrite.code == 0 && readFile(f) == want && readFile(other) == src
  expect exec(["stat", "-f", "%Lp", f]).out == "640\n"
  var clean = fmt(["--check", d])
  expect clean.code == 0 && clean.out == ""
  for c in [["var x = \"unclosed", "unterminated string"], ["var x = 1 . 2\n", "would change the token stream"]] {
    writeFile(f, c[0])
    var reject = fmt([f])
    expect reject.code == 2 && reject.err.has(c[1]) && readFile(f) == c[0]
  }
  cli.removeTree(d)
}
