# wika spec

Everything needed to write wika. ```wika blocks run as tests (a top-level `expect` asserts).

```
wika f.wika                      run: top level, then main() if defined
wika test f.wika                 test blocks + contract property tests + .api check. exit 0 pass, 1 fail/pending, 2 compile error
  --json                       one JSON object per line: each test, each compile error, then a summary
  --filter text  --changed     only tests named text / only tests whose inputs changed since the last run
wika check f.wika                native: check the entry and its imports without running top-level code (every compile error at once, each naming its fix, and gpu fns' warnings and notes; --fix: rename a gpu fn's num to f32); agents: run it before the tests
wika refs f.wika C.field [--writes]  native: resolved field uses and possible same-name dynamic uses
wika map f.wika [--pub] [name...] where everything is: packages, files, declarations, line ranges (less past --budget, 64k tokens; names: parts and globs too)
  --effects                    and what each fn that declares none does (`// 3-5, does io`)
  --gpu                        and whether each fn is, could be, or couldn't be a gpu fn (the line that stops it), and how exact (docs/profile.md)
  --profile run.prof           and each fn's calls per frame, std/gpu's parity checks, and where std/gpu's buffers go
  --json                       one declaration per line, with a hash of its text
wika explain [code]             an error code's rule and fix (no code: all codes)
wika perf f.wika [--json] [--check] [--baseline report.json] [--replay log] [--save run.prof]   native: what hot code does that it shouldn't (allocations and why, generic arithmetic, failing checks, unoptimized code), most time first, each with a code for wika explain, and where the time goes; run.prof: from a saved profile; --baseline: new, still, fixed (docs/profile.md)
wika --record log f.wika         run, logging what clock/random/key/readFile/env/exec/fetch returned; --replay log: rerun from it (sleeps skipped, prints checked, [replay] where it differs)
wika --profile out f.wika        run, then write each function's calls, loop iterations and allocations (exact; keyed as wika map --json); --pass samples: time; --time f,g: those functions' calls timed; --replay log --evidence f: f in f64 and in f32 (docs/profile.md)
wika --replay log --profile out --ablate f f.wika   what f costs: the replay with f's recorded results returned instead (f pure)
wika --profile out --gpu-ablate fragment,quarter f.wika   frame times with nothing shaded, or a quarter of the frame: bound by the GPU's fragments or not
wika --profile out --causal f [--speedups 0,50,100] f.wika   frames per second were f faster (Coz: other isolates paused while f runs)
wika --warm run.prof f.wika      run with the functions the profile saw in tier 2 starting nearly hot (32 calls from it)
wika profile diff a.prof b.prof [--json]   what moved between two profiles, and whether the code did (docs/profile.md)
wika profile import x.cpuprofile -o out.prof   Chrome's or node --cpu-prof's profile of wika.wasm, as a samples pass
WIKA_PERF_MAP=1 wika f.wika       /tmp/perf-<pid>.map naming compiled code, for samply, perf and others
wika --record log --profile out --keep-if-slower ms f.wika   both kept only if a frame took ms or more
wika init [dir]                 new package in dir (default .): wika.pkg, <name>.wika, .api, .gitignore
wika api f.wika                  rewrite the .api files after an interface change
wika -w f.wika                   run, hot-reload on save; stdin lines run inside the program
node web/run.mjs ...           the same CLI on WebAssembly
```

## Core

```wika
var a = 1; var b = 2               // ; optional. A line starting ( [ - begins a new statement
expect "{a + b}\{\n" == "3\{\n"     // "{expr}" interpolates (strings inside too: "{xs.join(", ")}"), so a literal { is \{ (JSON: "\{\"k\": 1}"); escapes \n \t \r \0 \" \\ \{ \} \u{hex} (others are errors)
expect "{3.14159:.2}|{7:>3}|{255:x}|{a=}" == "3.14|  7|ff|a = 1"  // {expr[=][:spec]}, spec: [fill][< > ^][+][0][width][,][.precision][f e x X b o]
expect 0 && ""                     // only nil, false are falsy: "" || "x" is "", so test s != "" for text
expect (nil || 2) == 2             // && || return an operand
expect (false ?? 2) == false && (nil ?? 2) == 2   // ?? takes the right side only for nil
expect (1 > 0 ? "y" : "n") == "y" && 2 ** 3 == 8 && nil?.x == nil && "abc"[1:] == "bc"
expect -7 % 3 == 2 && 7 / 2 == 3.5 // all numbers f64
expect 2 + 3 & 6 == 4              // Python precedence; bitwise needs whole numbers
expect "a" + 1 == "a1"             // + with a str concatenates
var p = [1]; var q = [1]
expect !(p == q)                   // == on list/map is identity; an expect's top-level == (each part of an && chain) is deep
expect p == q && p == [1]          // x == [...] elsewhere is a compile error [compare]: always false. Empty: len(x) == 0
expect [1] + [2] == [1, 2]
var m = {k: 1, "s": [2]}           // m.k is m["k"]; missing key: nil; insertion order (remove moves the last key into the gap)
expect m.zz == nil && m.remove("k") == 1 && m.has("s")
expect "abc"[1] == "b" && "abc".has("bc") && len("abc") == 3
var l = [3]
expect l.push(4).len() == 2 && l.pop() == 4
expect throws { l[1] }             // index 0..len-1 only, read or write
var s = 0
for i in 0..4 { s += i }           // also: list, map keys, str chars, fiber
expect s == 6
rows: for i in 0..3 { for j in 0..3 { if j > i { continue rows } if i == 2 { break rows } s += 1 } }
expect s == 9                      // name: for / name: while; break name, continue name
```

## Builtins

```
print(a, ...)            one or more values joined by spaces, then a newline
len(v)                   of a str, list or map
str(v)                   v as text
int(n)  floor(n)  sqrt(n)   int truncates toward 0 (numbers only); floor and sqrt take vectors too, each component
clock()                  seconds (monotonic)
sleep(s)                 seconds
random()                 in [0, 1)
seed(n)                  random() then repeats a fixed sequence (whole n; per isolate)
budget(n, f)             f() with at most n steps (loop iterations + calls), else [budget]; stepCount()
frameMark()              a frame ended (present() does this): wika --profile's per-frame series
profileCount(name, n)    adds n to a counter of wika --profile's, per frame and in all (nothing when not profiling)
profileRecord(map)       adds a record (a line of JSON, its own "type") to wika --profile's report
profileSite() -> str|nil where the code calling this file was called from ("file:line"), when profiling natively
fiber(fn(x) { ... })     f.resume()  f.send(v)  f.done()
channel(n)  cores()      see Isolates
run(path)  run({source, args, programArgs, env, cwd, input, timeout})   wika in a child process -> {code, out, err, timedOut}
                         args: wika's ("test", "--json"...); programArgs: the program's; env: names set in this one's
isa(v, C)                is v an instance of class C or a subclass of it (by name: one made before a reload counts)
typeOf(v)                "nil" "bool" "number" "string" "list" "map" "function" "class" "instance" "u64" "js value" ...
arity(f) -> [least, most]   how many arguments f takes (optional parameters: a range; ...rest: most is nil)
todo()                   placeholder body: throws "f() is not implemented yet"
time()                   seconds since 1970
json(v)  parseJson(s)    data <-> JSON text (nil is null)
explainCode(code) -> {code, rule, fix} | nil   an error or warning code's rule and fix, as wika explain gives them
env(name) -> str | nil   environment() -> {NAME: value} all of them ({} in wasm)
wikaPath() -> str | nil   the wika binary running this program (nil in wasm): exec([wikaPath(), "perf", f]) runs wika again
programPath() -> str   the file wika was given (wika test: the test file), absolute: files beside it
args() -> [str]   listDir(path) -> [str] | nil   the command line after the file (wika f.wika a --b: ["a", "--b"]; wika's own flags go before the file; a "--" right after it is dropped); a directory's entries, sorted
readFile(path) -> str | nil    writeFile(path, text)   appendFile(path, text)   (both make parent dirs; text: a str or a u8s)
fileInfo(path) -> {kind: "file" | "dir" | "other", size, modified} | nil   (links followed; modified: s since 1970)
makeDir(path)   (and its parents)   removeFile(path) -> bool   (a file or an empty dir; false: nothing there)
realPath(path) -> str | nil   (absolute, links resolved)   cwd() -> str
readLine() -> str | nil   the next line of stdin, without \n or \r\n; nil at the end (readFile("/dev/stdin"): all of it)
printErr(v)              as print(v) (one value), to stderr
exit(code)               end the program now with code 0..255 (output flushed); a test that exits fails
exec([argv...])  exec({cmd: [argv...], cwd, env, input, timeout}) -> {code, out, err, timedOut}
                         env: {NAME: value} the whole environment (else this program's); input: a str or a u8s
startProcess(cmd) -> pid   as exec's cmd (also group: true, a process group of its own), left running
readOutput(pid) -> {out, err} | nil   what it wrote since (waits for some); nil once it closed both
writeInput(pid, text) -> bool   to its stdin, when started with pipeInput: true (false once that is closed or gone)
closeInput(pid) -> bool   ends its piped stdin: it reads end of input
waitProcess(pid) -> {code, signal} | nil   waits for it to end: code (nil if a signal ended it), signal ("SIGTERM"...)
killProcess(pid, signal) -> bool   signal "SIGTERM" "SIGKILL" "SIGINT" ... or a number (0: is it there?); -pid: its group
processId() -> num   this program's pid
waitSignal(["SIGINT", "SIGTERM"]) -> name   the next of them to arrive; from the first call they no longer end the program
fetch(url)  fetch({url, method, headers, body, timeout, idleTimeout}) -> {status, body, headers}; failure: {status: 0, error}, no throw
                         body: a str or a u8s; the answer's body: a str of its bytes (u8s(r.body) for them)
                         timeout: s for the whole request (default 60); idleTimeout: fail after s with no bytes moving
                         (a server that answers only when done is idle while it works); native: TCP keepalive drops dead peers
execAll([cmd, ...])  fetchAll([req, ...])   run at once, results in order
httpListen(port)  httpListen({port, host}) -> port   serve HTTP (port 0: one free; host "127.0.0.1" unless given)
httpAccept(port) -> {id, method, url, path, query, headers, body} | nil   the next request (waits); nil once closed
                         path and query decoded; header names lower-case
httpRespond(id, res) -> bool   the whole response: res a str or a u8s (200), or {status, headers, body}; false: client gone
httpRespondPart(id, res) -> bool   a part, sent at once (chunked; the first has the status and headers); httpRespond ends it
httpClose(port)          stop listening (the port is free on return); its connections close
watchFiles(dir) -> w     fileChanges(w) -> [path, ...] | nil   the files changed under dir since (waits; nil once
                         unwatchFiles(w)); paths as dir + "/..."
spawn fetch(req)  (also fetchAll, exec, execAll, sleep, readLine, readOutput, waitProcess, waitSignal, httpAccept, fileChanges) -> a task: the call on a thread of its own (see Isolates)
                         time/json/parseJson/fetch/fetchAll/args/listDir/readFile/writeFile/removeFile also in wasm; the other host builtins are native only
l.push(v) -> l   l.pop() -> v   l.len()   l.slice(a, b)   l.join(sep) -> str
m.has(k)   m.remove(k) -> v   m.keys()   m.values()   m.len()
s.len()    s.has(sub)   s[i] -> 1-char str   s.find(sub) -> i | -1   s.slice(a, b)   s.split(sep)   s.trim()
s.byte(i) -> 0..255   char(code) -> str (UTF-8)   parseNum(s) -> num | nil   (indexes count bytes; slice excludes b, clamps)
window(w, h)   present() -> false once closed (once per frame, waits 1/60 s)
clear(rgb)   rect(x, y, w, h, rgb)   circle(x, y, r, rgb)     rgb = 0xRRGGBB, origin top-left
key(name) -> bool   "a".."z" "0".."9" space enter escape tab up down left right
mousex()   mousey()   mousedown() -> bool
touches() -> [{id, x, y}]   fingers down, in window pixels, oldest first (a page's; [] natively)
screensize() -> [w, h]   what a window could fill: a page's viewport (CSS pixels), natively the screen's free part; window(w, h) again resizes
f64s(n | list | buf)  f32s  u32s  i32s  u8s   packed numbers (64/32-bit float, 32-bit whole, byte), fixed length, outside the heap,
                         also types: b[i] (each store checked; f32 rounds), for x in b, len, slice(a, b), bytes(), fill(x), toList().
                         b.allEqual(): true if empty or every element compares equal to its first element.
                         b.fill(x, start?, end?): fill [start, end), clamped as in slice(). The default is the entire buffer.
                         b.fillStrided(x, start, end, stride): fill every stride-th element in that range, starting at
                         the clamped first index. The stride is a positive whole number.
                         b.fillPattern(buffer): repeat a buffer of the same type through b, preserving its element bits.
                         b.copyTo(dst, from, to, count): copy count elements to a buffer of the same type and return dst. Offsets are in elements. Copies preserve the original bits across overlapping ranges.
                         An overlapping pattern uses its original contents. The last repetition can be partial.
                         u8s(s): a str's bytes; b.text(): a str of b's bytes, as they are (no UTF-8 decoding)
                         b.as(u32s, at?, n?): shares the bytes as a little-endian view; at is an aligned byte offset
                         relative to b, and n is the number of elements (all remaining bytes when omitted).
                         An extern's ptr param gets the bytes. Sending a buffer invalidates its views on the sender.
vec2f(x, y)  vec3f  vec4f   vectors of 2/3/4 f32s, also types: values (immutable, == by value, typeOf "vec3f", printed
                         vec3f(1, 2, 3)); len(v) v[i] for x in v; v.x = e, v[i] += e on a var make it a new vector
                         (a declared vecNf, or untyped and made by vecNf(...); a field's v: write the whole one); f32s(v)
                         converts; vec3f(0) every component; vec4f(v.xyz, 1) joins numbers and
                         vectors; unpack4x8unorm(u32) -> vec4f of its bytes / 255; f32Bits(x) -> u32 (x as an f32, its bits) f32FromBits(u) countOneBits(u) countLeadingZeros(u) (32 for 0), WGSL's; v.x .y .z .w (.r .g .b .a), swizzles v.xy v.zyx -> new;
                         + - * / % elementwise on vectors (with one of its size or a number) and on f32s (same length) -> new; v.length() v.dot(w)
                         v.distance(w) v.normalize() v.cross(w)
f32x8(x)  f32x8(xs, i)    eight f32 lanes as an immutable value, also a type. Splat x or load eight elements from
                         an f32s starting at i. Arithmetic rounds each lane to f32 and v.sum() adds the lanes in order.
```

## Functions, classes

```wika
fn f() { var x = 0 var g = fn() { x += 1 } g() return x }
expect f() == 0                    // closures copy locals; share via list/map or globals
fn greet(name, greeting?: str) { return "{greeting ?? "hello"} {name}" }   // b? optional (trailing): nil when left out
expect greet("ann") == "hello ann" && greet("bo", "hi") == "hi bo" && arity(greet) == [1, 2]   // no defaults: ?? at the use
fn sum(...xs) { var s = 0 for x in xs { s += x } return s }   // ...xs (last): the arguments past the others, in a list
expect sum() == 0 && sum(1, 2) == 3 && sum(...[1, 2, 3]) == 6 && [0, ...[1, 2]] == [0, 1, 2]   // ... spreads a list in a call or list
class Shape { fn init(n) { self.n = n } fn area() { return 0 } }   // undeclared fields: made by assignment
class Sq : Shape {
  var n
  var samples: list<num> = []       // fresh per instance, before init; {} creates a fresh map
  var side: num = 1                // any declared field closes the class: declare all, inherited too
  fn init(s) { super.init("sq") self.side = s }
  override fn area() { return self.side * self.side }  // override required iff replacing
}
expect Sq(3).area() == 9
var area = Sq(2).area              // a method without a call: a function bound to its object (a new one each time)
expect area() == 4
var sq = Sq(1)
expect throws { sq.sid = 2 }      // in a fn, p: Sq or var p = Sq(1) makes p.sid a compile error
```

## Enums, match

```wika
enum Expr {
  Num(v: num)
  Add(a: Expr, b: Expr)
  Zero
}
fn eval(e: Expr): num {
  match e {                        // no else: an arm per variant, or a compile error [match]
    Num(v) { return v }
    Add(a, b) { return eval(a) + eval(b) }
    Zero { return 0 }
  }
}
expect eval(Expr.Add(Expr.Num(2), Expr.Zero)) == 2
expect Expr.Num(1) == Expr.Num(1)  // by value; prints as made: Expr.Num(1)
var e: Expr.Num = Expr.Num(3)      // Expr and Expr.Num are types; e.v reads a field
match e { Expr.Num(_) { } else { } }   // _ skips a field; Num alone binds none; else takes the rest
```

`match` is a statement. A value that is no variant of the enum raises [match]. On a number, arms are numbers and ranges: `match k { 0 { } 1, 2 { } 4..8 { } else { } }` (a..b excludes b; first arm holding k runs; no arm and no else: nothing runs; a number in two arms is [duplicate]); on a string, arms are plain strings: `match m { "GET" { } "POST", "PUT" { } else { } }`. On a variable whose declared type is a union of literals (`type Method = "GET" | "POST"`, `type Dir = 0 | 1 | 2 | 3`), a match with no else must hold each value, or a compile error names those missing [match]. Variants with no fields are single values. Adding a variant to a pub enum is a breaking change.

`class` and `enum` declarations are top level only. A nested `fn g(x) { ... }` declares a local closure that can call itself by name. `main()` runs after top level; `reload()` after each hot reload. Arity is checked. Overrides keep param count and types.

## Types, effects

```wika
fn half(n: num): num ! { return n / 2 }   // types: num str bool list map fn any Class T?
var lvl: num = 1                           // checked on every store
var x = "x" expect throws { half(x) }     // half("x") is a compile error [type]
type User = {name: str, age: num?}         // also A | B, "GET" 3 true nil, list<T>, map<K, V>; pub type
fn ages(us: list<User>): num ! { return us.len() }   // given u: User (or var u = C() in a fn), u.nmae is a compile error
var us = [{name: "a"}]
ages(us) expect throws { us.push(3) }      // us is list<User> from now on
effect Log { fn log(m: str) }
fn work() ! Log, clock { Log.log("hi") }   // ! = may only do these; bare ! = nothing; none = unchecked
var out = []
handle { work() print("p") } with Log.log(m) { out.push(m) } with print(t) { out.push(t) }
expect out == ["hi", "p"]
fn say() { print("x") }                    // declares nothing: runs under its caller's effects
fn bad() ! { say() }                       // fn bad() ! { print("x") } is a compile error [effect]
expect throws { bad() }
var h: u32 = 2166136261
h = (h ^ 97) * 16777619                    // u32 and i32 wrap (+ - * << >> & | ^; / truncates, x / 0 is x, x % 0 is 0)
expect h == 3826002220 && u32(-1.5) == 0 && i32(4294967295) == -1 && num(h) / 2 == 1913001110
fn bump(k: u32, n) { return k + n }        // an untyped side is checked to be a u32; a u32 + a num is a compile error [mix]
var x: f32 = 0.1                            // f32: rounded where stored (typed var, param, result, field), each + - * / % too
expect x * 3 == f32(0.3) && num(x) != 0.1 && f32(16777217) == 16777216   // (an f32 + a num: [mix])
var k: u64 = 14695981039346656037          // u64, i64: exact, as gpu fns' (+ - * wrap; / truncates; % floored for i64)
k = (k ^ 97) * 1099511628211               // a literal meeting one is exact past 2^53; a number stored as one converts
expect k == u64(12638187200555641996) && typeOf(k) == "u64" && k > 2 ** 63 && num(k) > 1e19
fn wide(h: u64) { return h + 1 }           // a u64 + a num: [mix]; an untyped number meeting a u64 raises (convert it)
fast fn dot(a: f64s, b: f64s): num { var s: num = 0 for i in 0..a.len() { s += a[i] * b[i] } return s }
expect dot(f64s(2), f64s(2)) == 0          // fast: its slow paths are compile errors (below)
```

Slow paths: in a function whose signature has a type, `wika check` and the LSP note what the compiler can't make fast (speculation may still): an untyped parameter or var [slow-untyped]; in a loop, a typed var or parameter given a value of unknown type, checked each time [slow-check], a call of a value or a method on a receiver of unknown class [slow-call], a list or map literal, a closure or an interpolation [slow-alloc]. std's are left out unless it is the file checked. `fast fn` (contextual; `pub fast fn` too) makes them compile errors, everywhere it is compiled.

A value whose type shows where it is written (a literal, `C(...)`, a typed var, param or field, a call with a declared result (a fn's, or a method's on a known class), `x` in `for x in` a `list<T>` (a `map<K, V>`'s keys), `xs[i]`, or a match-bound variant field) that the declared type can never take is a compile error, at a call of a fn, a constructor (its `init`) or a method of a known class; any other is checked when it runs. So is a number whose kind can never pass, there and at a typed var's store or a typed fn's result: an f32, a fraction or a literal out of range where a u32, i32, u64 or i64 goes, a u64 or i64 where a number goes [mix] (a num is checked when it runs: whole passes). A literal argument of a top-level fn or a constructor takes its parameter's type, as a typed var's value does (exact u64s, in list and shape literals too). A local or parameter declared `T?` that may still be nil is a compile error [nil] where it is used as a T: its field or method (not `x?.f`), an index, an operator (but `+` on a str?), or passed, returned or stored where a T is declared. A check rules nil out until it is assigned again: `if x != nil { }`, `if x == nil { return }`, `if x { }`, `x != nil && ...`, `x == nil || ...`, `x == nil ? d : ...`; so do `x ?? d` and assigning it a value that isn't nil. Contracts' clauses aren't checked, nor what a closure captures. On a known list or str, a member it lacks (`out.has(x)`, `s.length`) is a compile error naming the wika spelling. A list or map that passes `list<T>`/`map<K, V>` keeps that type for good: any later store into it, through any reference, throws unless it fits, and later checks of it cost nothing. A union or a failed check doesn't do this; `slice()` makes an unchecked copy. A number stored into such a list or map converts as at any boundary (a u64's made one, an f32's rounded); a list or map literal written where the type is converts too (`sum([1, 2])` for `sum(xs: list<u64>)`); any other list's numbers aren't u64s, and the check says how to make them (`lists.map(xs, u64)`). A float goes into a u32, i32, u64 or i64 place when whole (checked as it runs); an f32 or a fraction there is a compile error (`u32(x)` truncates). An untyped local in a fn, never assigned after its `var`, whose value is a u64 or i64 (`u64(x)`, a typed value, a call with a declared u64 or i64 result) is [mix] where it meets a number under an operator or goes where a num is declared, as it would raise when run. A shape is checked only when the value crosses the boundary, so a map can change after it passes; use a class to keep fields checked.

Effects: `io` (print, run, extern, graphics, files, env, exec, fetch) `clock` (clock, sleep, time) `random` `yield` `spawn` `chan` (every channel/task op), declared ones; json is pure. A handler's return is the op's result, no resumption. In a function that declares effects (outside its `handle` blocks), an operation it leaves out, or a call of a fn declaring one, is a compile error; anything else (an undeclared fn, a call through a value) is checked when it runs.

Determinism: numbers (`+ - * / %`, sqrt, floor, std/math) give the same bits on every platform. Code whose declared effects leave out `io`, `clock`, `spawn` and `chan` is deterministic, given `seed(n)` if it has `random`; supply the clock with `handle { } with clock() { }`. Steps count the same everywhere: `budget(n, f)` stops runaway code at the same step on every platform; a try inside f can't get past it; an inner budget gets at most what the outer has left.

## Errors, atomic, contracts

```wika
var acct = {a: 10}
try { atomic { acct.a -= 20 if acct.a < 0 { throw "low" } } } catch e { expect e == "low" }
expect acct.a == 10                // atomic rolls back heap/globals on throw; io inside is an error
class Acct {
  var bal = 0
  invariant self.bal >= 0
  fn take(n: num): num
    requires n <= self.bal
    ensures result == old(self.bal) - n
  { self.bal -= n return self.bal }
}
expect throws { Acct().take(1) }
```

Clauses: one per line, run effect-free and undone. `wika test` property-tests contracts with typed params (a class one is built by its `init` from random arguments), trying the numbers the function is written with (500 and 499, 501 for `<= 500`) first. `todo()` body = pending.

## Tests

```wika
test "t" {
  expect [1, {a: 2}] == [1, {a: 2}]
  expect throws { nil.x } == "nil has no field 'x'"
  expect prints { print(1) } == "1\n"
  expect allocs { [1] } <= 1
  expect steps { [1] } <= 1   // steps: each call and each loop iteration (budget())
  expect grows allocs { n -> [n] } like "1"   // or: expect grows { n -> ... } like "n log n"
}
```

## Fibers

```wika
var fb = fiber(fn(x) { while true { x += yield x } })   // yield from any call depth
expect fb.send(1) == 1 && fb.send(2) == 3 && !fb.done()  // send(v): v is yield's value; resume() sends nil
```

## Isolates

```
var t = spawn f(a, b)          // f (name, field or lambda) in a new isolate: own heap, copy of the globals
t.join() -> f's result         // re-raises f's error; t.done() -> bool
t.cancel()                     // stop it: join() then raises [cancelled]; an isolate raises at its next poll or wait
waitAny([t1, t2], s) -> t | nil  // the first done (earliest in the list); nil after s seconds (0 looks, nil: no limit)
var r = spawn fetch(req)       // a host builtin (fetch fetchAll exec execAll sleep): runs on a thread, no isolate
var c = channel(8)             // capacity required; channel(0): send waits for a receiver
c.send(v)  c.recv()  c.tryRecv() -> v | nil  c.close()  for v in c { }   // values are copied (sharing, cycles kept)
```
No shared objects. All waiting on each other: a deadlock error naming each wait (a wait on a background call, or one
with a time limit, ends by itself, so it doesn't count). The program doesn't wait for background calls. Seeded,
replayed or in wasm, a background call is made at `spawn`, and a time limit ends when nothing else can run. `send` in `atomic` waits for the
commit; `recv`/`join`/`spawn` there raise. Unjoined failures fail the program. Pool of `cores()` threads (`--threads n`); `wika test`
(and `--seed n`) runs them on one thread, interleaved by the seed (default 1): same seed, same run. Under `-w` a reload
stops all isolates, then each runs the new top level and `reload()`; all commit or all roll back. Wasm: wika.wasm has one
thread, always seeded (default 1); wika-mt.wasm (the threads build) has the pool, on workers, and reloads as natively;
in wika.wasm a reload waits for the isolates to end.
```
parallel for i in 0..n { out[i] = f(xs[i]) }   // the iterations on the pool's isolates; ends when all have
```
Same result as a plain `for`, every run: whole-number range; the body can't assign outside variables, `return` or
`break` (compile errors); a buffer it writes (`name[...] = ` in the body itself) it reaches only at `[i]`; what else it
reads from outside is a frozen copy (changing one raises, globals too); no effects. An error is the lowest failing
i's: "parallel for, at i = 7: ...". [parallel]
```
var cfg = freeze({sizes: [1, 2], name: "a"})   // a deep copy that never changes; isFrozen(cfg) -> true
cfg.sizes.push(3)                              // raises [frozen]; thaw(cfg) -> a copy you may change
```
Every isolate reads a frozen value in place: sending one (to `spawn`, `send`, a `parallel for`) passes a pointer,
however big. Lists, maps, instances, buffers, strings and closures freeze; a frozen value's parts already frozen are
shared, not copied. Not channels, tasks, fibers, js values, or a value that contains itself. A frozen value goes when
no isolate, message or other frozen value holds it; `frozenCount()` counts those alive (every isolate's). [frozen]
```
shared var hits = 0                 // top level: one variable for every isolate (other globals are copied)
atomic { hits += 1 }                // assigned only inside atomic; reads anywhere give the latest committed value
```
A shared var holds frozen values (assigning freezes a copy). An atomic block that uses shared vars is a transaction
across isolates: it reads one consistent snapshot, and commits only if no var it read changed meanwhile; otherwise it
is rolled back and runs again (the function's locals as they were), with no limit. Its first run sets a shared var; a
reload keeps its value. Not in a parallel for's body. [atomic]

## Modules, packages

- `import "x.wika"` (pub names global) or `as x` (`x.f`). Non-`pub` = file-private, free to change.
- `wika.pkg`: `name`, `version`, `root`, `dep <name> <dir>`, `js|wasm|c <name> <path>`, `js <name> <path> main` (in a browser it runs on the page's thread; other JS runs on the thread calling it). `import "<name>"`. Outside sees only root's `pub` + `pub import` re-exports. No cycles, no paths across packages.
- `.api` = public signatures, types, effects, contracts. Stale `.api` fails `wika test`. Editing one means you changed an interface: run `wika api`, commit it; breaking change needs a version bump.
- `extern fn hypot(num, num): num` (C natively, JS under wasm; performs io), `extern fn sin(num): num !` (bare `!`: pure), `extern mod fn f(any, fn): str` (a module in wika.pkg; one this build can't load (js/wasm natively, c in wasm) compiles to a stub whose call raises [host]). Types `num int long ptr str`, and for JS `any fn`.
- Hot reload keeps globals; a var reinitializes only if its line changed.

## Std

`import "std/<name>"` (no dep line; `as` to rename). Signatures, docs and contracts: `std/<name>/<name>.api`.

- `std/strings`: replace startsWith endsWith count repeat padStart padEnd upper lower lines words reverse isInt parseInt (an optional `-` and digits only; parseInt: nil otherwise)
- `std/image`: images in wika. `decode(bytes: u8s) -> Image | nil` (PNG: every color type and depth, Adam7; JPEG: baseline and progressive; else nil), Image {width, height, data: u8s RGBA}; `info(bytes)` (format and size from the header), `orientation(bytes)` (EXIF 1..8), `oriented(img, o)`, `fitInside(w, h, box, boxH?) -> [w, h]` (never larger), `resize(img, w, h)` (area-averaged down, bilinear up), `encodeJpeg(img, quality) -> u8s` (baseline 4:2:0, libjpeg's tables)
- `std/qr`: `encode(text, level?) -> [[bool]]` a QR code's modules (dark: true; byte mode, level "L" "M" "Q" "H", the smallest version 1..40, the standard mask; no quiet zone)
- `std/regex`: JavaScript's pattern syntax, matched by backtracking (in wika). `r = regex.compile(pattern, flags?)` (flags i m s u; a bad pattern throws `regex /p/: why`); `r.match(s, from?)` -> {start end text groups named spans} | nil (groups[0] the match; nil: a group that took no part); `r.matchAt(s, at)` `r.test(s)` `r.all(s)` `r.replace(s, with, count?)` (with: fn(m), or text where `$&` `$1` `$<name>` `$$` and, for before and after the match, `` $` `` `$'` fill in) `r.split(s, limit?)` (groups kept, as JS); `regex.escape(s)`. Byte indexes; ignoring case: ASCII and Latin-1; no `\p{}`
- `std/tools`: wika's report tools, in wika: `perf.report(profileText, {baseline, main}) -> {findings, hot, ...} | {error}`, `perf.render(r, asJson, here, source)` (wika perf's report), `profile.diff(a, b, asJson)` `profile.importCpuprofile(text)` -> {text} | {error} (wika profile diff and import); each runs as a program too (`wika std/tools/profile.wika -- diff a.prof b.prof`); `runs.mergeSamples(reports)`, and natively `runs.passes` `runs.ablate` `runs.causal` `runs.evidence` `runs.gpuAblate` (wika --passes, --ablate, --causal, --evidence, --gpu-ablate and wika perf's runs: wikaPath() again, per pass or what-if)
- `std/lists`: sort sortable sortBy map filter reduce find any all count indexOf contains reverse unique flatten range sum min max
- `std/math`: pow exp log log2 log10 cbrt hypot sin cos tan asin acos atan atan2 ceil trunc abs min max clamp sign fract round isNaN mix(a, b, t) smoothstep(lo, hi, x) pi e
- `std/js`: JavaScript's semantics over wika values, for code translated from TypeScript: truthy rem toInt32 toUint32 band bor bxor bnot shl shr ushr add typeof length string numberText toNumber; Error TypeError RangeError SyntaxError, thrown(v) caught(e) (JS throw/catch over wika errors); the Array/String/Object/Number methods by their JS names, receiver first (slice at indexOf includes concat join push pop shift unshift splice reverse fill sort map filter forEach find findIndex some every reduce flat flatMap from entries, charAt charCodeAt codePointAt startsWith substring split padStart replace replaceAll trim, keys values assign fromEntries, isInteger parseFloat parseInt toFixed toString), round max min, stringify parse (JSON's), Map and Set (insertion order kept through deletes; size a field). Promise (then catch_ finally; promiseResolve promiseReject promiseAll promiseAllSettled promiseRace promiseAny), async(body)/await(v) (an async body runs in a fiber; await yields it until v settles; outside one, it runs the loop), setTimeout setInterval clearTimeout clearInterval queueMicrotask, runEvents() (the event loop in Node's order, fetches included; a translated module's main() calls it); fetch_ (JS fetch: spawn fetch, waitAny, cancel on abort) Response Headers URL URLSearchParams AbortController AbortSignal (abortSignalTimeout abortSignalAny) encodeURIComponent decodeURIComponent; fcall(f, ...args) (a call dropping the arguments past f's). Callbacks get as many of (value, index, list) as they take. Strings index by bytes
- `std/reactive`: signal(v) (.get .set .update .peek) effect computed batch untrack onCleanup root — effects rerun when a signal read on their last run changes
- `std/ui` (DOM calls: wasm; natively it imports and its pure fns run, DOM calls raise [host]): el(tag, props, kids) mount(sel|node, view) each(items, key, view) field(sig, props) check(sig, label, props) button(label, f) style(css) find htmlOf trigger; a fn child/prop stays current; `on<event>` props: handlers given {type, value, checked, key, x, y (from the element), clientX, clientY, button, ctrl, shift, alt, meta}; `{class: "x"}` (a keyword works as a key and after `.`)
- `std/gpu` (native over Dawn, `python3 build.py gpu` once; in a browser over its WebGPU, both builds; not under Node): WebGPU over Dawn, WGSL shaders (in a "..." string: `\{` for `{`). `window(w, h)` then `g = gpu.open(nil)`, or `gpu.open({headless: true, width, height})`; `L = gpu.layout({pos: "vec2f", c: "f32"})` (f32 vec2f vec3f vec4f mat4x4f), `L.pack(maps, asStruct) -> f32s`; `g.vertices(buf)` `g.storage(buf)` `g.uniform(L).set(map)`; `g.render({shader, vertex: "vs", fragment: "fs", layout: L, bind: [bufs], draw: "points", depth: true})` (depth: nearer z in 0..1 wins) `g.compute({shader, entry: "main", bind, size: 64})`; `g.run(p, n)`; `while present() { g.frame(0xRRGGBB).draw(p, buf | nil, count) }`; `buf.read(nil) -> f32s` `buf.write(b)` `g.pixels() -> u8s` (headless); `.free()`. Shaders in wika: `gpu fn f(uv: vec2f, t: f32): vec4f { ... }` runs on the CPU (in f32, u32 + - * wrapping and / whole, u32() of an f32 truncating, as on the GPU; GPU built-ins like sin may differ by an ulp; literals alone fold in double; `x ** 2` (3, 4) is x * x, other powers pow, NaN for x < 0; a result returned on every path) and on the GPU via `g.map(f, f32s | storageBuf, [args])` (`f(x: T, ...): T`, T f32/vec2f/vec4f, in place) or `g.frame(rgb).paint(f, [args])` (`f(uv: vec2f, ...): vec4f`, uv (0,0) top left to (1,1)); `wgsl(f) -> {wgsl, entry, name, names, types, result}` (entry: `stem_name`, stem the file's name; structs keep theirs); `wgsl([f, g]) -> {wgsl, entries}`: several in one shader, what they share declared once. Entry points: `gpu vertex fn vs(v: VertexIn): S` (VertexIn {index, instance: u32}; S a struct with position: vec4f, and numbers and vectors for the fragments, ints flat; a field `linear<T>` `flat<T>` `centroid<T>` `sample<T>` (nestable) or `position: invariant<vec4f>`, T on the CPU; also a struct of numbers and vectors, its vertex's values from draw()'s buffer, packed tight, wgsl(f).attributes their formats), `gpu fragment fn fs(o: S, f: FragmentIn): vec4f` (FragmentIn {coord: vec4f, front: bool}; either param or both; or a u32 (an r32uint target's); or a struct of colors (vec4f, or u32 for an r32uint target) and depth: f32; `discard`, which on the CPU returns nil; `math.dpdx dpdy fwidth` (+`Fine`, `Coarse`) a fragment's derivatives: `gpuQuad(fs, [4 lanes' args])` runs one on (x,y) (x+1,y) (x,y+1) (x+1,y+1) -> 4 results (nil: discarded; such a lane runs on as a helper, setting nothing), Fine exact, CPU Coarse the quad's first, a lane missing a derivative another calls an error; 0 when called alone, an error in a vertex or compute fn; o.position unreadable: coord), `gpu compute(x[, y[, z]]) fn c(id: ComputeIn)` (ComputeIn {x, y, z, local: u32}; returns nothing); wgsl(f) adds {stage, main (its WGSL entry point), varyings (S's name), size}; `g.render({vertex: vs, fragment: fs})`, `g.compute({entry: c})` (shader: WGSL put before theirs). Groups: `type G = {u: uniform<T>, s: storage<T>, l: storage<list<T>>}` (T numbers, vectors, matrices, structs of them; a type is all values or all resources), a gpu fn's parameter (once each): `g.u.f`, `g.l[i]`, `g.l.len()` (u32), set `g.s = e` `g.l[i] = e` `g.l[i].f.x += e` (storage, not in a vertex fn), passed on to gpu fns (WGSL: module-scope `@group(n) @binding(i) var<...> G_name`, read_write if a fn sets it, not a parameter); wgsl(f) and wgsl([fs]) add groups: [{name, resources: [{name, type}]}] (type uniform, read-only-storage, storage; group n the n-th as the roots take them; a vertex fn reading what another sets is an error); `g.group({name: buffer})`, `g.render/compute({..., groups: [...]})` (explicit layouts, each group's, shared), `p.groups = [...]`; on the CPU a group is a map of the values, set in place (a storage number or vector in the map, a value), or of a resource's bytes as the GPU reads them (an f32s, u32s, i32s or u8s, WGSL's layout, read and set in place): `gpuPack(f, "G.r", value) -> u8s` (f a gpu fn taking G, or calling one that does; a storage list's value a list), `gpuUnpack(f, "G.r", bytes)`, `g.uniformOf(bytes)`; a group's `texture2d` `texture2d<unfilterable>` `texture2d<u32>` `sampler` `sampler<nonfiltering>` (types texture-float, texture-unfilterable, texture-uint, sampler-filtering, sampler-nonfiltering; a texture2d<u32> an r32uint texture, read only with load(), which returns a u32, width, height and levels): `t.sample(s, uv)` `t.sampleBias(s, uv, b)` (fragment only) `t.sampleLevel(s, uv, l)` `t.sampleGrad(s, uv, ddx, ddy)` -> vec4f, `t.load(x, y, level)` (u32s) -> vec4f, `t.width(l)` `t.height(l)` `t.levels()` -> u32, never copied; on the CPU an image `gpu.image({width, height, format, data | levels: [bytes]})` -> {width, height, format, levels} (rgba8unorm rgba8unorm-srgb bgra8unorm bgra8unorm-srgb r8unorm rg8unorm r16float rg16float rgba16float r32float rg32float rgba32float r32uint, decoded as WebGPU's) and a sampler map {filter | mag min: nearest linear, mipmap, address | addressU addressV: clamp repeat mirror, lodMin, lodMax}, sample() alone at level 0, in gpuQuad from its derivatives; `g.texture(image | {width, height, format, mips})` (`.write(data, level)` `.read(level, into | nil)` `.image()`; depth32float drawn, not written), `g.sampler(map)`, both in `g.group`; `g.pass({target: tex | targets: [texs], depth: depth32float tex | nil, clear: rgb | keep: true}) -> Frame`: draws into the textures' level 0 until the next g.frame/g.pass (drawing on an earlier one an error), a fragment fn's colors (wgsl(f).colors, "" for a lone vec4f; wgsl(f).colorTypes vec4f or u32) a target each (a u32 an r32uint target's, which clears to 0 and doesn't blend), the pipeline made again per set of target formats; `gpuDraw({vertex, fragment, count, instances: 1, lanes: 64, vertices: list | bytes, groups: list | {Type: values}, consts, draw: triangles | strip, depth, blend, width, height, targets: [formats], clear: rgb | into: picture}) -> {width, height, colors: [images], depth: f32s}` the draw on the CPU (clip 0 <= z <= w, 1/256-pixel snapping, top-left rule, perspective-correct varyings, linear/flat, quads when fs takes derivatives, depth less, source-over blend, unorm colors clamped first; no vertex and fragment: the cleared picture); `g.record(true)` (buffers, uniforms and image textures keep their CPU contents; each frame's draws kept) and `g.replay() -> picture`; a group none of a shader's fns uses isn't bound; a parameter `k: const<T>` (T bool u32 i32 f32; a plain parameter on the CPU; never assigned; a call passes it literals, const parameters and gpu var numbers with ! - + * & | ^ << >>, comparisons, && || ?:): `wgslFor(f | [fs], {k: value}) -> wgsl's` each fn copied for its values (WGSL name `stem_f__t_3`: t/f, n for minus, x and f32 bits), what they rule out dropped (if branches, ?: sides, && || rests, match arms; and the resources only they used), `wgsl(f)` of an entry with consts an error, `g.render/compute({..., consts: {k: value}})`; an entry point's parameter `p: immediate<T>` (T numbers, vectors, matrices, a struct of them; one, read by every stage of its pipeline, one T for all; a plain T on the CPU): WGSL `var<immediate>` (wgsl(f) adds immediate: T's WGSL name, immediateSize: bytes), `pipe.immediates = value` before each draw or run, the device's immediates when it has them and T fits (`g.immMax`), else a uniform after its groups at a dynamic offset (`gpu.open({immediates: false})` always), `gpuDraw({..., immediates})`, `gpuPack(f, "immediate", v)`; a storage resource's (or workgroup memory's) `atomic<u32>`/`atomic<i32>` (alone, a struct's field, a list's elements; never copied, a param, a result or in a uniform; read_write, so no vertex fn): `a.load()` `a.store(v)` `a.add(v)` `sub max min and or xor exchange` (each returns the value before), `var r = a.compareExchange(cmp, v)` (a var's value; r.old, r.exchanged), WGSL's atomicAdd(&a, v)...; on the CPU a number, one invocation at a time; `f16`, `vec2h` `vec3h` `vec4h` (WGSL's with `enable f16;` in wgsl(f).enables; on the CPU a number and a vecNh, each operation rounded to an f16; `f16(x)` `vec2h(...)` round; an f16 meets literals and whole numbers as an f16, an f32 as an f32; an f32 where an f16 is wanted rounds; `vec3h(v)` `vec3f(h)` convert; 2 bytes in a buffer, vec3h 6 aligned to 8; no f16 matrices, derivatives or vertex attributes; literals `1.5h`; `g.f16`); a compute fn's group of `workgroup<T>` / `workgroup<list<T>, n>` (T numbers, vectors, matrices, atomics, structs; never bound, zeroed per workgroup; WGSL `var<workgroup> G_name`; a group holds only these; not in a vertex or fragment fn), `workgroupBarrier()` `storageBarrier()` (statements), `subgroupAdd Mul Min Max And Or Xor ExclusiveAdd InclusiveAdd ExclusiveMul InclusiveMul All Any Elect Broadcast BroadcastFirst Shuffle ShuffleXor ShuffleUp ShuffleDown` and `s: SubgroupIn` ({id, size: u32}) (compute only; `wgsl(f).enables` "enable subgroups;\n", which std/gpu puts first, each a fn `wika_sg_<op>_<type>` calling WGSL's; `g.subgroups` [min, max], or nil (or `gpu.open({subgroups: false})`): then `wgsl(f).emulated`, the same in workgroup memory and barriers, subgroups of 32 by local index, sums and scans in their order from 0 as gpuDispatch's, `g.f16`), all in uniform control flow; `gpuDispatch(f, {workgroups: n | [x, y, z], groups: list | {Type: values}, consts, immediates, subgroupSize: 32, lanes: 64, threads})` runs a compute fn's workgroups on the CPU (eligible kernels run through the optimizing compiler, including independent worker ranges and workgroup replay at barriers or subgroup operations. `lanes` sets the fallback batch width and the width used to snapshot overlapping views in single-store kernels; `lanes: 1` uses the single-invocation evaluator. natively and in wika-mt.wasm, the workgroups spread over `threads` threads (the cores unless given, fewer for a small dispatch; 1 one thread; in wika.wasm one; threads started once and kept, a web worker each in a browser), a range of them each, each with workgroup memory of its own, atomics at once on the bytes, the same bits as one thread but for the order atomics come in (a value an atomic returns); only where every resource of its groups is bytes (an f32s, u32s, i32s or u8s), else one thread; an error on one raised as one thread raises it; gpuDraw's vertices and fragments the same, but in quads), each invocation's ComputeIn and SubgroupIn (subgroups by local index), meeting at barriers and subgroup ops (one met by some invocations and not others an error, which the compiler's uniformity check rules out first); a gpu fn's parameter or var `k: uniform<T>` (a plain T on the CPU; not an entry point's): the same for every invocation, checked, as barriers, subgroup ops and a fragment's derivatives and implicit-level samples are checked to be in uniform control flow [gpu-uniformity]; `wgsl(f).notes` [{line, code, message, severity: warning | note, file}] what may cost, as wika check says it (gpu-gather gpu-divergence gpu-contention gpu-wide gpu-serial gpu-emulated gpu-num); called alone, a workgroup and subgroup of one; std/mesh (`import "std/mesh" as mesh`): `mesh.meshlets({positions: f32s, indices: u32s (nil: in order), maxVertices: 64 (3..256), maxTriangles: 124 (1..256), coneWeight: 0.25 (0..1: nearer normals weighed against nearer middles), prefer: cull | build (build: the triangles in their order, quickly, a meshlet ending at its limits or where they turn past 45 degrees from its first's)})` -> {kind: meshlets, count, triangleCount, meshlets: u32s (4 each: vertexOffset, triangleOffset, vertexCount, triangleCount), vertices: u32s (the mesh's indices), triangles: u32s (a word each, its corners' indices into its meshlet's vertices a byte each, a | b << 8 | c << 16, winding kept), bounds: f32s (16 each: center.xyz, radius, cone axis.xyz, cutoff, lo.xyz, 0, hi.xyz, 0), source: u32s (each triangle's in the mesh), positions, maxVertices, maxTriangles, serial} (each grown from a triangle by those sharing its vertices, fewest new vertices then nearest its middle; none beside it: the nearest anywhere), a gpu fn's group `m: mesh.Meshlets` ({meshlets, vertices, triangles: storage<list<u32>>, bounds: storage<list<f32>>}; on the CPU the result as it is): `mesh.meshlet(m, i)` -> mesh.Meshlet {vertexOffset, triangleOffset, vertexCount, triangleCount: u32}, `mesh.corner(m, i, t, k)` -> the mesh's vertex, `mesh.sphere(m, i)` -> vec4f (center, radius), `mesh.backfacing(m, i, eye)` -> bool (every triangle's corners clockwise seen from eye: dot(center - eye, axis) >= cutoff * |center - eye| + radius; cutoff 1 when its normals spread past a half sphere); culling: `gpu compute(64) fn mesh.cull(c, m: Meshlets, o: mesh.Culled, v: immediate<mesh.View>)` (an invocation a meshlet; View {clip: mat4x4f (object to clip), eye: vec3f (object space), cones: u32 (1: cull those facing away)}; Culled {draw: storage<list<atomic<u32>>> (a draw's 4 words, written [0, 1, 0, 0] before; its vertex count added to), drawn: storage<list<u32>> (triangleCount words; meshlet << 8 | triangle each, in no set order)}), one atomic add a subgroup (emulated where the device has none); `mesh.keep(o, i, triangles)` for a compute fn culling its own way: meshlet i's first triangles (0: culled) onto o, called once by every invocation in uniform control flow, `mesh.visible(m, i, view)` `mesh.inView(clip, sphere)` (Gribb and Hartmann's planes, z 0..w), `mesh.drawn(m, d: mesh.Drawn ({drawn}), vertexIndex)` -> mesh.Corner {meshlet, triangle, vertex} for a vertex fn of a drawIndirect of draw; std/rays (`import "std/rays" as rays`): a gpu fn's group `s: rays.RayScene` ({words: storage<list<u32>>}, a scene's words; on the CPU {words: u32s}, rays.scene's s.words): `rays.trace(s, ray, mask)` -> rays.RayHit {hit: bool, t, u, v: f32, front: bool, instance, id, tri, cluster, local: u32, normal: vec3f} (the nearest of the instances whose mask shares a bit with mask, 0xff all; a miss: t tmax, the rest 0; a triangle's: front its corners counter-clockwise seen from the ray, in its geometry's space, tri its index there, cluster its cluster's index in the geometry (0 for one of triangles alone) and local its index there (tri alone), normal cross(b - a, c - a) placed; a voxel's: where the ray enters its cube from outside, u and v across the side it enters by, tri its value, front true, normal that side's; normal in the world, length 1), `rays.occluded(s, ray, mask)` -> bool (the first found), `rays.traceOnly` `rays.occludedOnly(s, ray, mask, kinds: const<u32>)` walking only those kinds (rays.TRIANGLES, rays.VOXELS, rays.ALL bits; others passed by; a smaller shader); rays.Ray {origin, dir: vec3f, tmin, tmax: f32} (t from max(tmin, 0), dir not normalized); gpu fns walking the words, the GPU's and the CPU's the same (WGSL `RayScene_words`, a read-only storage buffer); `rays.geometry(tris | {triangles: tris | positions: f32s, indices: u32s | clusters: [rays.cluster's] | meshlets: std/mesh's, prefer: trace | build, structure: bvh})` -> {kind: triangles, structure: bvh, words: u32s, triangles, nodes, clusters, serial} (a BLAS; tris [a, b, c] or {a, b, c} of vec3fs; clusters: a hit's tri its index across them, in order; meshlets: each a cluster (at most 256 triangles), a hit's cluster its meshlet, local its triangle there, tri the mesh's (source's)), `rays.geometry({voxels: {size: 2^k <= 1024, cells: u8s | u32s (size^3, x fastest, 0 empty) | points: u32s (x, y, z, value each)}, structure: svo})` -> {kind: voxels, structure: svo, voxels, nodes, ...} (a voxel a cube from x, y, z to each + 1; 8 the same gathered into one), `rays.cluster(tris | {...})` (at most 256 triangles; kind cluster: only rays.geometry's clusters take it), `rays.scene(tris | {instances: [{geometry, transform: mat4x4f (affine), mask: 0..255, id: < 2^24}], prefer})` -> {words, instances, geometries, triangles, voxels, nodes, kinds, key, top} (a TLAS; kinds: of its geometries, "triangles voxels"; each geometry once; key and top: the same for a scene of the same geometries), `g.scene(s)` -> the group of a rays.RayScene (`.set(s)`: only its instances and top sent when key is the same); `rays.build(runner, tris | {triangles | positions, indices} | {voxels})` -> a geometry built by std/rays' gpu compute fns, its words on the runner's: `g.runner()` the GPU's (words nil; header: its first 12 words, size: its words, buffer: the g.storage holding them, which g.scene copies in on the GPU, scene's fills), `rays.cpu()` gpuDispatch's (words: u32s, the same); voxels as rays.geometry's word for word, triangles in a linear BVH (Morton codes, a leaf each); a runner: zeros(words) upload(data) read(b, at, n) write(b, at, u32s) run(name, f, n, groups, args) free(b) local(b), each kernel's invocation c.x + c.y * Args.stride (a 2D grid past 65535 workgroups); `g.dispatch(p, [x, y, z])` workgroups; `g.zeros(bytes)` a storage buffer of zeros (a storage buffer may also hold a draw's words); `frame.drawIndirect(p, buf | nil, args, at)` draws as many vertices and instances as args (a storage buffer) holds at byte at: {vertices, instances, first vertex, first instance} u32s, as a compute fn may have written them (not replayed); `buf.copyTo(dst, from, to, bytes)` on the GPU; a group's `t: table<texture2d, n>` (or `<texture2d<unfilterable>, n>`, n 1..1024; one per group, one per pipeline; no binding of its group; wgsl groups' type table-float/table-unfilterable with size, wgsl(f).tableOps): `t[i].sample(s, uv)` and the other methods, i a u32, its WGSL `wika_table_<method>(i, ...)` (a sample's sampler in the name: `wika_table_sample__G_s(i, uv)`), helpers std/gpu writes for the device: `getResource<texture_2d<f32>>(i)` where `gpu.open({bindless: true})` found resource tables (`g.tables`, render pipelines), else a group of n + 1 textures after the pipeline's groups and a switch (with the pipeline's other textures at most `g.sampledMax`, the device's textures a stage, else an error) (sample/sampleBias: textureSampleGrad of dpdx/dpdy taken first); `g.group({t: [textures]})`; past its textures (and on the CPU, a list of images) an opaque black 1 x 1; wgsl([fs]) and wgslFor([fs], ..) add fns: each one's wgsl(f) info; wgsl's results have lines: each WGSL line's wika source ("path:line, in gpu fn f", nil for what the translation adds), and std/gpu adds it to a WGSL compile error's L:C; a call of a gpu fn is a statement too (its result unused); an assignment's index calls no gpu fn. A gpu fn's parameters (all typed) and result are f32 (`num` there is f32: a note, gpu-num, which `wika check --fix file.wika` renames; `f32` means the same in plain code), u32, i32, bool, vec2f, vec3f, vec4f, mat2x2f, mat3x3f, mat4x4f, or a struct (its file's `type P = {a: vec3f, b: f32}`, or `x.P` of a file it imports as x, fields in order, made by `{a: v, b: 1}` where the type is known: return, typed var, argument, field); its body: var (`var k: u32 = ...`), assignment, `match` on a u32 (a WGSL switch; no break/continue in its arms; ranges listed out, at most 256), `v.x = e` / `v.x += e` / `v[i] = e` on a local vector (a new vector on the CPU, as in plain code), `;` between statements, if/else (bool conditions), while, for i in a..b (i a u32 or i32 if a bound is, else f32; over literal bounds, whole, i meets a u32 or i32 as a literal does), return, break, continue, operators (`& | ^ << >>` on u32s; a u32's and an i32's + - * / % are theirs (wrapping; / whole), as in plain fns; a u32 or i32 meeting an f32 is a compile error [mix] (`f32(k) * x`, or `u32(x)`, which truncates), whole literals and `c ? 1 : 0` adapting; an f32 where a u32 is wanted is u32(), truncating; `u32(x)` `i32(x)` `f32(x)` convert), `v.x`/swizzles, `m[i]` columns, struct fields, `m * v`, `v * m`, `m * m`, `m * k` (a CPU matrix is an immutable value with indexed columns), calls of gpu fns of its file and of files and packages it imports (`x.f(...)`; their WGSL comes along), sqrt floor int vec2f/3f/4f (and their shorthands) mat2x2f/3x3f/4x4f (columns) unpack4x8unorm f32Bits f32FromBits countOneBits countLeadingZeros, math.mix math.smoothstep math.fract, std/math's (sin cos ... clamp, math.pi), `v.length() v.dot(w) v.distance(w) v.normalize() v.cross(w)`, and its file's (or an import's, `x.T`) `gpu var T: list<list<u32>> = [[1, 2], [3, 4]]` (a number or rectangular table, written out; frozen, never assigned; indexed `T[i][j]`); no strings, lists, maps, lambdas, other globals (pass as params), recursion, vector comparisons, `+` on matrices, `?:` on matrices or structs, or setting a struct's field (`s = {...}`) [gpu]. `u64` (0..2^64-1) and `i64` (-2^63..2^63-1) types everywhere (a whole number on the CPU; in a gpu fn two words, WGSL vec2u and wika_int64's fns: + - * wrapping, / % whole (i64 / toward zero, % floored; x / 0 x, x % 0 0), & | ^, << >> by 0..63, comparisons, -x; meeting u32s (i64: i32s) and whole literals widened; float conversions truncate toward zero and saturate when converting to a whole number, and round to nearest when converting to f32; a u32 of one its low word; 8 bytes aligned to 8; no f16s, ** or std/math; `atomic<u64>` `atomic<i64>` WGSL array<atomic<u32>, 2> (@align(8) in a struct): load, store, add, sub, and, or, xor, the changes statements, add/sub carrying low to high, exact once all are done; no min, max, exchange); `u32` is a type everywhere: a whole number 0..2^32-1, and `i32` -2^31..2^31-1 (in a gpu fn: + - * % & | ^ << >> stay i32, wrapping, % floored, >> signed; abs min max clamp sign of i32s are i32; no mixing with u32; match on it); a gpu fn's local list: `var a = [1, 2]` / `var a: list<u32> = [...]` / `f32s(n)` `u32s(n)` `i32s(n)` (zeros, n written out, at most 65536): WGSL's array<T, n>, read `a[i]` `a.len()`, set `a[i] = e`, never copied, passed or returned; `mat2x2f`, `mat3x3f` and `mat4x4f` are immutable matrix values. `m[i]` reads a column and `m[i] = col` on a matrix variable replaces the matrix
- CPU shader profiling is available through `gpuDraw({..., profile: true})` and `gpuDispatch(f, {..., profile: true})`. Draws accept `first` and `firstInstance`. See [GPU profiling](profile.md).
- `state x = v` (top level) / `state f` (class field): a signal read as `x`, set by `x = v`/`x += v`. `view V(a) { ... }`: fn returning nodes; body: `row .c .on: cond attr: v { text "x{y}" button "b" on click { ... } check "l" bind: s  if c { } else { }  for t in ts key t.id { Row(t) } }`; holes stay current. `mount(V)`: into #ui or body, with the theme. Tags: any HTML or SVG, row column text field check link (`link to: "/p" "Text"`). A call on its own line is a child; `state` in a view or fn is its own (a reload keeps it: by fn and name, in the order made; the dev page lists each state live: `x`, `View.x`, `View.x#2`; std/reactive: watch(fn(name, s, gone))); `state x = e` uses e if it's a signal. std/ui: `load(url|fn)` -> data() error() loading() reload(); every(s, f) after(s, f); path() go(p) at("/x/:id"); persist(key, v); lineChart barChart sparkline svg; form(values, rules) -> at(name) submit(f) valid() values() reset() (tags field/choice/area show errors); `dialog bind: s`; notify(text); rows(items, height, view, props); `table rows: l columns: [{key label num value show}] search: q on pick { e }` (ui.table: sorts by heading); `tabs bind: s { tab "A" { } }` (ui.tabs); `menu "M" { button ... }` (ui.menu, a popover); `files bind: s accept: "image/*" multiple: true { }` (chosen or dropped: s = [{name size type file}]); readText(f) readUrl(f) upload(url, f|{k: f}) -> Task: data() error() loading() progress() stop(); preview(f); size(bytes). An attribute's value may be `fn(x) { ... }`

```wika
import "std/lists"
import "std/strings"
import "std/js"
import "std/regex"
expect lists.sort([3, 1, 2]) == [1, 2, 3]
expect js.rem(-7, 3) == -1 && js.sort([10, 9, 1]) == [1, 10, 9] && js.toFixed(0.125, 2) == "0.13"
expect strings.replace("a-b", "-", "+") == "a+b"
expect regex.compile("(\\d+)-(\\d+)").replace("1-2 3-4", "$2-$1") == "2-1 4-3"
```

## Working on wika code

- Find code with `wika map --pub`; in a big program, follow its note: name what to see (`wika map f.wika world Hero.attack`). Read a package's `.api`, not its source, to use it.
- Type and declare effects on `pub` functions (`wika map --effects f.wika file.wika`: `does io` is `! io`); keep `pub` small (private code is free to change).
- Contract first: signature, `requires`/`ensures` (one per line), `todo()` body; then tests; then the body.
- Errors end with a stable code (`index 3 out of range (len 1) [index]`); key on the code, not the wording. A caught error is the message alone.
- Before editing a declaration you read earlier, check its `wika map --json` hash is unchanged.
- Before finishing: `wika test` passes. If an `.api` changed, you changed an interface: `wika api`, commit the `.api`, bump the version if something was removed or changed.
