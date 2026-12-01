// Check that agent-eval tasks are sound: see AUTHORING.md.
//
//   fut tools/agent-eval/validate.fut ../fut-old . [TASK ...]   (OLD NEW: fut checkouts with build/fut built)
//
// For each compiler: the starting tree (the project with its planted bug) fails the hidden tests, and its own tests pass
// unless the bug is meant to be caught by them or by the compiler; the solved tree (ref.patch) passes them; and where
// the task has a bug.patch, the feature without the fix (the solved tree with bug.patch) fails them. TASK is a task
// id or a glob (default: every task).
import "std/lists" as lists
import "std/regex" as regex

fn dirOf(p: str): str {
  var i = len(p) - 1
  while i > 0 && p[i] != "/" { i -= 1 }
  return p.slice(0, i)
}

var HERE = dirOf(realPath(programPath()))
var BASE_ENV = environment()

fn exists(p: str): bool { return fileInfo(p) != nil }

fn sh(cmd: list, cwd?, env?, timeout?): map {
  var o = {cmd: cmd, timeout: timeout ?? 300}
  if cwd != nil { o.cwd = cwd }
  if env != nil { o.env = env }
  return exec(o)
}

fn must(cmd: list) {
  var r = sh(cmd)
  if r.code != 0 { throw "{cmd.join(" ")}: {r.err.trim()}" }
}

fn compiler(root: str): str {
  root = realPath(root) ?? root
  if !exists(root + "/build/fut") {
    printErr("{root}/build/fut not found: build it (python3 build.py) first")
    exit(1)
  }
  return root
}

fn futEnv(root: str): map {
  var e = {}
  for k in BASE_ENV { e[k] = BASE_ENV[k] }
  e.FUT_STD = root + "/std"
  return e
}

fn meta(task: str): map { return parseJson(readFile("{HERE}/tasks/{task}/meta.json")) }

// a copy of the tree at from in dest, without what leave names (at any depth)
fn copyTree(from: str, dest: str, leave: list) {
  var cmd = ["rsync", "-a"]
  for l in leave { cmd = cmd + ["--exclude", l] }
  must(cmd + [from + "/", dest + "/"])
}

fn apply(patch: str, dest: str): bool {
  var info = fileInfo(patch)
  if info == nil || info.size == 0 { return true }
  return sh(["patch", "-s", "-p1", "-d", dest, "-i", patch]).code == 0
}

// the task's starting tree: its project, plus its planted bug if any
fn makeProject(task: str, dest: str) {
  copyTree("{HERE}/projects/{meta(task).project}", dest, [".fut-cache"])
  if !apply("{HERE}/tasks/{task}/bug.patch", dest) { throw "bug.patch does not apply" }
}

fn lines(text: str): list { return lists.filter(text.split("\n"), fn(l) { return l.trim() != "" }) }

// [ok, summary] for the tree's own tests
fn ownTests(tree: str, root: str): list {
  var r = sh([root + "/build/fut", "test", "main.fut"], tree, futEnv(root))
  var ls = lines(r.out + r.err)
  var last = len(ls) > 0 ? ls[len(ls) - 1] : ""
  return [r.code == 0, last.slice(0, len(last) < 150 ? len(last) : 150)]
}

var SUMMARY = regex.compile("^\\d+ tests?: ")
var ALL_PASSED = regex.compile("^\\d+ tests?: \\d+ passed \\(")

// [passed, summary]: every test, hidden ones included, passes
fn grade(work: str, root: str, task: str): list {
  var d = sh(["mktemp", "-d"]).out.trim()
  copyTree(work, d, [".fut-cache", "SPEC.md", "CLAUDE.md"])
  writeFile(d + "/main.fut", readFile(d + "/main.fut") + "\n" + readFile("{HERE}/tasks/{task}/hidden.fut"))
  var r = sh([root + "/build/fut", "test", "main.fut"], d, futEnv(root))
  sh(["rm", "-rf", d])
  var text = r.out + r.err
  var all = text.split("\n")
  var summaries = lists.filter(all, fn(l) { return SUMMARY.test(l) })
  if len(summaries) > 0 {  // every test passed, and nothing else failed (a stale .api: `fut api` wasn't run)
    var summary = summaries[len(summaries) - 1]
    var stale = lists.find(all, fn(l) { return l.slice(0, 4) == "API " })
    return [ALL_PASSED.test(summary) && r.code == 0, summary + (stale != nil ? " | " + stale : "")]
  }
  var first = lists.find(all, fn(l) { return l.has("error") })
  if first == nil {
    var t = text.trim()
    first = t.slice(0, len(t) < 200 ? len(t) : 200)
  }
  return [false, first]
}

// one compiler's problems with task, its trees made in d
fn checkWith(task: str, m: map, name: str, root: str, d: str, problems: list) {
  var start = d + "/start"
  makeProject(task, start)
  // the new compiler may reject a planted bug at compile time, a contract's property test may catch it: that is the point
  if !((m.kind ?? "planted") == "planted" && (m.contract == true || name == "new" && m.bug != "logic")) {
    var own = ownTests(start, root)
    if !own[0] { problems.push("{name}: the starting tree's tests fail: {own[1]}") }
  }
  if grade(start, root, task)[0] { problems.push("{name}: the starting tree passes the hidden tests") }
  var solved = d + "/solved"
  makeProject(task, solved)
  if !exists("{HERE}/tasks/{task}/ref.patch") {
    problems.push("no ref.patch")
    return
  }
  var planted = exists("{HERE}/tasks/{task}/bug.patch")
  if planted {  // ref.patch is from the clean project
    sh(["rm", "-rf", solved])
    copyTree("{HERE}/projects/{m.project}", solved, [])
  }
  if !apply("{HERE}/tasks/{task}/ref.patch", solved) {
    problems.push("ref.patch does not apply")
    return
  }
  var g = grade(solved, root, task)
  if !g[0] { problems.push("{name}: the solved tree fails: {g[1]}") }
  if planted {
    var partial = d + "/partial"
    must(["cp", "-R", solved, partial])
    apply("{HERE}/tasks/{task}/bug.patch", partial)
    if grade(partial, root, task)[0] { problems.push("{name}: the feature without the fix passes") }
  }
}

fn check(task: str, compilers: list): list {
  var problems = []
  var m = meta(task)
  for c in compilers {
    var d = sh(["mktemp", "-d"]).out.trim()
    try { checkWith(task, m, c[0], c[1], d, problems) } catch e { problems.push("{c[0]}: {e}") }
    sh(["rm", "-rf", d])
  }
  return problems
}

// does name match the shell-style glob pat (* ? [...])?
fn globMatch(name: str, pat: str): bool {
  var rx = "^"
  var i = 0
  while i < len(pat) {
    var c = pat[i]
    if c == "*" { rx += ".*" }
    else if c == "?" { rx += "." }
    else if c == "[" && pat.slice(i + 1, len(pat)).find("]") > 0 {
      var j = i + 1 + pat.slice(i + 1, len(pat)).find("]")
      var set = pat.slice(i + 1, j)
      rx += "[" + (set[0] == "!" ? "^" + set.slice(1, len(set)) : set) + "]"
      i = j
    } else { rx += regex.escape(c) }
    i += 1
  }
  return regex.compile(rx + "$").test(name)
}

fn main() {
  var a = args()
  var old = nil
  var new = nil
  var pats = []
  var i = 0
  while i < len(a) {
    if a[i] == "--old" {
      old = a[i + 1]
      i += 1
    } else if a[i] == "--new" {
      new = a[i + 1]
      i += 1
    } else if (old == nil) {
      old = a[i]
    } else if (new == nil) {
      new = a[i]
    } else {
      pats.push(a[i])
    }
    i += 1
  }
  if old == nil || new == nil {
    printErr("usage: fut tools/agent-eval/validate.fut OLD NEW [TASK ...] (fut checkouts, each with build/fut)")
    exit(2)
  }
  var compilers = [["old", compiler(old)], ["new", compiler(new)]]
  var tasks = lists.filter(lists.sort(listDir(HERE + "/tasks")), fn(t) { return fileInfo("{HERE}/tasks/{t}").kind == "dir" })
  var bad = 0
  for t in tasks {
    if len(pats) > 0 && !lists.any(pats, fn(p) { return globMatch(t, p) }) { continue }
    var problems = check(t, compilers)
    if len(problems) > 0 { bad += 1 }
    var said = ""
    for p in problems { said += "\n       " + p }
    print("{len(problems) == 0 ? "ok  " : "FAIL"} {t}{said}")
  }
  exit(bad > 0 ? 1 : 0)
}
