# Wika

A small class-based language written in C++23 with no third-party libraries. A single-pass compiler turns source straight into arm64 machine code, with no AST and no bytecode. With `-w`, the running process is **hot-reloaded by patching its own machine code in place**; it never loads a DLL or dylib. The same compiler can instead emit **WebAssembly**, running in Node or a browser and hot-reloading by swapping function-table entries (see [WebAssembly](#webassembly)).

```sh
python3 build.py               # -> build/wika   (clang++ -std=c++23 -O2, files in parallel, only what changed; no cmake)
python3 build.py gpu           # Dawn (a pinned prebuilt release, downloaded once) and build/libwikagpu.dylib, for std/gpu
python3 build.py install       # build, then link ~/.local/bin/wika (or a directory given) to build/wika
python3 build.py test          # language tests, tests/specs/*.wika via `wika test`, live hot-reload scenarios
python3 build.py test contracts # only the tests whose name contains a word given (all run in parallel, ~7s in all)
python3 build.py test --debug  # same, under ASan/UBSan
python3 build.py fuzz 1000     # mutate the tests; any crash or sanitizer report fails
build/wika bench/run.wika        # wika (native and wasm) against the same kernels in C (clang -O2) -> bench/results.md
python3 bench/web/run.py       # std/ui against React, Solid and plain DOM in Chrome (npm install there first) -> bench/web/results.md
build/wika file.wika             # run
build/wika test file.wika        # run its `test` blocks (--json: one JSON object per line; --filter text; --timeout s)
build/wika test --changed f.wika # rerun only the tests an edit can affect; the rest are cached passes
build/wika test --shard 2/4 f.wika # every 4th test, from the 2nd: one of 4 machines' share
build/wika test --changed --cache https://cache.example/wika f.wika # passes CI recorded count here too
build/wika -w file.wika          # run and hot-reload on save (file and its imports); type lines to run them inside it
build/wika init [dir]           # a new package: wika.pkg, <dir>.wika (main and a test), its .api, .gitignore
build/wika api file.wika         # write each imported file's .api (its pub declarations); `wika test` checks them
build/wika map file.wika [name...] # every package, file and declaration the program uses, with line ranges, in 64k tokens (--effects: what each fn does)
build/wika fmt file.wika         # format files in place (directories recurse); --check lists files that need formatting
build/wika lsp                  # language server for editors, over stdio
build/wika explain [code]       # an error code's rule and fix ([index], [requires], ...; no code: all of them)
build/wika --record log f.wika   # run, writing down what clock, random, input, files... returned; --replay log: run it again from that
build/wika --profile out f.wika  # run, counting each function's calls, loop iterations and allocations exactly (--pass samples: time; docs/profile.md)
build/wika --asm file.wika       # disassemble the generated code (uses clang + otool)
build/wika                      # REPL
python3 build.py wasm          # -> build/wika.wasm (compiler + runtime for WebAssembly)
python3 build.py test --wasm   # the same tests, run under Node
node web/run.mjs [-w] file.wika # run on WebAssembly in Node (same flags; no file: REPL)
build/wika serve                # browser: http://localhost:8000/?file=examples/paddle.wika
```

Requires an arm64 machine: macOS on Apple silicon, or Linux (clang, libc++ and lld; `tools/linux/Dockerfile` is one,
and on Linux `window()` raises). x86_64 is in progress: [docs/x86-64.md](docs/x86-64.md).

`wika fmt` defaults to the current directory. Use `wika fmt --stdin` to format text on standard input and print the result.
The formatter normalizes spacing and two-space indentation while preserving line breaks between tokens, comments, and string literals.

Agents: [docs/spec.md](docs/spec.md) is the whole language in about 6 KB; every example in it runs as a test. Run `wika check main.wika` before the tests: it runs nothing, and it lists every compile-time error at once (a call that can never pass [mix] or [arity], a `T?` used as a T before a check [nil], a match missing an arm [match]), each naming its fix.

## Editor support

Configure Zed or another LSP client to launch `wika lsp` over stdio for `.wika` files. Use the absolute path to `build/wika` if `wika` is outside the editor's PATH.

The server checks open buffers as you edit and save, resolves imports against unsaved buffers and disk, and shows an imported file's errors at the import site. Hover shows declaration signatures and declared types, or an error's `wika explain` rule and fix. Go to Definition follows imports into application and `std/` files. Find References and Rename include the checked program and its open importers. Rename checks for binding collisions and protects standard-library declarations. The server also supplies outlines, completion, and formatting.

The native CLI exposes the editor checker through `wika check main.wika`. It checks the entry and imported sources without executing top-level code. It also prints gpu fns' performance warnings and notes (a gather through a varying index, divergent branches and loops, atomic contention, 64-bit division, serial or emulated workgroups), which the language server shows as warnings and information. Use `wika refs main.wika Pointer.hover` to list declarations, reads and writes, or add `--writes` for assignments and compound assignments. Use the module-qualified class name if the short name is ambiguous. Mutating a field’s contents (such as `p.items.push(x)`) reads the field. A same-name member on an unresolved receiver is labeled as a possible match. The query covers source member accesses in the checked import graph. Generated view code and computed keys have no corresponding member token in this index.

## Language

```
import "lib/util.wika"                // top-level only, loaded once, path relative to this file
import "lib/geom.wika" as geom        // namespaced: geom.area(1), geom.Circle(2), class C : geom.Shape
var count = 0                        // top-level var = global; keeps its value across reloads

fn fib(n) { if n < 2 { return n } return fib(n - 1) + fib(n - 2) }

class Shape {
  fn init(name) { self.name = name }  // constructor; fields are created by assignment
  fn area() { return 0 }
}
class Rect : Shape {
  fn init(w, h) { super.init("rect") self.w = w self.h = h }
  override fn area() { return self.w * self.h }   // replacing an inherited method says so
}

fn counter() { var n = 0 return fn() { n += 1 return n } }   // closures

fn main() {                          // called automatically if defined
  var r = Rect(2, 3)
  print("{r.name}: {r.area()}")      // string interpolation
  var m = {name: "wika", "k": [1, 2]} // maps; m.name is m["name"]; missing keys read as nil
  for k in m { print(k) }            // keys, in insertion order
  for i in 0..3 { }                  // numeric range, end exclusive; also lists and strings
  var next = counter()
  next()
}

fn reload() { }                      // optional: runs after every hot reload (migrate state here)
```

- **Values:** numbers (f64; whole numbers are exact up to 2^53), strings, `true`/`false`/`nil`, lists, maps, functions and closures, classes and instances. `nil` and `false` are the only falsy values.
- **Operators:** `+ - * / %`, `== != < <= > >=`, `&& ||` (short-circuit, return the operand), `!`, `= += -= *= /=`. Bitwise `& | ^ ~ << >>` work on whole numbers as 64-bit integers (`1.5 & 1` is an error), with Python's precedence: `2 + 3 & 6` is `(2 + 3) & 6`. `+` with a string on either side concatenates.
- **Builtins:** `print len str int clock sleep random seed budget stepCount floor sqrt fiber run channel cores` (`int` truncates toward zero; `random()` is in [0, 1); after `seed(n)` it repeats the sequence that whole number fixes, the same on every platform, per isolate), plus graphics (below).
- **Value rendering:** `print(a, ...)` joins one or more values with single spaces and adds a newline. A `with print(s)` handler receives the joined string before the newline is added. `str(v)` and string interpolation use the same rendering. Standalone strings are raw. Inside lists, maps and instances, strings are quoted and escaped. Maps use bare identifier keys where possible, as in `{a: 1, "b c": "s", n: nil}`. Instances show their stored fields in layout order, as in `P{x: 1, y: [2]}`. Cyclic references display as `<cycle>`. Finite numbers round-trip to the same f64. Nonzero magnitudes below 1e-6 or at least 1e21 use exponent notation.
- **Host builtins** (`io`; native build except `time`, `json`, `parseJson`, `fetch` and `fetchAll`, which wasm has too, through the host's `fetch()`, `readFile`, `writeFile` and `removeFile`, through the host's `read` and `save`, and `env`, which there always returns `nil`; `time` is `clock`, and JSON has no effect): `fetch(url)` or `fetch({url, method, headers, body, timeout, idleTimeout})` returns `{status, body, headers}` (header names lower-case), or `{status: 0, error}` when nothing came back, without throwing. `timeout` (seconds, default 60) bounds the whole request; `idleTimeout` (seconds, none by default) fails it once no bytes have moved for that long (the error says `idle timeout`). It measures bytes, not liveness: a server that sends nothing until its whole answer is ready (a non-streaming API) is idle while it works, so set it above that time or stream. Natively every connection also has TCP keepalive (30 s, then 3 probes 10 s apart), which drops a peer that is gone without cutting off a slow one; in wasm `idleTimeout` counts from the response and each body chunk. `fetchAll(reqs)` runs the requests at once and returns their results in order. `exec([argv...])` or `exec({cmd, cwd, env, input, timeout})` runs a process and returns `{code, out, err, timedOut}` (`env` a map, the whole environment; `input` a str or a u8s); `execAll(cmds)` runs several at once. `startProcess(cmd)` (exec's cmd, and `group: true` for a process group of its own) starts one and returns its pid, left running: `readOutput(pid)` waits for what it writes next, `{out, err}`, or `nil` once it has closed both; started with `pipeInput: true`, its stdin is a pipe: `writeInput(pid, text)` writes to it (false once it is closed or the process has gone) and `closeInput(pid)` ends it; `waitProcess(pid)` waits for its end, `{code, signal}`; `killProcess(pid, signal)` sends a signal (`"SIGTERM"`, `"SIGKILL"`, ... or a number; a negative pid: the group); `processId()` is this program's. `waitSignal(["SIGINT", "SIGTERM"])` waits for one of them and returns its name: from the first call they no longer end the program. `httpListen(port)` (or `{port, host}`; port 0 picks a free one, host is `127.0.0.1` unless given) serves HTTP and returns the port: `httpAccept(port)` waits for the next request, `{id, method, url, path, query, headers, body}` (path and query decoded, header names lower-case), or `nil` once closed; `httpRespond(id, res)` answers it, `res` a str or a u8s (status 200) or `{status, headers, body}`, and says whether the client was still there; `httpRespondPart(id, res)` sends a part at once (chunked: server-sent events, a long download), its first with the status and headers, and `httpRespond` ends it; `httpClose(port)` stops listening. The program answers when it chooses, so a slow request needn't hold up the others: keep its id. Connections are kept alive (HTTP/1.1). `watchFiles(dir)` watches a directory tree: `fileChanges(w)` waits for files under it to change and returns their paths (`dir + "/..."`; changes 50 ms apart come together), `unwatchFiles(w)` stops it. `wika serve` (std/tools/serve.wika) is written with them. `spawn fetch(req)` (or `fetchAll`, `exec`, `execAll`, `sleep`, `readLine`, `readOutput`, `waitProcess`, `waitSignal`, `httpAccept`, `fileChanges`) runs the call in the background and returns a task: `t.join()`, `t.cancel()`, and `waitAny(tasks, s)` for the first one done. `readFile(path)` returns the text or `nil`; `writeFile(path, text)` and `appendFile(path, text)` make the directories they need (text a str or a u8s: `u8s(s)` is a str's bytes, `b.text()` a u8s's as a str). `fileInfo(path)` gives `{kind, size, modified}` (kind `"file"`, `"dir"` or `"other"`) or `nil`; `makeDir(path)` makes a directory and its parents; `removeFile(path)` removes a file or an empty directory and says whether there was one; `realPath(path)` resolves links (or `nil`); `cwd()` is the working directory. `readLine()` returns the next line of stdin without its line ending, or `nil` at the end; `spawn readLine()` waits for it in the background. `printErr(v)` writes a value as `print` does, to stderr. `exit(code)` ends the program at once with that status, output flushed. `env(name)` returns a variable or `nil`; `time()` is seconds since 1970. `json(v)` and `parseJson(text)` convert data as for JavaScript. HTTP uses the system libcurl.
- **Numbers:** `12`, `1.5`, `2e3`, `0xff8800`.
- **Keywords:** `var fn class if else while for in return break continue true false nil self super import extern yield try catch throw`. `as`, `pub`, `override`, `atomic`, `effect`, `handle`, `with` and `spawn` are special only where they start an import alias, declaration or block, so they stay usable as names.
- **Methods:** `list.push/pop/len/slice/join`, `map.has/remove/keys/values/len`, `str.len/has/find/slice/split/trim`, `fiber.resume/send/done`, `channel.send/recv/tryRecv/close`, `task.join/done`. `has` asks whether a string contains a part, and `find` gives its index or -1. `slice(from, to)` excludes `to` and clamps both to the length. `split(sep)` keeps empty parts. `join(sep)` writes strings as they are and other values as `str` does. `parseNum(s)` gives the number a string spells, or nil. Indexes count bytes, as `len` and `s[i]` do.
- **Closures:** a closure captures the enclosing variables by value. The closure can still change its own copy, so counters work, but it does not see later changes in the enclosing function.
- **Interpolation:** `{...}` in a string holds any expression, strings included: `"{xs.join(", ")}"`. Write `\{` for a literal brace.
- **Newline rules:** a `(` or `[` on a new line, or a leading `-`, starts a new statement rather than continuing the previous one.
- **Not in wika** (for those coming from other languages): negative indexes (use `l[l.len() - 1]` for the last element), varargs (pass a list), default arguments (pass an options map), and chained comparisons (write `a < b && b < c`). For sorting, `import "std/lists"` and call `lists.sort(l)`. `int` takes only numbers.

### Interpolation formats

Use `"{expr:spec}"` to format a value. A spec can contain these parts in order.

- Set a minimum width with `:10`. Numbers align right and other values align left. Use `<`, `>` or `^` before the width to align left, right or center. Put a printable ASCII fill character before the alignment marker, as in `:*>10`. Braces are reserved.
- Use `+` to show a number's sign and `,` after the width to group thousands. With default alignment, a leading zero in the width (such as `:04`) pads a number with zeros after its sign.
- Use `:.2` or `:.2f` for two fixed decimal places on numbers. Bare `.N` on a string keeps its first N bytes. Use `e` for scientific notation. Explicit `f` and `e` default to six decimal places.
- Use `x`, `X`, `b` or `o` for finite whole numbers in hexadecimal, uppercase hexadecimal, binary or octal. These forms accept width and sign options.

For example, `"{3.14159:.2}|{7:>3}|{255:x}"` gives `"3.14|  7|ff"`. Write `"{x=}"` to include the original expression text, giving `"x = 7"` for `x = 7`. A format can follow the debug marker, as in `"{x=:.2}"`. Width is limited to 65,535 bytes and precision to 1,000. Invalid specs raise a `syntax` error at compile time. A spec that cannot format its value raises an `argument` error at run time.

## Classes

```
class Unit {
  var hp = 10                        // a declared field with a scalar default
  var name
  fn init(name) { self.name = name }
  fn hit(n) { self.hp -= n }
}
class Mage : Unit {
  var mana = 5
  override fn hit(n) { self.mana -= n }
}
```

- **Fields** are created by assignment (`self.w = w`) unless the class declares them. A class that declares a field, or inherits one, is **closed**: it has exactly the declared fields. A typo such as `self.hpp = 3` is a compile error inside the class's own methods and a runtime error elsewhere, instead of silently creating a field that nothing reads. A field never assigned reads as its default. Instances that already exist get the scalar default when hot reload adds a declared field. Use `var items = []` or `var counts = {}` for a fresh collection per instance, allocated before `init` runs. Like assignments in `init`, these initializers run only on construction. The reload log names new collection fields added to existing classes. A collection field added by hot reload reads as `nil` on older instances until assigned.
- **`override`** is required on a method that replaces a superclass's method, and is an error on one that doesn't. A subclass method can't silently replace a base method that is added later, and renaming or removing a base method can't leave subclass methods quietly orphaned. An overriding method must take as many parameters as the method it replaces. `init` is exempt.

## Enums and match

```
enum Shape {
  Circle(r: num)
  Rect(w: num, h: num)
  Empty
}
fn area(s: Shape): num {
  match s {
    Circle(r) { return 3.14159 * r * r }
    Rect(w, h) { return w * h }
    Empty { return 0 }
  }
}
print(area(Shape.Rect(3, 4)))   // 12
print(Shape.Circle(2))          // Shape.Circle(2)
```

- **Variants** are made by name, `Shape.Circle(2)`, with their fields in order; a variant with no fields (`Shape.Empty`) is a single value. Each variant is a closed class (`Shape.Circle`) under a closed class `Shape` that nothing else can extend, so both are types (`fn f(s: Shape)`, `var c: Shape.Circle`), field types are checked like a class's, and `s.r` reads a field. Variants compare by value with `==` and `expect`, and print as they are made.
- **`match`** takes a value apart: an arm per variant, `Circle(r)` binding its fields in order (`_` skips one), `Circle` binding none, `Shape.Circle(r)` when the name is ambiguous, and `else { }` last for the rest. A match without `else` must cover every variant: a missing one is a compile error naming it, so adding a variant points at every match that needs an arm (a hot reload that adds one waits for them). A value that is not one of the enum's variants raises `[match]`.
- **`match` on a number** has arms of numbers and ranges: `match k { 0 { } 1, 2 { } 4..8 { } else { } }` runs the first arm holding k (`==`; a range `a..b` holds a up to, not including, b), or `else`. With no `else`, a number no arm holds runs nothing. An arm can't repeat a number an earlier one holds (`[duplicate]`). In a gpu fn it is WGSL's `switch`.
- In a package, adding a variant to a pub enum is a breaking change, like removing a declaration: matches without `else` in its users stop compiling.

## Types

Types are optional. Code without them is as dynamic as ever. Where one is written, on a parameter, a result, a declared field or a var, it is checked at run time at that boundary.

In plain code `num` is double precision. `f32` and `f16` round to their own precision. In GPU functions `num` is an alias for `f32`. `u32`, `i32`, `u64` and `i64` wrap in arithmetic. Literals adapt to a known machine operand, so `pixel & 255` works when `pixel` is a `u32`. Use a cast such as `f32(index)` to combine values of different known kinds. A local can infer its kind from a fixed-width initializer and keep it through compound updates with fitting literals, such as `count += 1`.

`wika check` and the language server point out operations the compiler cannot prove cheap in annotated functions. Use `fast fn` to turn those diagnostics into errors for a specific function.

```
pub class Account {
  var balance: num = 0
  var note: str? = nil               // ?: nil is allowed too
  fn withdraw(n: num): num { self.balance -= n return self.balance }
}
pub fn transfer(from: Account, to: Account, n: num) { from.withdraw(n) to.deposit(n) }
fn find(items: list, f: fn): any { }
var level: num = 1                   // a top-level var or a local
type Method = "GET" | "POST"
type User = {name: str, age: num, email: str?}
fn send(m: Method, to: list<User>, retries: map<str, num>) { }
```

```
transfer(a, "bob", 5)  // -> argument 'to' of transfer() must be Account, got the string "bob"
a.balance = nil        // -> field 'balance' of Account must be num, got nil
level = "two"          // -> var 'level' must be num, got the string "two"
```

- **Types:** `num str bool list map fn any`, and class names, including a module's (`geom.Shape`). A class type accepts instances of its subclasses. `T?` also accepts nil. `any` documents a value that can be anything, nil included.
- **Compound types:** `A | B` (either), literals (`"GET"`, `3`, `true`, `nil`), shapes `{name: str, age: num?}`, `list<T>`, `map<V>` and `map<K, V>`, nested as deep as needed. `type Name = <type>` names one (`pub type` for other files; it can refer to itself, as in `type Tree = {value: num, kids: list<Tree>}`). A name used as a type can't be used as a value.
- **Shapes are structural and open:** a shape accepts a map or an instance that has each listed field with its type, and may have more. A method satisfies a `fn` field, so `{name: str, greet: fn}` accepts a class instance with a `greet` method. A field typed `T?` may be missing.
- **Failures name the path:** `argument 't' of depth() must be Tree: .kids[0].value must be num, got the string "x"`. A missing field names a near spelling if the map has one (`.age is missing (it must be num); there is a 'agee': a misspelling?`).
- **Field names are checked as the code compiles:** on a variable declared with a shape or class type, or a local made by `C(...)` (until it is assigned again), `u.emial` is a compile error (`'emial' is not a field of User (u is User: name, age, email); did you mean 'email'?`). The checker follows typed fields through member chains and into local aliases such as `var p = g.pointer`. Reassignment discards the inferred type. In loops inference is conservative across iterations. Definition, references, and rename use the same resolved paths. A shape also allows the map methods (`has remove keys values len`).
- **Lists and maps keep their element type:** the first `list<num>` check walks the list. Once it passes, the list keeps that type: later `list<num>` checks of it take constant time, and every store into it (`push`, `l[i] = v`) is checked, so it can't quietly stop being `list<num>`. A store that breaks it names where the list got its type: `cannot store the string "x" in this list: it has been list<num> since it passed as argument 'ids' of send()`. A checked push costs about 13 ns, against 6 ns unchecked. A list checked against a union (`list<num> | list<str>`) or a failed check keeps no type. Copies (`slice`) start untyped. Shapes are checked each time and aren't remembered. Use a class when a record's fields must stay checked.
- **No type parameters:** there is no `fn first<T>(l: list<T>): T`. A checker that ties a result to an argument has to see every call site, which hot reload and run-time checks don't do.
- **A list or a string has a fixed set of methods and no fields,** so on one whose type is known (a literal, `var out = []` until assigned again, a `list`/`list<T>`/`str` param) any other member is a compile error with the wika spelling: `out.has(1)` -> `list has no method 'has' (a list's methods: push, pop, len, slice, join); import "std/lists" and use lists.contains(out, v) [no-method]`, `s.length` -> `use s.len() or len(s)`. The run-time error gives the same hint.
- **Clashes the compiler can see are compile errors:** where a value's type shows where it is written (a literal, `C(...)`, a typed var, param or result) and the declared type can never take it, a direct call's argument, a constructor's (`C(...)` against the `init` it reaches), a method's on an instance of a known class (an override keeps the types), a result, or a store to a typed var or field fails to compile: `heal(h, "5")` -> `argument 'n' of heal() must be num, got a string [type]`. The wrong number of arguments to a constructor or such a method is an `[arity]` compile error, as it already was for a function. A name bound by a `match` arm has its variant field's declared type, a call of a function, or of a method on an instance of a known class (`self` included), its declared result type, and `x` in `for x in xs` and `xs[i]` the element type of a `list<T>` (a `map<K, V>` gives its keys to `for`, and `V` or nil to `m[k]`), so `for it in bag.items { it.nme }` is a `[no-field]` compile error. A value that might pass (`num?` given nil, a subclass, a map for a shape, anything untyped) is left to the run-time check.
- **When they are checked:** an argument when the function is entered, a result as it leaves the function, after the function's own `try` and `atomic` blocks have closed (falling off the end returns nil, which fails unless the type allows it), a field on every store, from any code, and a var on every store too: from closures (which keep the type on their copy), from functions above its declaration, from other modules and from the REPL. A typed parameter is checked again when the function assigns to it. A typed var needs an initial value unless its type allows nil. A typed field's default must have its type. A typed field without a default starts as nil until it is set, and only stores are checked. When hot reload changes a field's type, values already stored are not checked again.
- **Why at run time:** with hot reload and many edits landing at once, a static guarantee would mean rechecking every caller whenever any function changed. Checking at the boundary keeps each change local. A caller compiled against an older version, a line typed at the REPL, or untyped code gets a clean error that names the boundary, rather than a wrong value that travels on.
- **What the compiler uses:** a `num` parameter is known to be a number throughout the function body (until it is assigned), so arithmetic on it skips type checks. So is a `num` var, which every store checks, and a `num` local can live in a floating-point register. A direct call to a function declared `: num` gives a known number too. Changing a function's result type recompiles its callers on reload, and changing a top-level var's type recompiles the code that stores to it (and resets the var, like any edit to its declaration). A `num` check is three instructions. Other types call the runtime. A store to a `num` field stays on the inline cache's fast path, which checks the value inline (three more instructions), so it costs the same as an untyped store. Stores to fields of other types take the slow path, about 4 ns more (7 ns in wasm).
- **Overrides** declare exactly the parameter and result types of the method they replace. Code holding a base-class instance relies on those types.
- **Interfaces:** types are part of a `.api` file, so changing `n: num` to `n: str` on a `pub` function is an interface change that `wika test` reports.
- `num`, `str` and the other type names are ordinary names everywhere else.

## Effects

A function can declare what it may do outside itself, after its result type. Like types, the declaration is optional and is checked at run time, where it is written; what the compiler can see breaking it is a compile error.

```
fn save(p: Player): bool ! io { ... }     // may print, write files, run programs, call C
fn tick() ! clock, random { ... }
fn score(hits: list): num ! { ... }       // `!` alone: performs nothing
fn helper(x) { ... }                      // no `!`: unchecked, as before
```

```
fn report() ! clock { save(p) }   // -> save() declares io, but it is called from inside report(), which does not (it declares ! clock)
fn total() ! { print(n) }         // -> print() performs io, which total() does not declare (it declares no effects)
```

- **Effects:** `io` (print, `run()`, the host builtins, `extern` calls, the window and its input), `clock` (`clock`, `sleep`, `time`), `random` (`random()`, a number in [0, 1)), `yield` (a fiber's `yield`), `spawn` (starting an isolate), `chan` (every operation on a channel or a task: `send`, `recv`, `join`, ...), and effects a program declares (below). Builtins perform theirs. Throwing is not an effect.
- **How it is checked:** while a function that declares effects runs, only those are allowed. Entering it checks that the code calling it is allowed all of them, so a declared function can't be reached from one that declares less. Performing an operation checks it at the place it happens. Functions that declare nothing run under whatever their caller allows, so `helper()` above may print when called from `main` but not when called from `total`. What is allowed comes back when the function returns or a throw leaves it, and each fiber keeps its own. In a function that declares effects (outside its `handle` blocks), performing one it leaves out, or directly calling a function that declares one, is also a compile error; a call to an undeclared function or through a value is checked when it runs.
- **Why:** when many people or agents change code at once, a signature should say what a function may touch. `fn score(hits: list): num !` promises that changing `score` won't start writing files, and the promise is kept by the program, not by review. As with types, checking at run time keeps every change local: a reload, or a caller compiled against an older version, gets a clean error naming the function and the effect, instead of a static check that would have to revisit every caller.

### Handlers

`handle` runs a block and answers the operations it names, in place:

```
var out = []
handle {
  save(p)                            // its print goes to out
  print(clock())                     // and so does this: 1000
} with print(s) { out.push(s) } with clock() { return 1000 }
```

While the block runs, an operation it names calls the nearest handler for it on the current stack, as an ordinary function call. The handler's return value is the operation's result, and the code that performed it carries on. A handler never resumes anything later, or twice. One that throws ends the operation like any throw. Tests use handlers to replace the outside world (output, time, randomness, an effect of the program's own) for just the code they run, with no global mocks to set up and take down.

- **Which operations:** `print`, `clock`, `sleep`, `time`, `random`, `run`, the host builtins, `yield`, the graphics builtins, and the operations of declared effects. A handler's parameters are the operation's. A handler is a closure, so it captures the variables around it by value: collect into a list or map.
- **Where a handler runs:** with the effects and handlers that were in force where it was installed. A handler for `print` can itself `print`, which reaches the real output or a handler further out.
- **Handlers and declarations.** A handled operation doesn't count against a declaration in the same function: `fn quiet() ! { handle { print("x") } with print(s) { ... } }` is allowed, since nothing leaves `quiet`. Code inside a function that declares the effect is reached by a handler installed outside it, which is how a test can fake `save`'s output. Code inside a function that does not declare the effect is not: a handler can't make `total()` above print. A `handle` that answers every operation of an effect also allows that effect inside its block, so `fn run() ! { handle { work() } with Log.log(m) { } }` may call `fn work() ! Log`. Partly answering an effect doesn't allow it, and `io` can't be answered whole, since C calls can't be handled.
- **Fibers:** each fiber has its own handlers, and starts with the effects allowed where it was created.
- `return`, `break` and `continue` leave a `handle` block cleanly, and a throw removes the handlers it unwinds past.

### Declared effects

```
pub effect Log {
  fn log(msg: str)
  fn level(): num
}
fn work() ! Log { if Log.level() > 1 { Log.log("detail") } }
handle { work() } with Log.log(m) { lines.push(m) } with Log.level() { return 2 }
```

An `effect` declares operations without bodies, at the top level (`pub` makes it usable from other files: `audit.Audit.record(x)`). Code performs one by calling it through the effect's name, `Log.log("x")`, and the nearest handler answers. With no handler, performing it is an error. The effect's name, written at every place it is performed, makes the code easy to search, reads as the call it is, and tells the compiler the arity, which it checks. A keyword such as `perform log("x")` would add a reserved word and hide which effect is meant. Operations may have types, checked when one is performed and when its handler returns.

- **Atomic blocks:** performing `io` inside `atomic { }` is an error, because printed output or a written file can't be rolled back. A function that declares `io` can't be called there. A handler installed inside the block may answer an `io` operation, since what it does (such as pushing to a list) is rolled back with the block. Other effects are allowed.
- **Overrides** declare a subset of the effects of the method they replace, often the same set. Doing less breaks no caller. If the replaced method declares effects, the override must declare some too, since an unchecked override could do anything.
- **Interfaces:** effects are part of a `.api` file (`pub fn save(p): bool ! io`), so adding `io` to a `pub` function is an interface change that `wika test` reports. `pub effect` declarations are listed with their operations.
- **Hot reload:** changing a function's declared effects takes effect at its next call, from any caller, like a changed result type. Its callers are not recompiled, since the check is in the function itself. Frames already running keep their old declaration until they return.
- **Cost:** none for functions that declare nothing: they contain no extra code. A declaring function checks and narrows the allowed set on entry with about a dozen instructions and no call, and puts it back in its epilogue with four. 5M calls of `fn f(x) ! { return x + 1 }` take 11 ms against 8 ms undeclared (wasm: 20 vs 18). The set is a bitmask in the VM block (44 effects, the rest of the word counts nested narrowings). A builtin that performs an effect is checked when it is called, inside the runtime call that already resolves it. Entering a `try` saves three more words. A handled operation is a list walk and a call through the runtime.
- `effect`, `handle` and `with` are special only where they start a declaration or a block, so they stay usable as names. `io`, `clock`, `random`, `yield`, `spawn` and `chan` are effect names only after `!`.

## Determinism

A program computes the same numbers on every platform, so a simulation can run on a server, in a browser and on another player's machine, or be replayed from its inputs, and arrive at the same state.

- **Numbers:** `+ - * / %`, `sqrt` and `floor` are IEEE 754 operations, which give exactly rounded results everywhere, and nothing fuses a multiply with an add (the JIT never emits one; the runtime is built with `-ffp-contract=off`). `std/math` is the runtime's own code rather than C's libm (natively) or JavaScript's `Math` (wasm), which differ in the last bit; it is within 1 ulp of exact (`tools/fmathcheck.cpp` compares it with libm over millions of arguments). `tests/specs/determinism.wika` fingerprints every bit of thousands of results, and the native and wasm suites must both reproduce them.
- **Sources of difference are effects:** what a run can't repeat by itself is reading the clock, input and output, isolates' scheduling and an unseeded `random()`. Those are the `clock`, `io`, `spawn`, `chan` and `random` effects, so a function declared without `io`, `clock`, `spawn` and `chan` is deterministic, given `seed(n)` if it declares `random`. The check is the one effects already make: a call that would break the declaration is an error.
- **Supplying what isn't:** a handler answers an effect's operations, so a deterministic run gets its time and its input from the caller: `handle { tick(world) } with clock() { return frame * dt } with key(k) { return inputs[frame].has(k) }` (each frame's held keys, a map). Recording what the handlers answered is enough to replay a run.
- **Budgets:** `budget(n, f)` runs `f()` and stops it after `n` steps, a step being a loop iteration or a call, with a `[budget]` error at the step that ran out. Steps, unlike time, are the same on every platform and in every run, warm or cold, so code someone else wrote (a mod, a player's script) can be given a limit per frame and cut off at the same point everywhere. A `try` inside `f` that catches the error raises it again at its next step, so only code outside the budget gets past it; an inner budget gets at most what the outer one has left, and gives back what it doesn't use. `stepCount()` is the steps taken so far in the innermost budget. A builtin's own work isn't counted, only the wika code it calls back. Counting costs up to about 15% on call-heavy code, and more on the tightest loops in wasm (a 1 ns loop body takes 60% longer), so only a program that mentions `budget` or `stepCount` counts; the rest compile as before.
- **Record and replay:** `wika --record log file.wika` writes down, in order, what each builtin that reads the outside world returned (`clock`, `time`, an unseeded `random`, `key` and the mouse, `readFile`, `env`, `exec`, `fetch`), one per line (`clock 0.25`, `key true`); `wika --replay log file.wika` answers them from the log instead, and skips `sleep`, so the run repeats exactly and as fast as it can, on any platform. Each `print` is checked against the recording: the first operation or line that differs raises `[replay]` with both sides, which is how a change that broke determinism shows where. A wasm host does the same with `wika_replay_begin(log, record)` and `wika_replay_log()`.
- **Profile:** `wika --profile out file.wika` (and `node web/run.mjs --profile out file.wika`) writes, as the program exits however it exits, one JSON object per line per function, keyed as `wika map --json` keys declarations. The default pass counts each function's calls, loop iterations and allocations exactly: the same natively and in wasm, with one isolate or many, every run. `--pass samples` (natively) samples where the time goes instead, by function, line and stack, with the program running as fast as it does unprofiled; `--time f,g` times every call of the functions it names, exactly. Every pass also has `profileCount` counters per frame (std/gpu's uploads, readbacks and waits, dispatches and draws) and, for gpu fns run on the CPU, how full their lanes were. `wika --warm run.prof` starts the functions a profile saw in tier 2 nearly hot, as a hot reload does for what it recompiles. [docs/profile.md](docs/profile.md) has the passes and the format.
- **An example:** `examples/flock.wika` puts these together: a seeded world, a step function that takes its input as data, behaviours under budgets, and a fingerprint of the state, which the native and wasm suites must both reproduce.
- **Collections and isolates:** maps iterate in insertion order, so they repeat too; the order in which isolates' messages arrive does not, which is why `spawn` and `chan` are effects.

## Errors

```
fn load(path) { if path == "" { throw "no path" } return path }
try { load("") } catch e { print("failed: {e}") }    // -> failed: no path
try { nil.x } catch e { print(e) }                   // runtime errors are caught too, as their message
try { throw {code: 42} } catch e { print(e.code) }   // any value can be thrown
try { risky() } catch { }                            // the name is optional
```

`throw` unwinds to the innermost `try` on the current stack, through any number of calls. `return`, `break` and `continue` leave a `try` cleanly. An uncaught error inside a fiber ends the fiber and is thrown again in its resumer, where it can be caught. An uncaught error stops the program with a stack trace (under `-w`, it waits for a fix). Entering a `try` costs a few stores: the handler record lives in the function's frame, and a function containing `try` keeps its locals in memory so a catch sees their latest values.

## Atomic blocks

```
fn transfer(from, to, n) {
  atomic {
    from.balance -= n
    to.balance += n
    if from.balance < 0 { throw "insufficient funds" }   // neither balance changes
  }
}
```

If an error leaves an `atomic` block, everything the block changed that other code can see is put back before the error continues. That covers instance fields, lists, maps, globals and closures' captured variables. The error can be a `throw` or a runtime error, from any depth of calls. Whatever catches it then sees the state as it was before the block. If the block finishes, or leaves by `return`, `break` or `continue`, its changes stay. Blocks nest: an inner block that fails rolls back only its own changes, and an outer block that fails also rolls back what its inner blocks did.

- **Nothing to declare.** Any code can run inside a block, including calls into code that knows nothing about it. The runtime saves each object just before the block first writes to it.
- **Not rolled back:** local variables of the running functions, which no other code can see. The outside world (printed output, files, C calls) can't be rolled back either, so performing `io` inside a block is an error unless a handler installed inside the block answers it (see [Effects](#effects)).
- **Fibers:** a fiber may not `yield` inside its own atomic block, because other code would then see the block half done. A `yield` written directly in the block is a compile error; one reached through a call is a runtime error. A fiber resumed from inside a block may yield, and what it changed belongs to that block.
- **Cost:** a block copies the globals when it starts, and each object the first time it writes to it. Field stores inside a block skip their inline caches. Hot reloads and typed lines wait until open blocks finish.

## Tests

```
fn total(items) { var s = 0 for i in items { s += i.price * i.qty } return s }

test "total sums price times qty" {
  expect total([{price: 2, qty: 3}, {price: 5, qty: 1}]) == 11
  expect total([]) == 0
}
test "rejects a negative quantity" {
  expect throws { total([{price: 1, qty: -1}]) } == "negative qty"
}
test "discounts" { expect discount(10, 0.1) == 9 }   // discount isn't written yet: pending
```

```
$ build/wika test cart.wika
ok      total sums price times qty
FAIL    rejects a negative quantity (cart.wika:7)
  cart.wika:8: expect throws { ... } == "negative qty"
    nothing was thrown
pending discounts (cart.wika:10): undefined name 'discount' at cart.wika:10:27
3 tests: 1 passed, 1 failed, 1 pending (0.2 ms)
```

- **`test "name" { ... }`** at the top level declares a test. `wika test file.wika` runs the top-level code once, then every test block in order, including tests in imported files. It does not call `main`. A normal run skips test blocks without compiling them.
- **`expect a op b`**, where `op` is a comparison, checks the comparison. On failure it reports the expression's source text and the value of each side that isn't a literal. **`expect x`** checks that `x` is truthy, and `expect a == b && c` checks the whole condition. Inside `expect`, `==` and `!=` compare lists and maps by their contents, ignoring key order, and a failure names the first difference (`first difference at .items[0].qty: 3 vs 4`). The language's own `==` still compares lists and maps by identity.
- **`expect throws { ... }`** passes if the block throws, and `expect throws { ... } == value` also checks the thrown value.
- **`expect prints { ... } == "text\n"`** checks exactly what `print` wrote inside the block.
- **`expect allocs { ... } <= 2000`** compares how many objects the block allocated: lists, maps, strings, instances, closures and fibers, one each however big. Numbers aren't objects. The count is exact and the same natively and in wasm, so it makes a portable performance check. Counting costs nothing: the allocator's bump pointers already record it. Objects a contract check makes (its `old()` values, a clause's calls) aren't counted, so adding a contract doesn't change a count.
- **`expect steps { ... } <= 5000`** compares how many steps the block took: each function call and each loop iteration is one, as `budget()` counts them. Like allocations, steps are exact and the same on every platform and every run, so a test can bound the work code does without timing it. Naming it compiles the program with step counting, as `budget` does (`wika --profile` shows each function's steps: its `calls` plus its `iters`).
- **`expect grows { n -> parse(lines(n)) } like "n"`** checks how the block's running time grows with `n`. It runs the block for doubling sizes: from the `n` at which one call takes 50 µs, five sizes, stopping early at 0.25 s per call or 3 s in all. Each time is the best of 3 batches of 2 ms or more, in the thread's CPU time, so other work on a busy machine doesn't bend it (under WebAssembly: Node's thread CPU time; a browser's clock is the wall's). The check fits the times on a log-log scale and fails if, divided by the growth, they still grow by more than a tolerance. **`expect grows allocs { ... }`** fits allocation counts instead, for `n` = 64..2048, with a tight tolerance. A growth is `"1"`, `"n"`, `"n^2"` (any `n^k`), optionally followed by `log n` (`"log n"`, `"n log n"`). It is an upper bound: code that grows more slowly passes. A failure names the growth it measured and lists the measurements (`it grows like n^2, not n (n = 256: 0.081 ms, 512: 0.304 ms, ...)`). The tolerance is wide enough to tell `n` from `n^2` reliably, but not `n` from `n log n`.
- **`run(file)`** or **`run({source: "...", args: [...], timeout: s})`** runs wika on a program in a child process and returns `{code, out, err, timedOut}`. Use it to check what can't be checked in-process: uncaught errors and their stack traces, compile errors, exit codes, and whether `main` runs. A relative `file` is found next to the program, and `args` go before the file (`args: ["test", "--json"]`). In `source`, write `\{` for a literal brace, because `{...}` interpolates.
- A failed `expect` throws an error. Outside `wika test` it works as an assertion, with the usual stack trace. A test whose `expect` fails is reported as failed even if its own `try` catches that error.
- **Pending tests support writing tests first.** A test that names a function, class or module member that isn't defined yet is reported as pending instead of failing the whole compile. Any other compile error is still an error.
- **Interfaces:** `wika test` also fails when a file's `.api` file is missing or out of date (see [Modules](#modules-and-visibility)).
- **Statuses:** `ok`, `FAIL` (an `expect` failed), `ERROR` (an uncaught runtime error, with its trace) and `pending`. Output that a failing test printed is shown under it. The exit status is 0 only when every test passed: 1 means something failed, errored or is pending, and 2 means a compile error.
- **`--json`** prints one object per line: `{"type":"test", "name", "file", "line", "status", "ms", "output"}`. A failed test adds `"expect": {"file", "line", "expr", "left": {"expr", "value"}, "right": {...}, "diff": {"at", "what"}, "reason"}`. An error adds `"message"` and `"trace"`, and a pending test adds `"reason"`. A final `{"type":"summary", "passed", "failed", "errors", "pending", "ms"}` follows. A compile error is `{"type":"compile_error", "file", "line", "col", "message", "text"}`, and an error in top-level code is `{"type":"error", "message", "trace"}`.
- **`--filter text`** runs only the tests whose name contains `text`.
- **`--changed`** runs only the tests an edit can have affected and reports the rest as cached passes, so a test run costs what the change touches, not what the project holds. Each `wika test` records, per test, what the test actually used: the functions and methods it entered (a lambda counts as the function it is written in), each method lookup it made (class and name, and which method that found, so a new override in a subclass reruns the tests that called the inherited method on it), the top-level vars and classes its code names, and each file's other top-level code (imports, statements, `extern` and `effect` declarations). Each item has a hash of its tokens (comments and spacing don't count), and of the declarations of every name in them, so a new declaration that a name now resolves to counts too. A test is cached when it passed, every hash still matches and nothing it ran did io, read the clock or drew a random number (`print` is fine: a test's output is captured), and it was recorded by the same `wika` binary (or one with the same bytes, through `--cache`: below). Tests that use `run()`, `extern`s, `clock()`, `random()` or timed `expect grows` always run, as do failed and pending ones. A top-level change that any test may observe reruns them all. Output is one line and then what failed: `2 run, 340 cached, 1 failed (40.1 ms)`; with `--json`, only failed and pending tests are listed, and the summary adds `"run"` and `"cached"`. If every test is cached, not even the top-level code runs. The cache is `.wika-cache/<file>.tests` next to the program (ignore it in version control). Under WebAssembly, `--changed` runs every test.
- **Isolation:** natively, every test starts from the state the top-level code left, and a test's changes to globals, a crash or a hang stay inside that test. Most tests run one after another in a process forked once after the top level, each in a transaction that is always rolled back (what the test made itself needs no undoing, so this costs about what the test does). A test that reaches something a rollback can't undo (io other than `print` and reads, isolates, channels, fibers, shared vars, `freeze`, `expect allocs` and `grows`) stops before it does and runs again in a process of its own, forked after the top level. A crash or a timeout loses only that process. `WIKA_TEST_FORK=1` runs every test in a process of its own. A program that binds a C library (a `c` module, such as std/gpu's) gets a new `wika` process per test instead, which runs the top level again, because system frameworks such as Metal don't survive a fork. A test that runs longer than `--timeout` seconds (default 10) is stopped and reported as an error. Under WebAssembly, tests share one process and run in order with no timeout, so tests shouldn't depend on each other's state.
- **Across machines:** `--shard i/n` runs every nth test of each file, starting from the ith, so n machines (CI jobs, agents) split a run; each still runs the top level. `--cache <dir or URL>` (or `$WIKA_TEST_CACHE`, or `cache <dir or URL>` in `wika.test`; `none` turns it off) shares `--changed`'s passes: a test another machine passed with the same `wika` (the same bytes) and the same code is a cached pass here too, counted as `shared` (`1 run, 5 cached (5 shared), 0 failed`). Files are named from the project's root (the directory with `.git`) and the standard library's, so clones in different places match. A shared pass is trusted like a local one, so let only CI write: a directory is written by whoever can, and a URL is read with `GET <url>/<wika>/<file>.tests` and written with `PUT` only when `$WIKA_TEST_CACHE_TOKEN` is set (sent as `Authorization: Bearer`), so any store that keeps what is PUT (R2 behind a Worker, nginx WebDAV, bazel-remote's HTTP cache) will do. It is asked only about tests the local cache can't settle, and written only when a run adds passes; an unreachable one is said once and the run goes on without it. Concurrent writers to one file merge what they read just before writing, so a pass may be lost (it runs again), never made up.
- Native suites with independent fixtures can run separate test processes concurrently with `wika test --jobs 8 file.wika`. To make it the package default, put `jobs auto` (one per CPU) or `jobs 8` in a file named `wika.test` beside `wika.pkg` (`cache <dir or URL>` there sets the shared cache). Reports stay in declaration order. Each process has its own timeout and crash report. The default is one job.
- A package whose C libraries have no observable initialization side effects can also put `native-libraries on-call` on its own line in `wika.test`. A preflight process checks every binding and runs the top level. Tests inherit the compiled code without loading those libraries, and run their own top level. A child that reaches an extern or host I/O such as a file write starts a fresh native process before performing the operation, so GPU and other system frameworks initialize normally. A missing file, captured output and environment lookups can run directly in the test child.
- `test`, `expect`, `throws`, `prints`, `allocs`, `grows` and `like` are reserved only in these positions, so they stay usable as ordinary names.
- **This repository's tests:** `tests/specs/*.wika` are specs, run with `wika test`; the programs they `run()` are in `tests/specs/progs/`. `tests/cli/*_test.wika` test wika's commands (`wika perf`, `wika map`, the profiling runs) by running wika again (`wikaPath()`) on the programs in `tests/cli/programs/`, natively. The test run itself is wika too: `python3 build.py test` builds, then runs `tools/run-tests.wika`, which lists the jobs (programs, specs, std tests, hot reloads, split and interpreted variants, isolates), runs them a core each, and reruns a failed hot reload alone. A few files in `tests/*.wika` still use `// expect:` comments that the runner compares with stdout: `basics`, `control`, `cond`, `classes`, `err_compile` and `expect`. They test, without using `expect`, the features `expect` itself depends on.

## Contracts

```
class Account {
  var balance = 0
  invariant self.balance >= 0

  fn init(balance: num)
    requires balance >= 0
  {
    self.balance = balance
  }
  fn withdraw(n: num): num !
    requires n > 0
    requires n <= self.balance
    ensures self.balance == old(self.balance) - n
    ensures result == self.balance
  {
    self.balance -= n
    return self.balance
  }
}
```

```
$ build/wika bank.wika
runtime error: the caller broke Account.withdraw()'s contract: requires n <= self.balance (n is 50, self.balance is 10)
  at Account.withdraw (bank.wika:10)
  at <top> (bank.wika:21)
```

A function's contract sits between its signature and its body, one clause per line, so whoever edits the body sees what it must keep. A class's invariants sit in its body. Contracts are checked on every call, like types, in normal runs and in `wika test`; they are part of the package's `.api`, and `wika test` also checks each one on generated inputs.

- **`requires cond`** is checked on entry. A failure is the caller's fault, and the error says so.
- **`ensures cond`** is checked when the function returns, by any `return` or by reaching its end. A failure is the implementation's fault. In `ensures`, `result` is the value returned and `old(expr)` is `expr`'s value on entry (only those expressions are computed on entry). Parameters mean what was passed, even if the body assigns them.
- **`invariant cond`** (in a class body) is checked after `init` and whenever an outside call on an instance ends. A method that calls its own object's methods partway through a change doesn't trigger the check in those inner calls, so it may break the invariant temporarily. A call that throws is over: the next outside call checks it. A store to a field from outside the object (`acct.balance = 5`) is checked too. A subclass keeps its superclass's invariants and may add its own, and every method checks all of them, including methods it inherits.
- **A clause is one line:** its condition runs to the end of the line, or to a `{` or `}` on it (`fn f(n) requires n > 0 { ... }` works for a short one). A condition that needs more room goes in brackets. Write one `requires` per condition rather than joining them with `&&`: adding or removing a clause is then a one-line change, and the `.api` reports each one.
- **Failures name the part that failed.** A condition joined with `&&` is checked part by part, and the error shows the failing part's source and the value of each side that isn't a literal. A condition with `||` outside brackets is checked as one. A contract error is an ordinary runtime error, so `try` and `expect throws` see it.
- **Checking changes nothing.** A clause that calls code runs with no effects allowed (it can't print or read the clock), and whatever it changed is put back afterwards, as in an atomic block. Clauses without calls compile to inline comparisons. Helpers a clause calls are ordinary functions.
- **Interfaces:** each `requires`, `ensures` and `invariant` of a `pub` declaration is written into the `.api`, under its declaration, so a package's users learn its contracts without reading its source. Such a contract may use only what those readers can see: the parameters, `self` and its methods, `result`, built-ins and `pub` names. A private helper in one is a compile error (`the contract of split(), a pub function, can only use what its readers can see, and 'sum' is private`). A change to them is an interface change, classified by clause (an edited clause is one removed and one added): adding a `requires`, or removing an `ensures` or an `invariant`, is breaking, so a package's version must move (see [Packages](#packages)); adding an `ensures` or an `invariant`, or removing a `requires`, is compatible. `wika test` lists each one (`+ Stock.reserve() requires n <= self.available(sku)`).
- **Property tests:** `wika test` also tests every contract on generated inputs. A function with a contract whose parameters are all typed `num`, `str`, `bool`, `list` or `map` (optionally `?`), or a class, is called with 100 valid inputs; one with an untyped parameter gets no property test. A class argument is built by calling its `init` (or `C()`) with generated arguments; an input whose class argument throws while being built is thrown away, and a function whose class arguments mostly can't be built goes untested rather than failing. The first inputs give each number argument the numbers written in the function (each, and one less and one more), so a boundary such as `grams <= 500` is tried at 499, 500 and 501. An input that breaks a `requires` doesn't count, and the test fails if fewer than 20 of up to 1000 inputs are valid. A class with invariants or methods with contracts gets a stateful test instead: it builds an instance and calls its methods with contracts (every method, if it has only invariants) up to 20 times with generated arguments, so invariants and `ensures` are checked across sequences of calls. Inputs are the same on every run. When code breaks its own `ensures` or its class's invariant (in a property test or any other test), the report adds a note: the contract states what the code is meant to do, so fix the code unless that intent changed (then change the contract and run `wika api`). A broken `requires` blames the caller and gets no note. A failure is shrunk to a small counterexample, with fewer calls first and then smaller values:

  ```
  FAIL    contract half() on random inputs (half.wika:1)
    half.wika:1: expect half() to keep its contract on random inputs
      half(101)
      half() broke its contract: ensures result * 2 == n (result * 2 is 0, n is 101)
      (random input 1, shrunk)
  ```
- **Contract first:** write a function's signature and contract with **`todo()`** as its body. Calling it throws `f() is not implemented yet`, and under `wika test` it is reported as pending (`pending Account.close() (bank.wika:14): Account.close() is not implemented yet`) and left out of property tests. A stub file of such functions is the skeleton whoever implements it fills in.
- **Cost:** clauses without calls are inline comparisons, and each `old()` takes one frame slot. A method of a class with invariants (its own, a superclass's or a subclass's) also notes whether its call is an outside one, with one runtime call that allocates nothing (about 3 ns: it links a record in the method's frame, which the method unlinks as it returns), and when it is, calls the object's hidden invariant method as it ends. A store to a field of an object other than `self` checks the object's invariants only if its class has any: the store's inline cache marks those classes, so stores to other classes cost one more test, and code elsewhere doesn't depend on whether any class declares an invariant. A function with a contract stays in tier 1, because tier 2 recompiles functions without their contracts.
- `requires`, `ensures`, `invariant`, `old`, `result` and `todo` are reserved only in these positions.

`examples/store` is a larger example: three packages (`money`, `stock`, `orders`) whose functions and classes state their contracts, plus a program and its tests that use them through `import "orders"` etc. `cd examples/store && ../../build/wika test store_test.wika` runs 7 written tests (output, effects, an atomic checkout, `allocs`, `grows`) and 7 property tests generated from the contracts, including stateful ones for the `Stock` and `Cart` classes and their invariants; each package's `.api` shows its contracts.

## Modules and visibility

A top-level name in an imported file is private to that file unless it is marked `pub`:

```
// lib/limits.wika
fn clamp(x, lo, hi) { ... }          // private: only this file can use it
pub fn limit(x) { return clamp(x, 0, 10) }
pub class Range { ... }              // a pub class's fields and methods are public
pub var calls = 0
```

`import "path.wika"` makes the file's `pub` names global in the importing program. `import "path.wika" as name` keeps them in a namespace instead: `name.limit(3)`, `name.Range()`, `class C : name.Range`. Either way, a private name used from another file is a compile error that says how to fix it (`'clamp' is private to lib/limits.wika (mark it pub there to use it here)`), and two files may use the same private name. The file you run needs no `pub`. A module's `main` is not run. A wrong `name.x` is a compile error. Using `name` alone as a value is also an error, since a module is not a value. Hot reload patches module functions like any other (`patched geom.area`).

Only the `pub` names of a file are what other files can depend on. Everything else can be renamed, given new parameters or deleted without breaking anyone, which matters when many people or agents change a codebase at once.

### Interface files

`wika api main.wika` writes a `.api` file next to each compiled file that has `pub` declarations. It lists only the signatures, sorted by name, each with the `//` comments right above it and its [contract](#contracts) below it, and includes a class's invariants, fields and methods:

```
// The public interface of geom.wika, written by `wika api`. `wika test` fails while it is out of date.

pub class Vec {
  var x = 0
  fn add(o)
  fn init(x, y)
}

// Where every shape starts.
pub var origin
```

`wika test` checks these files. When a file's public interface no longer matches its `.api` file, the run fails and shows what changed:

```
API     lib/geom.wika: its public interface changed; `wika api main.wika` updates geom.api
  - Vec: fn add(o)
  + Vec: fn add(o, scale)
```

With `--json` this is `{"type":"api", "file", "interface", "status": "missing" | "changed" | "stale", "removed": [...], "added": [...]}`. So a change to what other files depend on never happens by accident: it appears as its own diff, in a small file that is easy to review. Two changes to the same interface conflict there, at merge time, rather than at run time. Edits to private code and to function bodies don't touch the `.api` file. A reader, human or agent, can learn a file's contract from its `.api` without opening the source. `wika api --check main.wika` only reports.

## Packages

A directory with a `wika.pkg` file is a package. Its files are the `.wika` files below it, down to the next `wika.pkg`.

```
// geom/wika.pkg
name geom                    // how other packages import it
version 0.3.0                // major.minor.patch (default 0.0.0)
root geom.wika                // its root file (default: <name>.wika)
dep units ../units           // a package it imports: the name, and where it is
js draw ./draw.js            // foreign modules (see Foreign modules)
```

Other packages import it by name, and reach it through that name (or the one after `as`):

```
// app/wika.pkg: name app, dep geom ../geom
import "geom"
var v = geom.Vec(3, 4)
import "geom" as g           // the same package, under another name
```

A package has two levels of visibility. Inside it, `pub` makes a name visible to the package's other files, which import each other by path, as above. Outside it, only the package's interface is visible: what its root file makes `pub`, and the `pub` names of files the root re-exports with `pub import "./vec.wika"`. Anything else is a compile error that says where the boundary is:

```
error: 'sq' is pub inside package geom but not part of its interface: only what geom.wika makes pub (or re-exports with pub import) is
```

The rest follows from that:
- A package sees its own names, its dependencies' (through their names), and builtins. It never sees the program's names, so it means the same thing in every program that uses it.
- `import "name"` needs a `dep` line. A path into another package is an error (`'../geom/util.wika' is in package geom: import it by name`), and so is a path out of the package.
- Dependencies go one way. A cycle is a compile error that names it (`app -> geom -> app`).
- The program's own package, and files that are in no package, work as described in [Modules and visibility](#modules-and-visibility).

**One interface file per package.** `wika api` writes a single `.api` for a package, next to its root file. It holds the package's whole interface, re-exported files included, under the package's name and version (`// The public interface of package geom 0.3.0 (geom.wika)`). Files inside the package get no `.api` of their own, because their `pub` names are not visible outside it. When the interface loses or changes a declaration, the version must move: from 0.x.y to at least 0.(x+1).0, and from 1.0.0 on, to the next major version. Until it does, `wika test` fails (`its package's interface lost declarations, a breaking change, but its version is still 0.3.0: set 'version 0.4.0'`, status `breaking` in JSON) and `wika api` won't write the file. Additions need no bump.

**Reloads stop at package boundaries.** A function body is reused when its text and its environment are unchanged. Its environment is its own package's declarations plus the interfaces of the packages it imports. So a new private function in `geom` recompiles only `geom`, an addition to `geom`'s interface also recompiles the packages that import it, and an edit in the program recompiles no dependency. Manifests are watched too.

### The standard library

`std/` holds packages written in wika, imported as `import "std/strings"` (then `strings.upper(s)`) from any file, with no `dep` line. Each is an ordinary package with an `.api`, which is the place to read what it offers: `std/strings/strings.api`, `std/lists/lists.api`, `std/math/math.api`. A builtin is something only the runtime or the host can do; everything else belongs in a std package, where it is readable wika, its contracts are tested, and it reloads like other code.

- **`strings`:** replace, startsWith, endsWith, count, repeat, padStart, padEnd, upper, lower, lines, words, reverse.
- **`lists`:** sort (stable, of numbers or of strings), sortBy, map, filter, reduce, find, any, all, count, indexOf, contains, reverse, unique, flatten, range, sum, min, max. None changes the list it is given.
- **`math`:** pow, exp, log, log2, log10, cbrt, hypot, the trigonometric functions, ceil and trunc are the runtime's own (`src/fmath.cpp`, bound with `extern "wika"`): within 1 ulp of exact, exact where that is representable, and the same bits on every platform (see [Determinism](#determinism)); abs, min, max, clamp, sign, round, isNaN, mix (WGSL's blend, of numbers or vectors), smoothstep, pi and e in wika; dpdx, dpdy and fwidth (each also Fine and Coarse) are a gpu fragment fn's derivatives, 0 elsewhere.
- **`reactive`:** signal (get, set, update, peek), effect, computed, batch, untrack, onCleanup, root. An effect reruns when a signal it read on its last run changes; effects made while one runs belong to it and stop when it reruns.
- **`ui`** (wasm build: the DOM is JavaScript's): el, mount, each, field, check, button, style. A child or prop given as a function shows its current value, and only that part of the page changes when a signal it read does. See [Pages](#pages).

The binary finds `std/` next to the directory it is in (`build/wika` uses `std/`), or at `$WIKA_STD`; the WebAssembly hosts pass its location. `std/x` and a program's own package `x` can both be used. `wika test` checks the contracts of std functions only when the test file is itself in `std/`, so a program's tests don't rerun the library's. `python3 build.py test` runs `std/*/*_test.wika`.

### Pages

`std/ui` builds a page from functions over `std/reactive` signals. There is no virtual DOM and no re-rendering of a whole view. Each child or prop given as a function is an effect that updates its own nodes: text in place, anything else replaced between two markers. A prop whose value comes out the same doesn't touch the DOM. In a view, an element's fixed part (tags, classes, literal attributes and text) is a template, built once and cloned for each use, and only its live parts are wired: a row of the benchmark table is one clone and five calls.

```
import "std/ui"
import "std/reactive" as r
var name = r.signal("")
var clicks = r.signal(0)
ui.mount("#ui", fn() {
  return ui.el("div", {"class": "page"}, [
    ui.field(name, {placeholder: "Your name"}),
    ui.button("Click me", fn(e) { clicks.update(fn(c) { return c + 1 }) }),
    fn() { return "Hi, {name.get()}! You clicked {clicks.get()} times." }
  ])
})
```

- **Elements:** `ui.el(tag, props, children)`. A child can be text, a number, a node, a list of children, or a function whose result is shown and kept current. Props whose names start with `on` are event handlers, which get `{type, value, checked, key}`, and for pointer events `x, y` (from the element's corner), `clientX, clientY` and `button`, with the modifier keys as `ctrl, shift, alt, meta`. A prop given as a function is kept current. `class` is a keyword, but keywords work as map keys and after `.`: `{class: "row"}`.
- **Lists:** `ui.each(items, key, view)` keeps one view per item, reused while the item's key and value stay the same. Changing one item redraws only that item. Reordering moves only the items off the longest run that kept its order (a swap moves two), without redrawing them. Two items with one key are an error. Signals held inside an item, as `examples/hello-ui.wika` keeps each task's `done` and `effort`, update just their part of that item.
- **Running it:** `wika serve`, then open `http://localhost:8000/?file=examples/hello-ui.wika`. The page mounts into `#ui`. Once the program finishes, the page keeps handling its events, and edits reload it. In a file with views, a reload shows the page again with the new code (its `reload()` does, unless the file has its own: call `ui.refresh()` there), keeping state, a view's own too (matched by view and name, in the order they were made). An edit to a top-level `ui.style(...)` replaces the sheet it added. When a reload doesn't compile, or the program hits a runtime error, the dev page shows the error over the page until the next reload that works (the page keeps running the code before). Beside the page, a state panel shows every `state` as it changes: the top-level ones by name, then each view's own (`Counter.n`, `Counter.n#2` for the second made, and so on); lists and maps are cut to 20 items and 3 levels. The timers and effects of the page shown before stop. Under Node, `std/ui/dom.js` uses a small document of its own, so `wika test` can drive a page with `ui.trigger` and read it with `ui.htmlOf` (`tests/specs/hello_ui.wika`).
- **Natively:** `wika`, `wika test`, `wika api` and `wika map` compile a std/ui program too. Its DOM functions are stubs there, so code that doesn't touch the page (a model, a parser, a reducer) runs and can be unit-tested natively; a DOM call, `ui.mount` at the top level included, is a runtime error naming the wasm build (`[host]`). `tests/specs/ui_native.wika` shows it.
- **Game overlays on macOS and web.** `python3 build.py ui` builds the optional Yoga and Core Text backend. `std/uisurface` mounts a shared `std/ui` view in a browser dialog or lays it out in logical points and draws a glyph atlas into a native `std/gpu` frame. A surface supports flex rows and columns, text leaves, ID-bearing buttons and a vertical scrolling region. See [the surface API](std/uisurface/uisurface.api) for its lifecycle. `ui.snapshot(view)` evaluates the current view synchronously and returns a serializable element tree plus a separate table of Wika event handlers. Use a model revision to request a fresh view when game state changes.
- **Publishing it:** `node web/site.mjs app.wika site/` writes a static site any file host can serve: `index.html`, `wika.js`, `wika.wasm` (the compiler and runtime: `build/wika-small.wasm`, which `python3 build.py wasm` makes beside wika.wasm, with the compiler built for size and the runtime for speed: 0.9 MB, about 280 KB compressed, against 1.4 MB and 365 KB), `files.json` (the program's sources, std's included, in one file) and the JavaScript modules it uses. The page's first view is prerendered into `index.html` (the program runs once at build time, under Node, with what it fetches left loading), so it shows before `wika.wasm` arrives: on a 6 Mbit/s connection the dashboard paints at 0.3 s instead of 2.3 s. The page then compiles the program and builds the page again over it (about 130 ms from a local server); `--no-prerender` leaves `#ui` empty. `--copy data` adds files the page fetches itself; `--root dir` lets the program read files above its own directory; `--title` names the page. It runs on one thread (wika.wasm): the threads build needs cross-origin isolation headers most static hosts don't send.

#### Views and state

`state` and `view` compile to the calls above. Diagnostics and editor navigation use the original positions of expressions, including inside handlers and interpolated strings. `WIKA_VIEWS=1 wika file.wika` prints the compiler's lowered form.

```
state name = ""                 // a variable the page follows: reading it subscribes, assigning it updates
class Task { state done }       // a field the page follows, the same way (a field holding a signal, made in init)

view Greeting {                 // an element per line, children in braces
  column .card {
    field "Your name" bind: name
    if name.len() > 0 { text "Hi, {name}!" } else { text .muted "Type your name." }
    button .primary "Clear" on click { name = "" }
  }
}
mount(Greeting)                 // into #ui (else the body), with wika's theme
```

`mount(Card, "#card")` shows a view in one element of a page that is otherwise someone else's, with no theme of wika's; a save redraws it there with the new code, as it does a whole page, so a file of views needs no `reload()` of its own.

- **Elements:** any HTML tag, or wika's own: `row` and `column` (flex, with gaps), `text`, `field` (a labelled text box), `check` (a labelled checkbox). `.name` adds a class; `.name: cond` adds it while cond is true. `name: value` sets an attribute. `bind: s` ties a `field`, `check` or `input` to state `s`, both ways. `on click { ... }` handles an event, given as `e`.
- **Children:** text and expressions (shown and kept current), elements, other views (`Row(t)`), calls (`ui.lineChart(...)`: the result is shown and kept current), `if`/`else`, and `for x in list key k { ... }`, which keeps one view per key, as `ui.each` does. `var x = e` and assignments are statements. A view's arguments are read once: pass a function (`Tile(fn() { return total() })`) for a value that changes.
- **State in a view or function:** `state x = v` inside one is that instance's own signal, as a top-level one is the page's. A table view keeps its sort order and search text this way. `state x = e` takes e as the signal when e is one: `state theme = ui.persist("theme", "light")`, `state total = r.computed(fn() { ... })`.
- **Data:** `var stats = ui.load(url)` fetches without blocking the page: `stats.data()` (JSON parsed, else text), `stats.error()` and `stats.loading()` are followed as state is, and `stats.reload()` asks again. The last data stays while a new request runs, and an answer to an older request is dropped. Given a function (`ui.load(fn() { return "/api/hosts?range={range}" })`), it fetches again when what that reads changes; nil means not yet. `ui.respond(url, text)` answers for the network, for tests and demos.
- **Time and the address:** `ui.every(s, f)` and `ui.after(s, f)` run f later, until the view that started them goes away. `ui.path()` is the address after `#` (`/` if none), `ui.go("/hosts/3")` changes it, and `ui.at("/hosts/:id")` is `{id: "3"}` while the address matches, else nil: `if ui.at("/hosts/:id") != nil { Host(ui.at("/hosts/:id").id) }`. `link to: "/hosts" "Hosts"` is a link there, with class `active` while the page is there. `ui.persist(key, v)` is a signal saved in the browser's storage.
- **Forms:** `var f = ui.form({email: "", plan: "free"}, {email: fn(v) { return v.has("@") ? nil : "Enter an email address." }})` holds the fields and their rules (a rule returns what's wrong, or nil). `field "Email" bind: f.at("email")` shows the field's error under it once the field has been left, or once a submit was tried, and marks it `aria-invalid`. `choice "Plan" bind: s { option ... }` is a labelled select and `area "Notes" bind: s` a labelled text area. `form on submit { f.submit(save) }` calls `save(values)` only when every rule passes; `f.valid()`, `f.values()` and `f.reset()` do what they say. A form's submit never reloads the page.
- **Dialogs and toasts:** `dialog bind: open { ... }` shows its contents modally while `open` is true; Escape or a click on the backdrop sets it false. `ui.notify("Saved.")` shows a message at the bottom of the page for five seconds, with a Dismiss button.
- **Tables, tabs and menus:** `table rows: people columns: COLUMNS search: query on pick { chosen = e.id }` is a table whose headings sort it (click again for the other way), filtered to the rows with `query` in a cell; a column is `{key, label}`, plus `num: true` for figures, `value: fn(row)` to compute one, `show: View` for what the cell shows. `tabs bind: tab { tab "Overview" { ... } tab "Logs" { ... } }` shows one panel at a time (the arrow keys move between tabs; a panel is made when it's first shown). `menu "Actions" { button "Rename" on click { ... } }` opens a list of items under its button (a popover: a click outside or Escape closes it). `ui.table`, `ui.tabs` and `ui.menu` are the same as functions. An attribute's value may be a function, `rowId: fn(p) { return "p{p.id}" }`.
- **Files:** `files bind: picked accept: "image/*" multiple: true { "Drop photos here, or choose" }` is a box that takes files chosen or dropped on it (class `over` while they're dragged over it), setting `picked` to a list of `{name, size, type, file}`. `ui.readText(f)` and `ui.readUrl(f)` read one, `ui.preview(f)` is an address that shows it at once (an `img src:`), and `ui.upload(url, f)` sends one, or `ui.upload(url, {photo: f, caption: "..."})` a form. Each read or upload is a task: `data()`, `error()`, `loading()`, `progress()` (0 to 1) and `stop()`, followed as signals are. `ui.size(2500)` is "2.5 KB".
- **Long lists:** `ui.rows(items, 34, fn(x) { return Row(x) }, {id: "log"})` scrolls through any number of rows of that height, with only those in sight (and a few either side) on the page; give the box a height (class `rows`).
- **Charts:** `ui.lineChart(series, {labels, height})` (series: `[{label, values}]`, with a legend, gridlines and a y axis from 0), `ui.barChart(items, {unit})` (one bar across per `{label, value}`, largest first if you sort them) and `ui.sparkline(values, props)`. Each takes a list or a function of one and keeps up. SVG tags (`svg`, `path`, `rect`, `circle`, `g`, ...) work in views too; `ui.svg(tag, props, kids)` makes one. Colors come from `--c1`..`--c6`.
- **The theme:** `mount` adds a style sheet that makes the elements above, buttons and inputs look finished, light and dark (`--bg`, `--fg`, `--muted`, `--line`, `--accent` and `--radius` are CSS variables to override); `.title`, `.muted` and `.primary` are its classes for headings, quiet text and the main button. `examples/views.wika` is the hello-ui task list as views. `examples/garden.wika` is a whole app: a season's plants bed by bed, with a list grouped by stage, a board, search and filters, an editing drawer with selects and a notes journal, dark mode, and a layout that follows its own width (container queries). `examples/dashboard.wika` is an on-call board: data from a URL with a loading and a failed state, numbers that move every few seconds, pages by address, a sortable and searchable table, line and bar charts, a form in a dialog that checks what's typed, toasts, a log of 20,000 requests that scrolls smoothly, and a saved dark mode.
- **Limits, for now:** state is per file; a local or parameter of the same name hides it. Another record's or class's field with a state field's name stays a plain field (it is checked when read, so `self.f` in the declaring class is the fast way). An element's props stay on its line. `bind:` works on `field`, `check`, `input`, `textarea` and `select`; `class: expr` adds classes from an expression; class names may contain dashes.

### Error codes

Every error the compiler or runtime raises ends with a stable code naming the rule it broke: `undefined name 'x' [undefined-name]`, `index 3 out of range (len 1) [index]`, `the caller broke f()'s contract: requires n > 0 (n is 0) [requires]`. `--json` records carry it as `"code"`. A code is never renamed or reused, so tools and agents can key on it instead of the wording, which may improve. `wika explain index` prints a code's rule and fix; `wika explain` lists them all. The value a `catch` receives is the message alone, and what a program throws itself has no code. `tests/specs/codes.wika` raises every code, and the build checks that each code the source uses is registered in `src/errors.cpp` and raised there.

### wika map

`wika map main.wika` prints the layout of a program: each package, the files of it the program uses, and every top-level declaration, with line ranges, in wika syntax. It is generated from the sources each time, so it is never stale and never committed. It is for readers who want to know where things are before reading any code, such as an agent picking where to work.

```
pkg app 0.0.0  // wika.pkg
  main.wika
    import "geom"  // 1
    fn main()      // 3-9
pkg geom 0.3.0  // ../geom/wika.pkg
  js draw draw.js  // line, fill
  geom.wika  // root
    pub import "./vec.wika"  // 1
    pub fn area(r)          // 3-5
    fn hidden()             // 6
  vec.wika
    pub class Vec    // 1-4
      var x = 0      // 2
      fn len()       // 3
```

`--effects` also says what each function that declares no effects does, worked out from its code: the effects it performs, in its own lambdas too, and through every function and method it calls. It is off by default, since most readers want only the layout; name a file to keep it short (`wika map --effects main.wika world.wika`). `does nothing` means it could be declared `!`; `does io, clock` means `! io, clock` would hold. Some calls can't be followed all the way, and the map says so:

```
fn apply(xs, f)  // 12, does what f does                 (it calls its parameter f: what the caller passes)
fn stored(m)     // 16, does what it calls through values (m.cb(), a field, a variable: code made elsewhere)
fn says(h)       // 11, does nothing; .shout() may do io  (h's class isn't known: every class's shout() is counted)
```

A method call on a value whose class is known (a typed parameter, `self`, a local made by `C(...)`) counts that class's method and its subclasses' overrides. A function that declares effects does at most those, since the runtime holds it to them, so the map shows its declaration instead.

Private names are included; contracts are not (the source and the `.api` have them). The map and the `.api` come from the same reading of the source, so they always agree. `--pub` shows only what other packages can use: each package's interface, and the `pub` names of files in no package. `--json` prints one object per line (`{"type":"fn", "package", "file", "name", "in", "pub", "sig", "line", "end", "hash"}`; `hash` is of the declaration's text, so it changes when the declaration is edited, not when it moves, plus `package`, `module` and `file` records). A function or method also has `"deep"`: a hash of its text and the text of every function and method it may call, followed as `--effects` follows calls, so it changes when anything that code runs is edited; `"deepOpen": true` when it calls a parameter or a value whose code it can't see, which the hash doesn't cover. With `--effects`, a function that declares no effects also has `"does"` (effect names), `"doesWhatParams"` (parameter names), `"callsValues"`, `"mayDo"` and `"mayVia"` (method names). `--json` prints all of what is asked for: the budget below is for reading.

`--gpu` says, of each function, whether it is a gpu fn, could be one (its numbers would be f32s), or couldn't, with the line that stops it; and how exact it would be: `exact` (the same bits on the CPU and any GPU), `within tolerance` (a `sin`, a division, a multiply-add a GPU may fuse: the line that makes it so), or `order-dependent` (float atomics, subgroup sums). With `--profile run.prof` it adds how often each one ran per frame, what std/gpu's parity checks found on the GPU that ran it, and where std/gpu's buffers go (written by the CPU, used by dispatches or draws, read back). [docs/profile.md](docs/profile.md) has the details.

**Big programs.** The map fits in a budget, 64k tokens unless `--budget n` says otherwise (`--budget 8k`; `0` is no limit; tokens are counted as 2.3 characters each, a run of spaces as one, a little more than tokenizers make of it). When all of it doesn't fit, it shows less, the most that fits of: top-level declarations (a class's members counted, not listed, and no private imports), then files (each with its lines and declarations counted), then packages (each with its files, lines and declarations counted). A note at the top says which, and how to see more:

```
// the whole map is about 180k tokens, over the 64k budget, so this shows files only.
// For more, name packages, files or declarations (wika map main.wika world.wika crowd.wika; parts of names and globs work too) or set --budget (0: no limit).
pkg rpghero 0.1.0  // wika.pkg
  combat.wika  // 241 lines, 34 declarations
  world.wika   // 961 lines, 122 declarations
```

**Names.** Words after the file keep what they name, all of it within the budget: `wika map main.wika world Hero.attack net`. Each word keeps a package (all of it), a file (by path, `net/wire.wika`, or by name, `wire`), or a declaration (`attack`, or `Hero.attack` for a member; a class comes with its members, and a member with its class). Case doesn't matter. A word's exact matches win; with none, it keeps every name it is part of (`att`: `attack`, `Hero.attackRange`, `combat/attacks.wika`); with none of those either, every name with its letters in order from the start of a word (`hatk`: `Hero.attack`), which the map's first line says it did. When exact matches hide names the word is part of, a note lists them; `*` makes a glob (`*attack*`, `fly*`, `Hero.*`) to ask for them. A test is found by words of its name, never by letters. A word that matches nothing gets a note (`// nothing matches 'nett'`); when no word matches, nothing is printed and the exit status is 1.

**Programs that don't compile.** The map is read from the source, so a compile error doesn't stop it (natively; on wasm it does): the errors go to stderr, and the map shows the files the program's imports reach (the compile `wika check` runs follows them past errors), with a first line saying so (`// it doesn't compile (wika check main.wika lists why), so this map is read from the source alone: ...`; with `--json`, on stderr). It can miss a file only a broken import names, and `--effects` needs a program that compiles.

## Fibers

A fiber runs a function on a stack of its own. `yield` suspends it from any depth of calls, not just its top function, and hands a value to whoever resumed it.

```
fn walk(node) {                      // yields from inside a recursion
  if node == nil { return }
  walk(node.left)  yield node.value  walk(node.right)
}
var it = fiber(fn() { walk(tree) })
for v in it { print(v) }             // for-in resumes until the fiber returns

var f = fiber(fn(first) { var total = first while true { total += yield total } })
f.send(10)  f.send(5)                // -> 10, 15: send(v) resumes and becomes yield's value
f.resume()  f.done()                 // resume() sends nil
```

An error inside a fiber ends it and is raised again in its resumer. Each fiber has its own effect handlers and allowed effects (see [Effects](#effects)). Switching costs about as much as a function call: callee-saved registers are saved on one stack, and the stack pointer moves to the other. Hot reload sees suspended fibers' frames, so code they will return into is kept.

## Isolates and channels

An isolate runs a function in parallel with the rest of the program, on a stack and a heap of its own. Isolates share no objects, so there are no data races to write: they communicate by sending values over channels, and each value sent is copied.

```
fn crunch(jobs, results) ! chan {
  for job in jobs { results.send(score(job)) }   // for-in receives until the channel is closed and empty
}
fn main() {
  var jobs = channel(64)       // holds up to 64 values: send waits while it is full
  var results = channel(64)
  var ws = []
  for i in 0..cores() { ws.push(spawn crunch(jobs, results)) }
  for j in work { jobs.send(j) }
  jobs.close()
  var total = 0
  for i in 0..len(work) { total += results.recv() }
  for w in ws { w.join() }
}
```

- **`spawn f(args)`** starts an isolate running `f(args)` and gives its task. `f` is a function value: a name, a field, or a lambda (`spawn fn(n) { ... }(4)`). `task.join()` waits for it and gives its result; if it failed, `join` raises its error, with its frames and the line of the `spawn`. `task.done()` says whether it has finished.
- **What an isolate starts with:** a copy of the spawner's globals as they were at `spawn`, the copied arguments, and the effects the spawner may perform. What it changes stays its own.
- **`channel(n)`** holds up to `n` values. `send(v)` waits while it is full; `recv()` waits while it is empty. `channel(0)` hands each value over directly: `send` waits until a receiver has taken it. `close()` ends it: what is in it can still be received, then `recv()` raises and a `for` loop over it ends. `tryRecv()` gives nil instead of waiting.
- **Sending copies.** Strings, lists, maps, instances and closures are copied into the receiver's heap, with their sharing and cycles: a list holding one map twice arrives holding one copy twice. Functions and classes are compiled code, shared by every isolate, so they are not copied. A channel or a task is sent as itself. A fiber can't be sent.
- **Effects.** `spawn` performs `spawn`, and every channel or task operation performs `chan`, so a function's declared effects say whether it can start isolates or wait on one: `fn log(msg) ! io` can't send to a channel.
- **Atomic blocks.** A `send` inside `atomic { }` happens when the block commits, and never if it rolls back, so no isolate sees a message from a block that didn't happen. `recv`, `join` and `spawn` inside one are errors: waiting would hold the block open, and a started isolate can't be taken back.
- **Deadlocks are errors.** If every isolate of a program is waiting on the others, none can ever go on. Each raises an error that names every isolate, what it waits in and where, instead of hanging.
- **Nothing is lost.** When `main()` returns, the program waits for the isolates it started. An isolate that failed with nothing joining it fails the program, with its error. If `main()` fails, the others are stopped. `wika test` does the same at the end of each test.
- **Scheduling.** A program's isolates run on a pool of up to `cores()` threads (`--threads n` sets another size); `main()` keeps its own. An isolate that waits lets others run on its thread, and one that computes for 10 ms while another on its thread is ready gives way at its next loop iteration or call. Thousands of isolates are fine. A call that blocks its thread (`sleep`, `exec`, `fetch`) holds up the isolates that share it.
- **Tests replay.** `wika test` runs each program's isolates on one thread, switching between them at channel operations (and `print`) as a generator seeded with 1 decides. Every run interleaves them the same way, so a test that spawns passes or fails the same every time, and `--changed` can reuse its result. `--seed n` tries another interleaving; a failing test names its seed. `wika --seed n prog.wika` runs a program the same way.
- **Speed.** An isolate costs a stack (8 MB reserved, touched as used) and a VM block (its globals and inline caches); code compiled by one is used by all. `bench/mandelbrot_par.wika` on 8 isolates runs about 7 times as fast as on one. Spawning copies every global, so keep large data out of globals that workers don't need, or send it.
- **Hot reload.** Under `-w`, a reload stops every isolate at a safe point (a loop iteration or call, or where it waits), patches the code once, then has each run the new top level and `reload()` in its own transaction. If any of them fails, every isolate rolls back and the old code returns, as for a failed reload with one isolate. `main()` reloads even while it waits on a channel or a task.
- **In wasm** wika.wasm (Node, a browser, a Cloudflare Worker) runs a program's isolates on its one thread, taking turns, seeded as `wika test` runs them natively (by 1, or `--seed n`): the same program interleaves the same way every run. Each isolate is a wasm stack of its own, switched with JSPI. **wika-mt.wasm**, the threads build (`python3 build.py wasm --threads`; `WIKA_WASM=build/wika-mt.wasm node web/run.mjs prog.wika`), runs them in parallel as natively: a pool of up to `cores()` threads (`--threads n`), each a Node worker, over one shared memory; `wika test` is seeded there too. It needs shared memory: Node, or a cross-origin isolated page (`wika serve` sends the headers, and the page then runs wika-mt.wasm, every thread a worker, the main isolate's too; `?threads=0` runs wika.wasm), not a Cloudflare Worker. In wika-mt.wasm a reload under `-w` stops the isolates and reloads each, as natively; in wika.wasm it waits until the isolates `main()` started have ended. See phase 5 in `docs/isolates.md`.

### Parallel for

```
var img = u8s(w * h)
parallel for i in 0..w * h { img[i] = pixel(i % w, i / w, scene) }   // every core; then the next line
```

- **The iterations run on the pool's isolates at once,** a block at a time, and the loop ends when all have. A
  mandelbrot of 1200×800 into a `u8s` takes 65–95 ms instead of 525 ms on 12 cores (a loaded machine).
- **Its result is a plain `for`'s, on every run, machine and core count.** The body writes its results to buffers,
  each only at `[i]`: one it writes (as `name[...] =` in the body) it can't read or write at any other index. What it
  reads from outside (`scene`, other buffers, the globals) is a frozen copy: changing one raises. It can't assign a
  variable from outside it, `return` or `break` (compile errors), and it performs no effects (no `print`, `random`,
  channels). An error is the one at the lowest i that fails: `parallel for, at i = 7: ...`.

### Frozen values

```
var scene = freeze(loadScene())          // a deep copy that never changes
for i in 0..8 { spawn render(scene, i) }  // each isolate reads the same one: nothing is copied
```

- **`freeze(v)` copies v once, into memory every isolate reads.** Sending a frozen value, to `spawn`, a channel or a
  `parallel for`, passes a pointer instead of copying it, however big it is. Changing one raises (`[frozen]`);
  `thaw(v)` gives a copy you may change, and `isFrozen(v)` says which you have.
- **What freezes:** numbers, strings, lists, maps, instances, closures and buffers. A part already frozen is shared,
  not copied again. Not channels, tasks, fibers or js values, and not a value that contains itself.
- **A frozen value goes when nothing holds it:** no isolate reaches it, no message carries it, and no other frozen
  value contains it. `frozenCount()` is how many frozen objects are alive.

### Shared vars

```
shared var hits = 0
shared var cache = {}
fn remember(k, v) { atomic { var c = thaw(cache)  c[k] = v  cache = c } }
spawn remember("a", 1)  ...  atomic { hits += 1 }  ...  print(hits)
```

- **One variable for every isolate,** for the rare state that really is global: a counter, a cache. Other globals
  are copied into each isolate; a `shared var` isn't. It holds frozen values: assigning one freezes a copy, so no
  isolate can change what another is reading.
- **Assigned only inside `atomic { }`,** whose blocks become transactions across isolates. A block reads one
  consistent snapshot, and commits only if no shared var it read changed meanwhile; otherwise it is rolled back and
  runs again, its function's locals as they were, until it commits. So `atomic { hits += 1 }` from 8 isolates at
  once loses no update. Outside `atomic`, reading one gives the latest committed value.
- **Cost:** about 0.4 µs for an uncontended `atomic { hits += 1 }`, 1.6 µs with 8 isolates contending, and 30 ns for
  a read outside `atomic`. A `parallel for`'s body can't read or assign one (its result would depend on timing).

## C functions

```
extern fn hypot(num, num): num       // any C function in the process (libc, libm, system frameworks)
extern fn getenv(str): str
extern "libsqlite3.dylib" fn sqlite3_libversion(): str   // or from a library
print(hypot(3, 4))
```

Types: `num` (double), `int` (32-bit), `long` (64-bit), `ptr` (a pointer, as a number), `str` (a `const char*`; a returned one is copied, NULL becomes nil). The return type defaults to `void` (nil). Up to 7 parameters; variadic C functions such as `printf` are not supported. A call is a thunk that branches to one generic marshaller: integer and floating-point arguments travel in separate registers (`x0`–`x7` and `d0`–`d7`), so passing all of them suits every signature. Arguments are type-checked, but what the C function does with them is not.

A call performs `io` (see [Effects](#effects)). A bare `!` after the signature declares that the function performs nothing, so code that may not perform `io` can call it: `extern fn sin(num): num !`. Like the types, this is the declaration's promise, not something wika can check.

## Foreign modules

A package can include JavaScript, WebAssembly and C, listed in its `wika.pkg` and bound with `extern <module> fn`:

```
// wika.pkg
name auth
js jwt ./jwt.js              // a JavaScript module (wasm build)
wasm zlib ./zlib.wasm        // a WebAssembly module (wasm build)
c jwt libjwt.dylib           // a C library (native build): the same name, for the other target

// auth.wika
extern jwt fn sign(any, str): str
extern zlib fn crc32(int, int): int
pub fn token(user) { return sign({"sub": user.name, "roles": user.roles}, secret) }
```

Each build binds the version it can load: the native build uses `c`, the wasm build uses `js` or `wasm`. A module the build can't load still compiles, as stubs: the program's other code runs, so a native `wika test` can test a std/ui program's logic, and `wika api` and `wika map` work on it. Calling a stub is a runtime error that says where it runs and which version to add (`dom.create() is JavaScript (std/ui's dom.js), which only the wasm build loads: run this in a browser or with node web/run.mjs [host]`). Mistakes are compile errors: a module the package doesn't list, a function the module doesn't export, or a type a wasm module can't take.

Into JavaScript, besides the C types:
- **`any`** copies data. Numbers, strings, bools, nil (`null`), lists (arrays) and maps with string keys (objects) are copied both ways, nested as deep as they go. A JS object that is not plain data, such as a class instance, a DOM node or a function, comes back as a handle (`<js value>`). Wika code can keep a handle, compare it, and pass it back to JavaScript, which gets the same object. When wika no longer holds it, JavaScript can collect it. A wika instance or fiber can't cross: pass a map.
- **`fn`** passes a wika function, which JavaScript gets as a function. If JavaScript calls it during the extern call, as `Array.map` does, it runs at once and returns its result. If JavaScript calls it later, from an event or a timer, it runs at the program's next safe point, and the call returns a Promise of its result. JavaScript may call it as long as it keeps it.
- **Promises.** If a JS function returns a Promise, the wika code that called it waits for the result, as `sleep()` does, without blocking the page. In a fiber, the fiber and its resumer wait.
- **Exceptions.** A JS exception becomes a wika error (`sign(): invalid key`), which `try` catches.

A wasm module's functions take and return numbers (`long` is a BigInt on the JavaScript side). A C module is a library loaded by `dlopen`, and works as described in [C functions](#c-functions).

**Threads.** Where isolates run on threads of their own (wika-mt.wasm), a module's functions run on the thread that calls them, which loads the module itself, as Emscripten runs JS library functions: each thread has its own copy of the module's state, and handles (`<js value>`) are its own. A module that needs the page, as std/ui's DOM functions do, says so in `wika.pkg` with `main` (`js dom ./dom.js main`): in a browser, its functions run on the page's thread, and the thread calling waits. So do globals only the page has (`document`, `alert`). Wika functions they're given work as above; one called later (an event's handler) runs on the program's main isolate. In Node, the main thread runs the program's main isolate and can't serve calls, so `main` modules load on each thread too. The page's `?proxy=all` sends every module and global there instead, and `?proxy=none` sends nothing (wika.js's `proxy` option).

**Hot reload.** Under `-w`, a module's file is watched with the rest of the program. When it changes, it is loaded again, and the wika functions bound to it call the new version, with no restart. If the new version doesn't load (a syntax error), the old one stays in place and the error is printed. `wika map` lists each module and the functions bound to it.

## Graphics

One window with a pixel buffer; colors are `0xRRGGBB`. AppKit is loaded only when `window()` is first called.

```
window(320, 240)                     // open (or resize) the window; coordinates are pixels, top-left origin
while present() {                    // show the frame, handle input, wait for the next 1/60 s; false once closed
  clear(0x202040)
  rect(x, y, w, h, 0x40a040)
  circle(x, y, r, 0xffcc00)
  if key("left") { }                 // held keys: "a".."z", "0".."9", "space", "enter", "escape", "tab", arrows
  if mousedown() { print("{mousex()},{mousey()}") }
  for t in touches() { circle(t.x, t.y, 20, 0xffffff) }  // fingers down, in a page ({id, x, y}; none natively)
}
```

`screensize()` is `[w, h]`, what a window could fill: in a page its viewport, natively the screen less its menu bar and dock. A game that fits the screen checks it each frame and calls `window()` again when it changes (a phone turned sideways); std/gpu follows the new size.

`build/wika -w examples/paddle.wika` is a small game to live-code.
`build/wika examples/flock.wika` is a simulation that runs the same everywhere. Its boids' behaviours are ordinary functions, each run under a step budget, so a behaviour that loops forever (hold space) is cut off on the same tick everywhere. Its test blocks (`wika test examples/flock.wika`, run by both suites) check that a seeded run's state matches a fingerprint, every bit, natively and in wasm.

## Buffers

`f64s`, `f32s`, `u32s`, `i32s` and `u8s` hold numbers packed as C and the GPU want them: 64- or 32-bit floats, 32-bit whole numbers (unsigned or signed), or bytes, in memory outside every heap.

```
var b = f32s(4)                      // 4 zeros; also f32s([1, 2, 3]) or f32s(another buffer)
b[0] = 0.1                           // stored as an f32: b[0] is now 0.10000000149011612
for x in b { }                       // b.len(), b.slice(1, 3) (a copy), b.bytes() (16), b.fill(x), b.toList()
u8s(1)[0] = 256                      // error: cannot store 256 in u8s: it holds whole numbers from 0 to 255
fn sum(xs: f32s): num { ... }        // each is a type too
extern fn memset(ptr, int, long): ptr
memset(u8s(8), 0, 8)                 // a ptr parameter gets the buffer's bytes
var t = spawn work(xs)               // moves xs: using it here raises until it comes back (xs = t.join())
```

**Vectors** are immutable values of 2, 3 or 4 f32 components: `vec2f(x, y)`, `vec3f(x, y, z)`, `vec4f(x, y, z, w)`, one number for every component (`vec3f(0)`), or numbers and vectors joined (`vec4f(v.xyz, 1)`), as WGSL's constructors take them; `unpack4x8unorm(k)` is a u32's four bytes, low first, each from 0 to 1. `f32s(v)` copies a vector’s components into a buffer. `v.x` (`y z w`, or `r g b a`) reads one number; `v.xy`, `v.zyx` make a new vector. `+ - * / %` work elementwise on vectors of the same size or on a vector and a number (`v * 2`, `1 - v`). `v.length()`, `v.dot(w)`, `v.distance(w)` (the length of v - w), `v.normalize()`, `v.cross(w)`.

- **Fixed length, checked stores.** A non-number, or a number a whole-number buffer can't hold, is an error rather than a value wrapped or clipped. They print as `f32s[1, 0.1]` (an f32 with the fewest digits that give it back), become arrays of numbers in `json` and for JavaScript, and an `atomic` block that fails puts their contents back.
- **Compiled inline.** `b[i]` on every type is compiled like a list's (a load widens to a double; a store converts, checking the value fits): on an `f32s`, about 3.7 ns for a load, add and store natively against 9 ns through the runtime (wasm: 10 ns against 37). The collector never scans or moves their numbers.
- **Shared views.** `b.as(u32s, at?, n?)` reinterprets a buffer in little-endian order. The byte offset defaults to zero. The view must start at an aligned address, and its optional element count defaults to all remaining bytes when they fit exactly. Writes are visible through every overlapping view.
- **Sending moves one.** A buffer sent over a channel, passed to `spawn` or returned to `join()` is not copied: the receiver gets the same memory, and all of the sender's views are invalidated (using one raises "was sent to another isolate"). So one isolate at a time uses a buffer, and none can race on it. A spawned isolate's copy of the globals doesn't take their buffers (pass one as an argument). A buffer can't be sent inside `atomic { }`, since a move can't be undone.
- `==` compares the backing allocation, byte range and element type; `expect a == b` compares what they hold, as for lists.

## GPU

`std/gpu` reaches the GPU through WebGPU: [Dawn](https://dawn.googlesource.com/dawn), Google's implementation, which runs on Metal on macOS. `python3 build.py gpu` downloads a pinned Dawn release once and builds `build/libwikagpu.dylib`, a small C library over it that `std/gpu` binds as a foreign module. Shaders are WGSL, written in wika strings (`\{` for each `{`).

```
import "std/gpu"
var Vertex = gpu.layout({pos: "vec2f", color: "vec3f"})   // fields in the shader's order: f32 vec2f vec3f vec4f mat4x4f
var Frame = gpu.layout({angle: "f32"})

window(640, 480)
var g = gpu.open(nil)                                       // on the window; gpu.open({headless: true, width, height}) draws offscreen
var verts = g.vertices(Vertex.pack([{pos: [0, 0.6], color: [1, 0, 0]}, ...], false))   // packed tight, as vertices
var frame = g.uniform(Frame)                                // one struct, laid out as WGSL lays out uniforms
var tri = g.render({shader: SHADER, vertex: "vs", fragment: "fs", layout: Vertex, bind: [frame]})
while present() {
  frame.set({angle: clock()})
  g.frame(0x101020).draw(tri, verts, 3)                     // present() shows it
}
```

- **Compute:** `g.compute({shader, entry: "main", bind: [buffers], size: 64})` and `g.run(p, n)` run `ceil(n / size)` workgroups. `g.storage(f32s)` makes a buffer a shader can read and write, which a draw can also use as vertices. `buf.read(nil)` waits for the GPU and gives its contents as `f32s`.
- **Depth:** `g.render({..., depth: true})` keeps a fragment only if it is nearer (its position's z, 0 to 1) than what the frame already has there, so 3D scenes draw in any order. Each frame has a depth buffer, cleared with its color; pipelines without `depth` ignore it, as before.
- **Layouts:** `layout.pack(maps, asStruct)` fills an `f32s` from maps, checking each field (`[2].color must be a list of 3 numbers (vec3f)`): packed tight for vertices, or with WGSL's alignment for uniform and storage buffers (a `vec3f` takes 4 floats there).
- **Errors** are wika errors that say what went wrong, with WGSL's own messages and line numbers for a shader: `gpu shader: 1:56: expected ';' for return statement`. A bad handle or binding is an error, not a crash.
- **Headless:** `gpu.open({headless: true, width: 64, height: 64})` draws into a picture of its own, which `g.pixels()` reads back as `u8s` (RGBA, rows top first). `std/gpu/gpu_test.wika` tests compute and drawing this way.
- **Hot reload:** opening the GPU again, as a reloaded `main` does, gives the same one, and a shader whose text is unchanged is not compiled again, so an edited shader is rebuilt and the rest kept.
- **Handles** are freed with `.free()` (buffers and pipelines), not by the GC.
- **In the browser** (`wika serve`, then `?file=examples/gpu_triangle.wika`) it uses the browser's WebGPU instead: `std/gpu/gpu.js`, the same flat API as the C library, declared `main` so that in the threads build it runs on the page's thread. A `ptr` argument is an address in wika's memory, which wika.js (or, for the page, browser.js) puts in a module's exported `wika` object; in the threads build that memory is shared, so the page reads and writes what the worker sees. WebGPU's Promises (the device, reading back, a shader's messages, error scopes) suspend the calling wika code, so every call is synchronous for wika. `gpu.open(nil)` puts a WebGPU canvas in the window's place, with the same size and input, and `present()` shows its frame instead of the pixel buffer. The canvas uses the browser's preferred format, not sRGB, as natively, so colors match. `?file=std/gpu/gpu_test.wika&test` runs the tests on the page. Under Node there is no WebGPU, so `gpu.open()` fails with an error that says so.

### Shaders in wika: `gpu fn`

A function declared `gpu fn` also runs on the GPU. On the CPU you call it and test it like any function, and it computes what the GPU does: wika translates it, when it compiles, to one typed form that both its WGSL (which `std/gpu` runs) and its CPU run come from, so numbers are f32 there too, rounded at every step (`third(1)` of `x / 3` is 0.3333333432674408, not 1 / 3), and u32s wrap. Built-ins that WGSL lets the GPU round its own way (`sin`, `smoothstep` and the like) can differ from the CPU by an ulp or so; arithmetic matches exactly. An expression of literals alone (`1 / 3`) is computed in double and rounded once, as WGSL computes its abstract floats. `x ** 2` (or 3, 4) is `x * x`; another power is WGSL's `pow`, which has no result for a negative `x` (NaN on the CPU, as GPUs give). As WGSL requires, a gpu fn with a result returns on every path, and a u32 shifts by a literal from 0 to 31.

```
import "std/gpu"
import "std/math" as math

gpu fn sky(uv: vec2f, sun: vec2f, t: f32): vec4f {     // uv: (0, 0) top left to (1, 1) bottom right
  var glow = 1 - math.min((uv - sun).length() * 3, 1)
  return vec4f(glow, glow * 0.6, 0.3 + 0.2 * math.sin(t), 1)
}
gpu fn fall(v: vec2f, dt: f32): vec2f { return vec2f(v.x, v.y - 9.8 * dt) }

while present() { g.frame(0).paint(sky, [vec2f(0.5, 0.3), clock()]) }   // each pixel
g.map(fall, velocities, [1 / 60])                                       // each element of an f32s or storage Buffer
expect sky(vec2f(0.5, 0.3), vec2f(0.5, 0.3), 0) == vec4f(1, 0.6, 0.3, 1)   // the same function, on the CPU
```

- **What it takes:** numbers (`f32`; `num`, which is f32 there too, gets a note: `wika check --fix` renames it), whole numbers (`u32`, `i32`), `bool`, `vec2f` / `vec3f` / `vec4f`, `mat2x2f` / `mat3x3f` / `mat4x4f`, and struct types (the file's, or `x.Name` of a file it imports as x), for every parameter (each needs its type) and the result. In the body: `var` (optionally typed, `var k: u32 = ...`), assignment (`+=` too), a local vector's component (`v.x = 1`, `pos.y += h`, `q[axis] = 0.5` by index), `if` / `else if` / `else`, `match` on a u32 (WGSL's `switch`; an arm's range is listed out, up to 256 numbers), `while`, `for i in a..b`, `return`, `break`, `continue`, and `;` between statements on one line; arithmetic, comparisons, `&& || !`, `?:`, `**`, and `& | ^ << >>` on u32s; the file's gpu vars (and an import's, `x.NAME`), tables indexed as `T[i][j]`; `v.x` and swizzles; a matrix's columns `m[i]`; a struct's fields; calls of other gpu fns of the same file or of a file it imports (`x.name(...)`, which brings that fn's WGSL along), of `sqrt`, `floor`, `int`, `vec2f`/`vec3f`/`vec4f` (with their shorthands), `mat2x2f`/`mat3x3f`/`mat4x4f` (from columns), `unpack4x8unorm`, of std/math's `sin cos tan asin acos atan atan2 exp log log2 pow abs min max clamp sign ceil trunc fract mix smoothstep` and `math.pi`, in a fragment's code std/math's derivatives `dpdx dpdy fwidth` (and `dpdxFine`, `dpdxCoarse`, ...), and the vector methods `length dot distance normalize cross`.
- **What it can't:** anything else is a compile error that says what to write instead (`[gpu]`): strings, lists, maps, lambdas, globals other than gpu vars (`pass K in as a parameter`), other functions, recursion (the GPU has no stack), a condition that isn't a bool (`if x != 0`), comparing vectors, `+` on matrices, `?:` between matrices or structs (use `if`), setting a struct's field (make a new one, `s = {...}`), `match` on an f32 (declare it `u32`), and `break` or `continue` inside a match arm (WGSL's `switch` would take them: set a flag).
- **`u32`:** a type anywhere (`fn f(x: u32)`): a whole number from 0 to 2^32 - 1, checked like any type. In a gpu fn a whole-number literal is f32 or u32 by what it meets (`k & 15` is `k & 15u`). u32s stay u32 through `& | ^ << >> + * %`; `-`, `/`, `**` and anything mixed with an f32 compute in f32, as wika computes every number, except that a quotient of two u32s (or i32s) wanted as one (`buf[v.index / 36]`, `var k: u32 = a / b`) is their whole division, as `u32(a / b)` is in wika (toward zero; `a / 0` is `a`, WGSL's). Where a u32 is wanted (a u32 parameter, var or result, a bitwise operand, a table index) an f32 becomes one with `u32()`, which drops the fraction (and clamps a negative to 0); `+` and `*` wrap past 2^32 - 1. The CPU does the same. A local takes its first value's type: one that held a u32 can't be given an f32 unless it is declared `var k: num`.
- **`i32`:** a type anywhere, a whole number from -2^31 to 2^31 - 1. In a gpu fn i32s stay i32 through `+ - * %` (wrapping; `%` takes the divisor's sign, as wika's does) and `& | ^ << >>` (`>>` keeps the sign), and `math.abs`, `min`, `max`, `clamp` and `sign` of i32s are i32s; `/`, `**` and anything mixed with an f32 compute in f32. An i32 and a u32 don't mix: `var k: i32 = u` makes one the other (the same bits). `i32()` of an f32 drops the fraction. `match` takes an i32 too, with negative arms (`-1 { }`).
- **Local lists:** `var a = [1, 2, 3]` (its first element's type; `var a: list<u32> = [...]` to say), or `f32s(n)`, `u32s(n)`, `i32s(n)` of n zeros (n written out, up to 65536), of numbers, vectors, matrices or structs: WGSL's `array<T, n>`. Read `a[i]` and `a.len()`, and set `a[i] = e` (`+=` too). WGSL copies an array where wika shares a list, so a gpu fn doesn't copy, pass or return one. An index past the end is an error on the CPU.
- **`gpu var`:** a constant the file's gpu fns read: a number or a table of them, written out (`gpu var INKS: list<list<u32>> = [[0x12, 0x34], [0x56, 0x78]]`; untyped, numbers are f32). It becomes a WGSL `const`; on the CPU it is a frozen var, and assigning it is a compile error, so both see the same values. Tables are rectangular.
- **Matrices:** `mat3x3f(c0, c1, c2)` takes its columns; on the CPU a matrix is an immutable value, indexed by column. Assigning `m[i] = col` on a matrix variable replaces its value. Matrix multiplication uses f32 arithmetic in column-major order: `m * v`, `v * m`, `m * m`, `m * k`. `v.x = e` and `v[i] = e` make a new vector on the CPU, so another local that held `v` keeps its value, as in WGSL.
- **Structs:** a `type Part = {center: vec3f, lit: f32}` in the gpu fn's file (or an imported one, `x.Part`) is WGSL's `struct Part`, its fields in the order written (so it lays out as a buffer's struct of the same fields). A gpu fn makes one with `{center: c, lit: 1}` where its type is known: a return, a typed var, an argument, another struct's field; on the CPU it is a map of that shape.
- **Names:** a gpu fn or gpu var is `stem_name` in WGSL, the stem being its file's name (`figures_pitch` in `figures.wika`), so gpu fns of several files share one shader; structs keep their names (two of one name in one translation is a compile error). `wgsl([f, g])` is several gpu fns' WGSL as one, each struct, const and fn they use declared once, with their `entries`. `wgsl(f).entry` is the name to call from WGSL of your own.
- **Same meaning on both:** `%` keeps the divisor's sign and `?:` picks a side, as in wika; numbers are f32 on the GPU, so results agree to f32 rounding. u32 `+ * <<` wrap past 2^32 on the GPU, and shifts take 0 to 31.
- **Entry points:** `gpu vertex fn`, `gpu fragment fn` and `gpu compute(64) fn` (a workgroup of 1 to 3 sizes, `compute(8, 8)`) are a pipeline's stages. A vertex fn takes `VertexIn` (`index`, `instance`) and returns a struct with `position: vec4f` (where the vertex goes) and the numbers and vectors its fragments get (u32s and i32s unblended, as WGSL's flat). A field says how it passes with a wrapper, on the CPU its value: `linear<vec3f>` (blended in screen space), `flat<num>` (the first vertex's), `centroid<T>` or `sample<T>` (where it's sampled, nestable: `linear<centroid<num>>`), and `position: invariant<vec4f>`. A vertex fn can also take a struct of numbers and vectors, its vertex's values: they come from the buffer `draw()` is given, packed tight in the fields' order (`gpu.layout` packs them), each field's format its type's (`float32x3`, `uint32`). A fragment fn takes that struct and `FragmentIn` (`coord`, the pixel's position, and `front`), either or both, and returns a `vec4f` color or a struct of colors (and `depth: num`); `discard` drops its pixel. The struct's `position` isn't readable there: the GPU puts the pixel's in it, so read `coord`. A compute fn takes `ComputeIn` (`x`, `y`, `z`, its invocation's id, and `local`) and returns nothing. `g.render({vertex: vs, fragment: fs})` and `g.compute({entry: f})` make their pipelines (with `shader:` WGSL of your own before theirs). On the CPU an entry point is a function: `vs({index: 0, instance: 0})` is its vertex, and a fragment fn that discards returns nil.
- **Derivatives:** a GPU runs a fragment fn on quads of 4 pixels, so `math.dpdx(v)` (how v changes to the next pixel across), `math.dpdy(v)` (down) and `math.fwidth(v)` (`abs(dpdx) + abs(dpdy)`) compare them; `gpuQuad(fs, [args, args, args, args])` runs it so on the CPU, for the pixels (x, y), (x+1, y), (x, y+1), (x+1, y+1), and returns their 4 results (nil where one discarded). A pixel that discards runs on as a helper, for its neighbours' derivatives, and sets nothing. `dpdxFine` and the like (each pixel's own row or column) are the same on both; the CPU's `Coarse` is the quad's first row or column, and a GPU's that or Fine; plain `dpdx` is either, as the GPU likes. WGSL calls derivatives only where every pixel of a quad does (uniform control flow): gpuQuad says where they don't. Called alone, a gpu fn has no quad, and a derivative is 0. They are an error in a vertex or compute fn.
- **Groups:** what entry points read and write. `type Scene = {frame: uniform<Frame>, parts: storage<list<Part>>}` is a group of resources (`uniform<T>` one value, `storage<T>` one or, `storage<list<T>>`, a list of no fixed size; numbers, vectors, matrices and structs of them, no bools); a gpu fn takes it as a parameter (`s: Scene`), reads `s.frame.sun`, `s.parts[i]`, `s.parts.len()`, sets storage (`s.parts[i].hp += 1`, not in a vertex fn) and passes it to the gpu fns it calls. A pipeline's groups are numbered as its entry points take them (the vertex fn's, then the fragment fn's others): `g.render({vertex: vs, fragment: fs, groups: [g.group({frame: u, parts: buf}), ...]})`, `g.compute({entry: f, groups: [...]})`, `p.groups = [...]` to change them; `g.group({name: buffer})` has a buffer for each resource, and a storage resource one fn of the pipeline sets is read_write. Their layouts are the groups', so one group serves every pipeline that takes it. On the CPU a group is a map of the values (`{frame: {...}, parts: [...]}`), and what the fn sets is set where it is (a struct's fields, a vector's numbers, a list's element; a number in the group's map), as the GPU's buffer would be. A resource's value can also be the bytes the GPU reads: `gpuPack(f, "Scene.parts", parts)` lays values out as WGSL does (a u8s, for `g.storage(bytes)` or `g.uniformOf(bytes)`), a gpu fn on the CPU reads and sets those bytes where they are, and `gpuUnpack(f, "Scene.parts", bytes)` turns them (or a buffer's `read()`) back into values; so the CPU and the GPU can run on the same bytes. A group none of a shader's fns reads or sets isn't bound. A gpu fn that only sets storage is called as a statement (`note(s, i)`); an assignment's index calls no gpu fn (put it in a var first).
- **Const parameters:** `cached: const<bool>` (a bool, u32, i32 or num) is fixed when the shader is made. On the CPU it is a plain parameter. `wgslFor(f, {cached: true})` (or `wgslFor([vs, fs], {...})`, each taking the values of those it has) makes the WGSL for those values: each fn copied for each set of values it is given (its name then says them, `stem_f__t_3`), the const parameters vars of their values, and what they rule out dropped: an if's branch, a `?:`'s side, the rest of `&&` and `||`, a match's other arms, and so the resources only those used (a group none of them uses isn't bound). A gpu fn passes a const parameter what is known then: literals, its own const parameters and gpu var numbers, with operators. `g.render({..., consts: {...}})` and `g.compute({..., consts: {...}})` make a pipeline for those values; an entry point with const parameters needs them (`wgsl(f)` says so).
- **Immediates:** `p: immediate<T>` (a number, vector or matrix, or a struct of them), an entry point's parameter, is a few values each draw or run sets: `pipe.immediates = {...}` before `f.draw(pipe, ...)` or `g.run(pipe, n)`. Every stage of the pipeline reads the same one (a vertex and a fragment fn taking it take one T). In WGSL it is a `var<immediate>`, set with `setImmediates`, where the device has immediates and `T` fits (`g.immMax` bytes, 0 if none); elsewhere a uniform buffer bound after the pipeline's groups stands in for it, at a dynamic offset for each draw (`gpu.open({..., immediates: false})` uses it always). On the CPU it is a plain `T`; `gpuDraw({..., immediates: value})`, `gpuPack(f, "immediate", value)`, and `g.replay()` keeps each draw's.
- **Atomics:** a storage resource's (or workgroup memory's) `atomic<u32>` or `atomic<i32>`, alone (`storage<atomic<u32>>`), a struct's field (`type Stats = {count: atomic<u32>, low: atomic<i32>}`) or a list's elements (`storage<list<atomic<u32>>>`), is read and set only by its methods, each done at once however many invocations do it together: `load()`, `store(v)`, `add(v)`, `sub(v)`, `max(v)`, `min(v)`, `and(v)`, `or(v)`, `xor(v)` and `exchange(v)` (all but store return the value before), and `compareExchange(cmp, v)`, a var's value (`var r = s.count.compareExchange(0, 1)`), with `r.old` and `r.exchanged`. WGSL never copies one, so a gpu fn doesn't read a struct or list holding atomics whole, take or return one, or keep one in a uniform; a resource holding atomics is read_write, so no vertex fn reads it. On the CPU an atomic is a number, invocations run one after another, and compareExchange never fails spuriously (WGSL's weak one may); the GPU's order is its own, so only what doesn't depend on it (sums, the least, how many claimed) is the same on both.
- **f16:** `f16` is a half (WGSL's, with `enable f16;`): 11 significant bits, at most 65504. `vec2h` `vec3h` `vec4h` are vectors of them. A gpu fn uses them wherever it uses numbers and vectors: params, locals, results, struct fields, storage and uniforms (2 bytes each, so `vec3h` is 6 and aligns to 8). On the CPU an f16 is a number and a `vecNh` a vecNf, each operation rounded to the nearest half; `f16(x)` and `vec2h(...)` round on the CPU too. An f16 meets a literal or a whole number as an f16 (`h * 0.5`), and an f32 as an f32 (`h + x` widens h); where an f16 is wanted, an f32 is rounded to one, and `vec3h(v)` and `vec3f(h)` convert vectors. Matrices and derivatives stay f32. It needs the device's shader-f16 (`g.f16`): `wgsl(f).enables` holds `enable f16;`, which std/gpu puts first. A GPU may fuse a multiply and an add, rounding once, so its halves can differ from the CPU's by a step or two; buffers hold the same bytes on both (`gpuPack`, `gpuUnpack`).
- **Meshlets:** std/mesh puts a mesh's triangles in meshlets, the groups both raster and ray pipelines work in: `mesh.meshlets({positions, indices, maxVertices: 64, maxTriangles: 124})` grows each from a triangle by those sharing its vertices (fewest new vertices, then nearest; or, `prefer: "build"`, takes the triangles in the order given, for a mesher that makes them in order), each meshlet its own vertices, its triangles a byte per corner into them (winding kept), and a sphere, a box and a cone of its normals; `source` maps them back to the mesh's triangles. The result is a gpu fn's `mesh.Meshlets` group on the CPU as it is (on the GPU its four buffers), read by `mesh.meshlet(m, i)`, `mesh.corner(m, i, t, k)`, `mesh.sphere(m, i)` and culled by `mesh.backfacing(m, i, eye)`. `mesh.cull`, a compute fn, keeps those in view and (`cones: 1`) not facing away, counting their vertices into a draw's words with one atomic add a subgroup (`mesh.keep(o, i, triangles)` the same for a cull of your own), and `frame.drawIndirect(p, nil, draw, 0)` draws them, the vertex fn finding each vertex by `mesh.drawn(m, d, v.index)`: the frame the whole mesh draws, with what can't be seen never drawn; `rays.geometry({meshlets: m})` traces the same meshlets, each a cluster, so a hit and a drawn pixel name the same meshlet and triangle.
- **Ray scenes:** std/rays traces rays through geometry with gpu fns, so the GPU and the CPU walk it the same way: a gpu fn takes a scene as a group (`s: rays.RayScene`, its words), `rays.trace(s, ray, mask)` gives the nearest hit (`rays.RayHit`: hit, t, u, v, front, instance, id, tri, cluster and local, and its normal in the world) and `rays.occluded(s, ray, mask)` whether anything is in the way, the mask picking the instances the ray sees; plain code calls them too, a scene there `{words}`. Scenes come in the levels GPUs trace them in: `rays.geometry(tris | {positions, indices} | {clusters} | {meshlets})` is a bottom level (a BLAS), `rays.cluster(tris)` up to 256 triangles built once and gathered quickly (a CLAS), a mesh's meshlets (std/mesh's) each one, a hit naming its cluster and its triangle there (`cluster`, `local`) with `tri` the mesh's own, and `rays.scene({instances: [{geometry, transform, mask, id}]})` the top (a TLAS), cheap to make again each frame; `g.scene(s)` is its group on the GPU and `.set(s)` replaces it, sending only the instances and the top when its geometries are the same. Each geometry says its kind and structure: triangles in a BVH (split by the surface area heuristic, or `prefer: "build"` for a quicker one), or voxels in a sparse octree (`rays.geometry({voxels: {size, cells | points}})`, cubes of one value gathered into one; a hit's tri is its voxel's value), side by side in one scene; `rays.traceOnly(s, ray, mask, rays.TRIANGLES)` walks only the kinds it names, a smaller shader. `rays.build(g.runner(), d)` builds a geometry on the GPU instead, by gpu compute fns in std/rays (prefix sums, a radix sort, a level of the octree at a time; triangles in a linear BVH, a leaf each), its words staying there for `g.scene` to copy in: voxels word for word as `rays.geometry` builds them, and `rays.build(rays.cpu(), d)` runs the same fns on the CPU by `gpuDispatch`. Each kind's builder and walk are wika in std/rays, so a better structure is a change there, and where WebGPU gets ray queries std/gpu can put them in its place. A GPU may round a step differently, so a ray grazing an edge can go either way.
- **64-bit whole numbers:** `u64` (0..2^64-1) and `i64` (-2^63..2^63-1) go wherever u32s do: params, locals, results, struct fields, storage and uniforms (8 bytes, aligned to 8). WGSL has none, so a gpu fn's are a `vec2u` (low, high) and their arithmetic fns in u32s (`wika_add64`, ...): `+ - *` wrapping, `/` and `%` whole (an i64's `/` toward zero, its `%` floored; `x / 0` is x and `x % 0` 0, as WGSL's u32s), `& | ^`, shifts by 0 to 63 (`>>` signed for an i64), comparisons and `-x`. A u64 meets u32s and whole literals (and an i64 i32s), widened; a float only where one is wanted (`var k: u64 = f`, toward zero, within range; `var f: num = k`, f32(high) * 2^32 + f32(low)), and a u32 takes its low word. The CPU computes them the same way, so the bits agree; in plain code a u64 is exact too (a value of its own, `typeOf` "u64"), and a buffer of u32s holds its words. `atomic<u64>` and `atomic<i64>` are two atomic<u32>s on the GPU: `load()`, `store(v)`, and `add` `sub` `and` `or` `xor` (statements: their results unused), an add or sub carrying into the high half after its low one, so each half's value is exact once every invocation is done (a load meanwhile may see one half changed); no 64-bit min or max (take the most of the high halves in one pass, then of the low halves where the high halves match in another).
- **Workgroup memory and barriers:** a compute fn's group of `workgroup<T>`s (`type Tile = {sums: workgroup<list<num>, 64>, seen: workgroup<atomic<u32>>}`: numbers, vectors, matrices, atomics, structs of them, or a list of n of those) is memory its workgroup's invocations share: WGSL's `var<workgroup>`, never bound, zeroed when the workgroup starts. `workgroupBarrier()` (and `storageBarrier()`) waits there until every invocation of the workgroup has come, so what one sets before it the others read after it. WGSL meets there only in uniform control flow: every invocation of a workgroup, at the same barriers in the same order. `gpuDispatch(f, {workgroups: n | [x, y, z], groups, consts, immediates})` runs a compute fn's workgroups on the CPU as the GPU does: each invocation given its ComputeIn, each workgroup its own memory, its invocations meeting at each barrier. A call alone is a workgroup of one; its workgroup memory is whatever you pass (`{sums: f32s(64), seen: 0}`). gpuDispatch runs its invocations in gangs of `lanes` (64 unless given; where they meet at barriers or subgroup ops, a workgroup of at most that many a gang, all of it meeting there at once): each step of the fn once for all of them, lanes masked off where they diverge (an if's sides, a loop's breaks, returns), so it runs several times faster, giving what one at a time gives bit for bit; only the order invocations set the same storage in differs, as a GPU's may. Natively, and in wika-mt.wasm (the threads build a cross-origin isolated page runs, a web worker a thread), it also spreads the workgroups over the cores (`threads: n`, the cores unless given; 1 for one thread; the threads started once and kept for the next dispatch), each thread a range of them with workgroup memory of its own, its atomics done at once on the bytes, where its groups' resources are bytes (f32s, u32s, i32s, u8s; with a wika value among them, one thread): the same bits but for the order atomics come in, as on a GPU. A dispatch of 64,000 invocations runs about 5 times faster on 12 cores natively, and about 7 times in Chrome.
- **Subgroups:** a compute fn's `subgroupAdd(x)` `subgroupMul` `subgroupMin` `subgroupMax` `subgroupAnd` `subgroupOr` `subgroupXor` (across the subgroup's invocations), `subgroupExclusiveAdd(x)` `subgroupInclusiveAdd` `subgroupExclusiveMul` `subgroupInclusiveMul` (scans in its order), `subgroupAll(b)` `subgroupAny(b)`, `subgroupElect()`, `subgroupBroadcast(x, id)` `subgroupBroadcastFirst(x)`, and `subgroupShuffle(x, id)` `subgroupShuffleXor(x, mask)` `subgroupShuffleUp(x, d)` `subgroupShuffleDown(x, d)`, of numbers and vectors; a `SubgroupIn` parameter gives `{id, size}`, its place in its subgroup and the subgroup's size. Where the device has subgroups (`g.subgroups`: their least and most size; std/gpu asks for them, and for shader-f16, where the adapter has them), `wgsl(f).enables` holds `enable subgroups;`, which std/gpu puts first, and each operation is a one-line fn calling WGSL's (`wika_sg_add_f32`). Where it hasn't them (`g.subgroups` nil, or `gpu.open({subgroups: false})`), a compute fn's are made of workgroup memory and barriers instead (`wgsl(f).emulated`): subgroups of 32 by local index, sums and scans in their order from 0, as the CPU does them, so the GPU's bits are gpuDispatch's. As barriers, every invocation of a workgroup calls the same ones in the same order. On the CPU, `gpuDispatch(..., {subgroupSize: 32})` (32 unless given) cuts each workgroup into subgroups by local index; alone, an invocation is a subgroup of one. A device's own subgroups may add floats in another order.
- **Uniform and varying:** a value in a gpu fn is uniform when every invocation of the dispatch or draw has the same one, and varies otherwise. Literals, gpu vars, consts, immediates, uniform buffers, read-only storage read at a uniform place, and what is worked out from those alone are uniform. A stage's inputs (ComputeIn, a vertex's or fragment's values; SubgroupIn's size is uniform), what invocations set (read_write storage, workgroup memory), an atomic's result, a subgroup operation's and a derivative vary, and so does whatever is set under control flow that varies: an if, loop or match on a varying value, or code after a return or break only some invocations took. The compiler works this out across calls, each fn for each way its arguments are uniform or not, and uses it three ways. First, errors sooner and plainer than WGSL's uniformity analysis (`[gpu-uniformity]`): a barrier or subgroup operation where control flow varies, or a fragment's derivative or implicit-level sample there, naming the branch and where its condition's variation comes from (`workgroupBarrier(), which runs only in uniform control flow ..., but it's under the if at line 12, whose condition varies across invocations (it comes from c.local)`), at the call when it is reached through one. Second, `uniform<T>`: a gpu fn's parameter `k: uniform<num>` or a var `var k: uniform<u32> = ...` says the value is the same for every invocation, and the compiler checks every call and assignment (a plain T on the CPU; not an entry point's, whose immediates and consts are uniform already). Third, warnings and notes, which `wika check` prints, the language server shows (warnings and information in the editor, with `wika explain`'s rule and fix), and `wgsl(f).notes` lists: a gather or scatter through a varying index of a gpu var or local list of more than 16 values (`gpu-gather`; a quad's few corners cost nothing); an if or match whose sides are both heavy, and a loop that runs a different number of times per invocation (`gpu-divergence`; a condition that varies only as the control flow around it does isn't counted again); an atomic every invocation of a compute fn sets at one storage place, outside `subgroupElect()` (`gpu-contention`); u64 and i64 division and remainder, and as a note multiplication (`gpu-wide`); and as notes a workgroup of more than 64 invocations meeting at barriers or subgroup operations, which the CPU runs an invocation at a time (`gpu-serial`), and subgroup operations std/gpu emulates where a device has none (`gpu-emulated`). One in a std file is shown at your call into it (but not std's own varying loops and tables, its design). gpuDispatch's and gpuDraw's gangs work a uniform value out once for all their lanes and copy it, the same bits as each lane working it out.
- **Tables of textures (bindless):** a group's `pics: table<texture2d, 16>` (or `table<texture2d<unfilterable>, n>`) holds up to n textures, read by a u32 index: `g.pics[i].sample(s, uv)`, and every other texture method. An index past its textures reads an opaque black 1 x 1 texture. `g.group({pics: [tex, ...], ...})` gives it a list of textures. A pipeline reads one table. On a device with resource tables (`gpu.open({..., bindless: true})`, Dawn's experimental ones; render pipelines only, `g.tables` says) it is the device's resource table (`getResource`); elsewhere, and in the browser, the n textures are a group of their own after the pipeline's groups, and a switch picks one, a sample's level from its uv's derivatives taken before it. There a table binds n + 1 textures, which with the pipeline's others must fit the device's limit for a stage (`g.sampledMax`, 16 in most browsers): a bigger one is an error that says so. On the CPU it is a list of images.
- **Errors:** what the GPU can't do is a compile error at the wika source. Should the GPU's own WGSL compiler still reject a shader (a `shader:` of your own clashing with the gpu fns, say), std/gpu's message gives each line's wika source too: `5:3: ... (game.wika:120, in gpu fn shade)`. `wgsl(f).lines` holds each WGSL line's source (nil for what the translation adds).
- **Textures and samplers:** a group's `texture2d` (or `texture2d<unfilterable>`, for a 32-bit float format or a nearest read) and `sampler` (or `sampler<nonfiltering>`). A gpu fn reads them with `t.sample(s, uv)` and `t.sampleBias(s, uv, bias)` (a fragment's: the level comes from its quad's derivatives), `t.sampleLevel(s, uv, level)`, `t.sampleGrad(s, uv, ddx, ddy)`, `t.load(x, y, level)` (u32s), `t.width(level)`, `t.height(level)` and `t.levels()`; it can't copy, return or store one. On the CPU a texture is an image, `gpu.image({width, height, format, data})` (or `levels: [...]`, each mip level's texels; formats rgba8unorm, rgba8unorm-srgb, bgra8unorm(-srgb), r8unorm, rg8unorm, r16float, rg16float, rgba16float, r32float, rg32float, rgba32float), and a sampler a map: `filter` (or `mag`, `min`) `"nearest"` / `"linear"`, `mipmap`, `address` (or `addressU`, `addressV`) `"clamp"` / `"repeat"` / `"mirror"`, `lodMin`, `lodMax`. Texels decode exactly as WebGPU's (sRGB by its curve, float16 widened), and filtering follows its rules: `load` and nearest sampling are the GPU's exactly, linear within 2/255, and gpuQuad picks the GPU's mip level. On the GPU, `g.texture(image)` (or `{width, height, format, mips}`) with `write(data, level)`, `read(level, into)` and `image()`, and `g.sampler(map)`, go in `g.group({...})` as buffers do.
- **Drawing into textures:** `g.pass({target: tex})` begins a pass whose draws go into a texture instead of the frame (until the next `g.frame()` or `g.pass()`), which a later draw can sample; `targets: [a, b]` for a fragment fn that returns a struct of colors (a target each, in order; `wgsl(f).colors` names them), `depth: d` for a `depth32float` texture its depth goes into (a buffer of its own otherwise), `clear: 0xRRGGBB` or `keep: true` to draw over what they hold. A pipeline is made again for each set of target formats it draws into, the first time. A color may be a `u32` for an `r32uint` target (an id each, for a visibility buffer: exact, never blended, cleared to 0), and a group's `texture2d<u32>` reads one back with `load()` (`wgsl(f).colorTypes` says which).
- **Drawing on the CPU:** `gpuDraw({vertex: vs, fragment: fs, count, width, height})` draws as `g.frame(...).draw(g.render({vertex: vs, fragment: fs}), nil, count)` does, on the CPU: each vertex through vs, each triangle clipped to 0 ≤ z ≤ w, snapped to 1/256 of a pixel and covering the pixels whose centers it holds (a shared edge's by the top-left rule, so each pixel once), varyings interpolated perspective-correct (`linear<T>` linearly, `flat<T>` and whole numbers from the first vertex), fs run on each pixel (in quads of 4 if it takes derivatives), then depth and blending. It returns `{width, height, colors: [images], depth: f32s}`, images as `gpu.image` makes them. It also takes `instances`, `vertices` (a list of vs's vertex structs, or their packed bytes), `groups` (their values on the CPU: a list in the pipeline's order, or a map by group type), `consts`, `draw: "strip"`, `depth: true`, `blend: true`, `targets: [formats]`, `clear: 0xRRGGBB`, and `into:` an earlier picture to draw over; with no vertex and fragment it is just the cleared picture. Its vertices, and its fragments where fs takes no derivatives, run in gangs (`lanes: 64` unless given, 1 one at a time), as gpuDispatch's invocations do. Set beside the GPU's picture, it differs only where WebGPU lets GPUs differ: interpolation by a byte now and then, coplanar triangles (z-fighting), and the mip level of a footprint skewed so its across and down steps point different ways (GPUs measure it their own ways). `g.record(true)` keeps each frame's work (its dispatches, passes into textures, draws, `drawIndirect`s and paints, and the CPU's writes between them), and `g.replay()` does the frame again on the CPU with gpuDispatch and gpuDraw, to set beside `g.pixels()`; `g.replay({profile: true})` also says what each wika line of each draw and dispatch cost ([docs/profile.md](docs/profile.md)). [docs/gpu-textures.md](docs/gpu-textures.md) has the rest, and what comes later (cube and array textures, storage textures, comparison samplers).
- **`g.map(f, data, args)`:** `f(x: T, ...): T` with `T` a `num`, `vec2f` or `vec4f`, and its other parameters numbers or vectors, applied to each element of `data` in place: a storage `Buffer` (it stays on the GPU) or an `f32s` (sent and read back). **`frame.paint(f, args)`:** `f(uv: vec2f, ...): vec4f` colors each pixel. `args` fill the parameters after the first, the same for every element or pixel (a uniform buffer, laid out by `gpu.layout`). Each gpu fn's pipeline is made once.
- **`wgsl(f)`:** what the translation made: `{wgsl, entry, name, names, types, result}`, `entry` its WGSL name and `name` its wika one, for a pipeline of your own.

`wika -w examples/gpu_triangle.wika` is a spinning triangle; `wika examples/gpu_particles.wika` moves 100,000 particles with a compute shader and draws them from the same buffer; `wika examples/gpu_shader.wika` paints an evening sea with a gpu fn, its sun following the mouse.

## Hot reload (`-w`)

- **Live REPL.** Lines typed into the terminal run inside the running program at its next safe point, with full access to its globals (`player.hp = 99`, `enemies.len()`, or a new `fn`). Functions defined this way survive file reloads. After a runtime error the program waits for a fix, and the REPL still works, so you can inspect what went wrong.

- **Safe points.** A watcher thread only sets a flag. Compiled loops check it at each back-edge, so a reload always happens on the main thread at a safe point.
- **Stubs.** Every function and method is called through a one-instruction `b body` stub. A reload installs new bodies, then rewrites each stub with a single aligned 4-byte store and an icache flush.
- **Incremental.** Every function and method is hashed by its source text and by the declarations it can see: its own package's, and the interfaces of the packages it imports (see [Packages](#packages)). Unchanged ones are skipped; a function that only moved has its line table shifted instead.
- **Compile errors** are reported with file:line:col and a caret, and nothing is patched. **Runtime errors** print a stack trace; under `-w`, wika then waits for a fix and reruns `main`.
- **A failed reload is undone.** The new top level (initializers of new and edited vars) and `reload()` run as one transaction, as if inside `atomic` (with isolates running, one in each isolate, and all of them commit or roll back together: see [Isolates and channels](#isolates-and-channels)). If either throws, the data they changed is rolled back. The previous code is then compiled again from the sources it was built from, without being run. The program carries on as though the file had not been saved, after printing the error and `[wika] reload rolled back`. The next save tries again.
- **State survives.** Globals keep their values. A `var`'s initializer runs again only if the var is new or its declaration line was edited, so changing `var gravity = 0.15` to `0.3` takes effect at once while untouched state is kept. Class method tables are rebuilt in place, so existing instances see new, changed and removed methods. After each patch, `reload()` runs if it is defined.
- **Tests on save.** The file's `test` blocks are compiled with it. After a save, `-w` runs the tests that save edited, or all of them if it changed any code, inside the running program. Each test runs in a transaction that is rolled back, so the program carries on as though the tests had not run. Failures print as `wika test` prints them, followed by one summary line (`[wika] tests: 2 passed, 1 failed`). Natively, a test that does something a rollback can't undo, such as writing a file or starting an isolate, is left to `wika test`. On WebAssembly, such a test still runs.
- **Running frames.** Frames already running finish in their old code. If `main` itself changed, it is unwound and restarted with globals intact.
- **Changed parameter counts.** The function gets a new stub, and the old stub is pointed at a trap. Old code that is still running and calls the function gets a clean "stale call" error rather than reading garbage arguments.
- **Memory reclamation.** Replaced bodies are freed once no frame's return address points into them, found by walking the frame-pointer chain. Each reload prints the live code size.

`wika bundle app.wika` makes `app.app`, a macOS app that runs the program without its sources: `build/wika-run` (wika without its compiler, 1.0 MB) with the program compiled (a patch) and the libraries its externs use. `wika --save-patch app.patch app.wika` writes the patch alone, which `build/wika-run app.patch` (or `wika --patch app.patch`) runs. `wika --publish dir app.wika` writes a patch into `dir` each time the program changes, and `wika-run dir` (an app's binary too) follows them, reloading as `-w` does. See tools/wasm-reloc.

## WebAssembly

`python3 build.py wasm` compiles the compiler and runtime themselves to `build/wika.wasm` (Homebrew LLVM: `brew install llvm lld wasi-libc wasi-runtimes`). Node 25+ (tested on 26) or Chrome 137+ is needed for JSPI and wasm exceptions. Hosts:

- `node web/run.mjs [-w | -v] file.wika`: the same CLI as `build/wika`, including `-w` hot reload and the live REPL on stdin.
- `wika serve [port]` (std/tools/serve.wika), then open `http://localhost:8000/?file=path/to/file.wika`: a canvas for `window()`/`present()`, keys and mouse, a REPL box, and hot reload of the file and its imports whenever they are saved. The server makes the page cross-origin isolated, so it runs wika-mt.wasm: isolates in parallel, each thread a worker (`web/browser.js`, `web/wika-worker.js`). The program's calls to the page's JavaScript (std/ui's DOM) that return nothing, or a new object (a function marked `fresh`), are queued and sent together, so a page doesn't wait on each one (a call given a `ptr` always waits: its memory is the call's); `?threads=n` caps the pool, `?threads=0` runs wika.wasm on the page's thread, `?test` runs the file's tests.

How it maps:
- **Code.** Each compile becomes one wasm module, with one function per wika function. It shares the runtime's memory, function table and stack pointer. A stub is a table slot, so patching it is a single `table.set`. Retired slots are cleared and reused; V8 frees a module once nothing references it.
- **Calls.** A wika function is a wasm function `(window, sp, a0..a3) -> value`: the caller's argument window (in memory, where the GC sees it), the stack pointer, and the first four arguments again as wasm parameters. Parameters stay in the caller's window, so a leaf that needs no slots of its own has no frame. The stack pointer is a parameter and a local, not the C++ `__stack_pointer` global: it is written to the global only on the way into C++ (helpers; natives go through a generated adapter). A call to a known top-level function whose body is in the same module is a direct `call`; otherwise it is a `call_indirect` through its stub. A body has a "replaced" byte that wasm.cpp sets once its stub leads elsewhere (reload, tier 2, a changed arity); a body that finds it set on entry passes the call on through the stub with a tail call, which is how a direct caller reaches new code without being patched.
- **Values and frames.** Values are NaN-boxed exactly as on arm64. Each local's home is a slot in a frame on the C++ shadow stack, which the GC scans. A wasm local caches it, and reads use that cache. Stores write both, except when the value is known to be a number (range counters, `x op= y` on a local that started as a number): those stay in an f64 wasm local, so a loop-carried `s += x` never leaves the FP registers. Temporaries live only in wasm locals, so a collection runs only at safe points (function entry and loop back-edges). On entry the safe point shares the stack check: the VM block keeps the stack limit and the poll flag side by side, so one 64-bit load and compare catches both.
- **Branch hints.** Type checks, inline-cache hits and safe-point polls carry wasm branch hints (likely / unlikely). Without them V8 treats both arms of an `if` alike, and the helper call on the slow path makes it spill the loop's values around the fast path too. The hints alone take a 20M-iteration float loop from 67 ms to 17 ms.
- **Tier 2** works as on arm64. A failed entry guard continues in the tier-1 body with a tail call (`return_call_indirect`), which leaves no extra frame. Its deopt tail call marks the window pointer (low bit) so that the tier-1 body, whose replaced byte is set, runs instead of passing the call back. Direct calls run faster than calls through the table, and typed function references (`call_ref` through a global) measured no faster than `call_indirect`.
- **Inline allocation** works as on arm64. `C(args)` and closures bump their size class's run in the VM block, with no call into the runtime.
- **Code size.** V8 inlines a wasm callee only while the caller stays within about 1.1× its size (600 bytes below that), so the emitter keeps bodies small. Tag tests use shifts with one- or two-byte immediates instead of 10-byte NaN-box constants. Helper arguments that are constants go straight onto the stack. `local.set x; local.get x` becomes `local.tee x`. Known-number range bounds skip the runtime check and the frame store.
- **try/throw** use wasm exceptions. Uncaught errors print a stack trace mapped from V8's module offsets to wika lines.
- **Fibers** each get their own shadow stack. The host suspends and resumes their wasm stacks with JSPI (`WebAssembly.Suspending` / `promising`).
- **`extern fn`** calls JavaScript instead of C. With no library it looks in a small libc shim (`strlen`, `atoi`, `getenv`, ...), then `Math`, then globals. `extern "console" fn log(str): void` names an object. A package's `js` and `wasm` modules (see [Foreign modules](#foreign-modules)) are loaded before the compile that binds them: the compile names the ones it is missing, the host imports them (Node: dynamic `import()`; the browser: the same, from the server), and the compile runs again. The extern call import is a `WebAssembly.Suspending` function, so a Promise result suspends the calling stack.

Performance, as best of 5 runs after warm-up (wasm vs arm64): float loop 18 vs 18 ms, `fib(32)` 16 vs 12 ms, 5M method calls 20 vs 15 ms, 1M allocations 6.8 vs 4.4 ms. The first call of a function runs in V8's baseline compiler, and V8 has no on-stack replacement for wasm, so a long loop in a function called only once (the first run of the float loop: 77 ms) stays at baseline speed. Functions called repeatedly, such as the ones a game loop calls each frame, are optimized after a few calls. In Node, `node --no-liftoff web/run.mjs` optimizes everything up front, at about 200 ms of extra startup.

Other differences from arm64: file changes and typed lines are delivered only while the program waits in `sleep()`, `present()` or a fiber switch, because JS events cannot interrupt running wasm. Compile errors unwind with `setjmp`/`longjmp`, since WASI libc++ has no C++ exceptions.

### Cloudflare Workers

A wika program can run as a Cloudflare Worker, and test files can run on Workers in shards. A Worker may instantiate only the wasm modules uploaded with it: `new WebAssembly.Module(bytes)` fails with "Wasm code generation disallowed by embedder". So `wika worker build` (`node web/worker.mjs`) runs each program's compile ahead of time, under Node, as a patch (what the compile changed: see tools/wasm-reloc), and keeps every module the compiler emits. A bundle has no sources. In the Worker, a fresh instance applies the patch instead of compiling, and gets the patch's modules from the uploaded ones by key (length and hash). The compile is deterministic: the same files at the same paths (`/app/...`) and the same heap give the same state and bytes. A module the bundle lacks fails loudly ("module … is not in the bundle: rebuild it"). Tier 2 is off (`noTier`), since it compiles while the program runs.

```
wika worker build examples/worker/hello.wika build/worker      # fn serve(req) answers each request
wika worker run build/worker /echo --method POST --body hi    # one request under Node, code generation off as in a Worker
cd build/worker && npx wrangler dev                          # workerd, locally; `npx wrangler deploy` (logged in) to deploy

wika worker build --tests --shards 4 --root tests build/wt tests/specs/*.wika   # build/wt/shard-<i>/, build/wt/manifest.json
wika worker test build/wt                                     # every shard under Node, as on Workers
curl 'localhost:8787/__wika/test?file=specs/try.wika&filter=throw'             # a shard: `wika test --json` lines
```

- **Serving.** `serve(req)` gets `{method, url, headers, body}` (header names lower-case, body text). It returns a string (text/plain), a map with `status`, `headers` and `body` (a body that isn't a string goes as JSON), other data (sent as JSON), or `nil` (204). The first request creates one instance per isolate and runs the top level, not `main()`. Requests then call `serve` one at a time, since they share one shadow stack, so a slow `fetch()` delays the requests queued behind it. `fetch` and `fetchAll` use the Worker's `fetch()` and suspend through JSPI. JSPI needs no compatibility flag; the bundle's `compatibility_date` is 2025-09-01.
- **Tests.** A shard holds any number of test files and runs each in a fresh instance (about 5 ms each beyond its tests). `GET /__wika/test` (or `POST` with `{files, filter}`) returns each file's `wika test --json` lines, then a summary of them all; `/__wika/tests` lists the tests. `manifest.json` records which files and tests are in which shard and how big each is. `--shards N` balances the files by size; otherwise `--max-kb` (default 8192) caps a shard. `run()` works: the build runs the tests of files that call it, and compiles each child program they start (by its args and its file or source), as a patch too. A child whose source changes from run to run can't be known ahead of time and reports so.
- **Sizes and limits.** A bundle runs wika-run.wasm, wika.wasm without the compiler or the interpreter (tools/wasm-reloc): with the JS it comes to 779 KB (295 KB gzipped), against 1.95 MB with wika.wasm. Each test file adds its own modules and patch: tests/specs averages 30 KB a file (median 21 KB), about 5 KB a test (with sources instead of patches it was 22 KB, median 14 KB). Files with the same code share modules. Workers allow 64 MiB uncompressed per Worker, with no module-count limit, so size allows thousands of test files per shard. What binds is CPU time: 30 s per request by default and 5 min at most on the Paid plan, while the Free plan's 10 ms fits a request or two but not a test run. Memory is 128 MB per isolate; a 300-file shard ran in workerd at 75 MB. Shard by how long the tests take.
- **Interpreted instead: one static Worker.** `wika worker build --interp outdir` makes a Worker that compiles and runs whatever `POST /run` sends (`{files: {path: text}, tests: [path...] | main: path, filter}`; `wika worker send <url|outdir> --root dir files...` sends a directory's sources). It deploys once and never again. wika.wasm is uploaded, so V8 compiles it. The code wika compiles from the request is interpreted by src/interp.cpp, a switch over the instructions gen_wasm.h emits, which runs inside wika.wasm. Static trampolines give interpreted bodies table entries. A tiny static module (`tryCallBytes` in wika.js) catches the wika exception tag for `try_table`. JSPI suspends through the interpreter as through compiled code. The whole wasm suite passes interpreted (`WIKA_INTERP=1 python3 build.py test --wasm`), including hot reload, fibers, run() and stack traces, and the plain `test --wasm` runs the specs and std tests interpreted as well (the `interpreted:` jobs; not the nine slowest). An interpreted program has at most 4096 live functions (its trampolines): a compile that needs more fails with `[limit]`. In bench/workers.md, a typical test file takes about as long either way (compile and instance setup dominate: a 13 ms median AOT against 15 ms interpreted). Whole suites take 2–3× longer interpreted, and CPU-bound code 40–80× longer.
- **Limits.** No hot reload, no tier 2, no REPL. `exec`, files and `env` are missing. JavaScript modules externs come from (std/ui's `dom.js`, say) go in the bundle when they are in the program's root or std, imported statically; packages' `wasm` modules don't. A test bundle's compiles read std and the program's root (`--root`), and ship neither: an import from outside the root (`../../examples`) needs a wider `--root`. Production Workers stop `Date.now()` during execution, so timing tests (`expect grows { }` on time) are unreliable there; `expect grows allocs` is exact.

## Implementation

| File | What |
|---|---|
| `wika.h` | NaN-boxed values, object layouts, VM block, arm64 encoders (all checked against the system assembler) |
| `compile.h` | Lexer and the parser state shared by both code generators |
| `compile.cpp` | Single-pass Pratt compiler, generic over the code generator; token pre-pass for names, arities, spans and contracts; contracts woven into functions, invariants into a hidden method per class; imports; incremental commit; tier 2 |
| `gen_a64.h` / `gen_wasm.h` | Code generators: arm64 machine code / WebAssembly function bodies, behind one interface |
| `wasm.h` | WebAssembly opcodes, encodings, helper signatures |
| `rt.cpp` | Portable runtime: helpers, natives, objects, inline caches |
| `jit.cpp` | arm64 platform: executable memory (free list, reclamation, `--asm`), stack traces and try, fibers, C calls |
| `wasm.cpp` | WebAssembly platform: module building and table patching, JS calls, JSPI fibers, the exports the JS host drives |
| `web/` | `wika.js` (JS host: instantiation, installs, traces, fibers, driver), `run.mjs` (Node CLI), `node.mjs` + `thread.mjs` (Node's threads), `index.html` (browser; `wika serve` serves it), `site.mjs` (a page as a static site), `browser.js` + `wika-worker.js` (the browser's threads) |
| `gc.cpp` | Allocator using 64 KB pages with size classes (O(1) "is this a heap pointer?"), counting allocations from its runs; mark bitmap, no sweep, conservative over stack and registers |
| `gfx.cpp` | The window: AppKit through the Objective-C runtime, loaded on first use (a canvas in wasm) |
| `main.cpp` | Driver: watcher, safepoint reload (as a transaction), `main` restart, REPL, `--asm`, `wika test`, `wika api`, `wika map` |
| `txn.cpp` | Transactions (`atomic`, reloads, contract checks that call code): an object is copied before its first write, globals at the start; rollback, nesting |
| `types.cpp` | Optional types: what each check names, the check compiled code calls, and the one field stores make |
| `effects.cpp` | Effects: declared sets and their checks (entry, perform site), operations and their ids, handler records, `handle`, `random()`; the frame records that tell an outside call for invariants |
| `api.cpp` | Public interfaces: a file's or a package's `pub` declarations as `.api` text, the version check, the check `wika test` runs, `wika api`, `wika map` |
| `errors.cpp` | Error codes: the registry (code, rule, fix), finding a runtime error's code from its message value, `wika explain` |
| `pkg.cpp` | Packages: reading `wika.pkg` manifests, finding a file's package, where the standard library is |
| `jsval.cpp` | Values crossing into JavaScript: JSON both ways, pinned wika functions, handles (`Ref`) for JS objects |
| `testcache.cpp` | `wika test --changed`: each test's trace (functions entered, method lookups, names used) with the hashes the compiler gives, checked against the program as compiled now, and the cache file |
| `test.cpp` | `expect`'s check (deep equality, failure details), `allocs` and `grows` (sizes, timing, the log-log fit), property tests from contracts (generation, shrinking), a failed contract's message, and the test runner's reporting, text and JSON; shared by both platforms |

**Codegen:**
- Locals live in callee-saved `x19`–`x25`, then in sp-relative slots. A local whose initial value is a number, and every `for` range counter, lives in `d8`–`d15` instead. Arithmetic on it then stays in the FP unit, so `s += x` in a loop is one `fadd` on the loop-carried path.
- `x28` holds the VM block (helper table, globals and inline caches), `x27` the NaN tag, and `x26` the stack limit.
- Arguments go in `x0`–`x7`, with `x8` pointing at the full argument window, so calls take any number of arguments.
- A direct call to a top-level function is a `bl` straight to its body. Every such call site is recorded; after each reload it is re-pointed to wherever the function's stub now leads, so it behaves exactly like a call through the stub.

**Tier 2:**
- Each function and method counts its calls. At 1,000 its source is compiled again, with three speculations:
  - Arguments that were numbers on that call are assumed to stay numbers. An entry guard checks them, and branches to the tier-1 body (with the arguments untouched) if one is not.
  - A recursive call is assumed to return a number. This is kept only if every `return` in the new code is then proven to be a number, which makes the assumption true by induction. Otherwise it compiles again without the assumption.
  - Proven facts survive loop heads for locals the loop never assigns.
- The function's stub then points at the new body, and direct call sites are relinked. Reloading the function drops its tier-2 body, and it tiers up again. `fib(32)` goes from 14 ms to 11 ms (unoptimized C++: 13 ms). `-v` logs tier-ups, as `-w` does.
- Not handled: lambdas, and loops in code that is entered only once (no on-stack replacement).

**Fast paths:**
- Arithmetic and comparisons on two numbers run inline. Type checks are skipped for number literals (loaded with `fmov d, #imm` when encodable), for range counters, and for locals already proven to be numbers. A local is proven when an earlier `-`, `*`, `/`, `%`, or a comparison with a number, ran on it, since those raise otherwise. The proof holds until the local is assigned or a loop head is reached, and merges across `if`/`else`.
- An `if`/`while` condition of the form `a < b` compiles to a compare and a branch, without building a boolean.
- The prologue is generated after the body, so it saves only the registers the function used, reserves the exact frame size, and checks the stack only when the function makes calls. All returns share one epilogue.
- Instances keep their fields inline, sized to the class's field count at construction. Their header holds the class id and slot count, so a field or method inline cache hit is one 64-bit (or 32-bit) compare and a load. The caches are cleared on every reload, and field-store caches also when a transaction begins (they stay empty until it ends, so each store saves its instance first).
- `C(args)` for a top-level class allocates inline. The call site caches the class and its `init`. On a hit, it bumps the free run of the instance's size class, writes the header and fills the slots, then calls `init`, with no call into the runtime. Closures are allocated the same way.

**Memory:**
- Small objects are rounded up to one of 17 size classes, from 16 B to 16 KB, and each 64 KB page holds one class. Bigger objects get pages of their own.
- Mark bits live in a side bitmap, one bit per 16 bytes. When a collection ends, the bitmap becomes the map of live objects. There is no sweep: allocation bumps through the runs of free cells between live objects, so a collection never touches a dead object. A page with nothing live goes back to a pool.
- Lists, maps, classes, fibers, and instances whose fields moved out of line own `malloc`'d memory. They are registered when created and finalized when found dead.
- Roots are the globals, constants, and every stack (the current one from its real `sp`, plus each suspended fiber's) and registers, scanned conservatively. Heap objects are traced precisely.
- A collection runs when the heap would grow past twice the pages in use after the last one (minimum 8 MB). Free pages beyond that are returned to the OS with `madvise`.
