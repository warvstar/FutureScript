# Reloads compiled by a server

Goal: a client (a browser page, a Worker, a native app) hot-reloads without having the `.wika` sources. A server that
has them compiles each change and sends the client what to install.

## Step 1: the same compile gives the same bytes (done)

`reloc.mjs` runs the same sequence of compiles in wika.wasm instances. The client runs each step's top level, so its
heap, caches and collections differ. The server only compiles. At every step their modules must be byte for byte the
same, and so must the runtime state the compiles wrote (`wika_state`: symbols, globals, constants, inline caches,
the image's objects, type and effect tables, expect sites, shared cells, GPU translations, the function table's
bookkeeping). Each table has a walk (`symbolsState` and so on) that saves it as bytes, or loads it (step 2).

```
node tools/wasm-reloc/reloc.mjs tools/wasm-reloc/cases/step*.wika   # also in python3 build.py test --wasm
```

Three things made the client's code depend on what it had run, and all are fixed:

- **The image's pages.** Compiled code points at objects the compiler makes (string constants, functions, classes),
  which live in the image heap. It took its pages from the same pool as the program's heap, so a new page's address
  depended on how many the program had taken. The image now takes pages from the top of the region down
  (`src/gc.cpp`, `imageLow`).
- **The try_call table slot.** wika.js grew the function table by one slot the first time an isolate's error had to be
  caught, outside the compiler's slot accounting, which shifted every slot after the next 64-slot growth. It is now
  made at startup (`web/wika.js`).
- **Addresses from malloc.** A replaced body's cell (`src/wasm.cpp`, `newCell`) and an extern's call record
  (`src/rt.cpp`, `ffiThunk`) are written into the code. Both came from malloc, which the running program shares, and
  now come from static arenas. The test's last step adds 4300 bodies, more than the old 4096-cell block held. Extern fns
  are in the cases (a libc stand-in, a global only the clients have, one added in a reload), and a JS module's in
  std/ui's examples and the Worker libraries' test (std/cloudflare).

The server must retire the top-level code of each step as the client does (`wika.step(file, run)` does both): free
slots are reused, last freed first.

What the program writes into those tables at run time is left out: inline cache contents, a class's cached init,
and its layout, which `rt_setf` grows for an open class. Compiled code never reads a layout (field slots come from the
inline caches), so a patch has to add the declared fields to the client's layout, not replace it.

Still off on a patched client: the live REPL. (Tier 2 is the server's: below.)

## Step 2: a client without sources applies the server's patches (done, for the cases below)

After each compile the server makes a patch (`wika.patch(file)`, `wika_patch`): every table's walk, saved, then the
modules the compile installed and what `wika_compile` returned (the top level's slot, the reload log, the new vars). A
client applies it (`wika.applyPatch(bytes, run)`, `wika_patch_apply`): each walk loads, then the modules are installed,
then it runs the top level as if it had compiled it. Loading checks that the client was where the server was: each
new symbol gets the server's id, each new image object lands at the server's address (the client allocates the
objects it lacks, by kind). Otherwise it stops (`stateFail`). The function table is the client's own (below).

Loading does what the compile did to state the program shares: new globals start nil in every isolate's block, and
each that holds its own fn, extern or class object gets it; new inline caches start empty, and all are emptied when the server's
`clearICs` ran; a class gets the server's methods and declared fields, and its layout gets those fields added (not
replaced); cells of bodies the server replaced are set.

`reloc.mjs` checks a third instance, the patched client, which has no sources: at every step its state, its modules
and what it prints must be the compiling client's. The cases add and patch functions, methods, closures, classes, an
enum, an effect and its handler, a named type, a shared var, contracts and maps, and have a step that doesn't compile
(it changes state too: symbols, type and site tables and image objects aren't undone, so its patch carries that), one
whose new top level fails after changing data and code, and one after each. The build's test adds a step with 4300
new bodies, and runs `examples/hello-ui.wika` and `examples/views.wika` (std's ui, with its DOM externs) through a
load, an added function and its removal. By hand, every other example matches too (`bench` prints its timings, which
differ; `live` runs forever).

A reload runs as `hostPoll` runs one: the new top level and `reload()` in a transaction, undone if either fails
(`wika.step` and `wika.applyPatch` do this). A client with sources undoes it with `rollbackReload`: `txnAbort` puts back
the data, and compiling the previous sources again puts back the code. A patched client puts back the data the same
way, and gets the code from the server (`wika.revertPatch`, `wika_revert_patch`, which compiles the previous sources
again as `rollbackReload` does), applied with `wika_patch_revert`.

On the wire (`wika.js`, `patchEncode`/`patchDecode`, tag `WIKP2`) a patch is a delta, all of it (state and modules),
from the patch before it and the one before that (the first, from the state the instance started with, `wika_state`
at the end of createWika, which a server's and a client's share: 20 KB): the client keeps the last two patches it
applied, checks them against the patch's lengths and hashes of its bases, and copies from them. A reload compiles
its file's module again, mostly as it was, so the delta keeps what changed; and a reload after a compile error
(whose patch has no modules) copies the modules of the one before. The cases' patches are 1.1 KB for the step that
doesn't compile and 7 to 50 KB for the others, 4 to 17 KB gzipped (a whole patch is 41 to 122 KB; with only the
state part a delta, as in `WIKP1`, they were 17 to 74 KB, 6 to 20 KB gzipped). (A stopgap: a patch should say what
changed itself.)

**Tags.** A patch is a cached compile: each starts with a tag (`patchTag`, a JSON line) that says what made it: the
wika.wasm build (a hash of the module, which build.py stamps in a custom section, `wika-build`) and its runtime's
(`wika-abi`: below), the heap size, and tier 2 and the interpreter being off or on, and what it was compiled from:
the paths of its files and a hash of their paths and texts (`wika_sources_hash`; none for a compile that failed). An
instance whose runtime or options (tier 2, the interpreter) differ refuses the patch, naming what differs, rather
than failing somewhere in its state; the heap's size may differ. `sourcesFresh(tag, read)` tells
a cache whether the files are still those, without compiling. `reloc.mjs` checks both.

## In-process: compile, patch, apply (split mode)

`createWika({split: true})` (`WIKA_SPLIT=1 node web/run.mjs ...`) makes code reach the program only through patches,
in one process: a second instance compiles each load, reload, REPL input and test file (`wika.patch`,
`wika.replPatch`, `wika.testPatch`) and the program's instance applies the patch, as a client without sources does,
with the compiler's output and errors, and the revert patch for a failed reload. A patch carries a test file's test
cases, and the state its property tests' sites. JavaScript modules a patch binds load (and reload, when their files
change) in the program's instance. That compiler shares the program's host, so it binds externs for real (a missing
one is a compile error, as without split), not to stand-ins. `python3 build.py test --wasm` runs the test programs,
hot reload tests, specs and std's tests again this way (the `split:` jobs). Not split: `wika api` and `wika map`,
which only compile. Tier 2 is as without split: the compiler makes a hot function's (below). `opts.compiler` puts
something else in the second instance's place (one without `tierPatch`, and the program runs without tier 2):
a Worker's replays the patches its build made (below).

**The interpreter.** An instance that interprets (`interp`: it compiles, then runs the bodies in src/interp.cpp
instead of installing a module) makes patches too, and applies them: the patch carries the module, and the client
hands its code section's bodies to the interpreter, at its own slots (`codeBodies`). Server and client must both
interpret (the tag says). `WIKA_INTERP=1 python3 build.py test --wasm` runs everything interpreted, split jobs and
`reloc.mjs` (interpreting twins) included. The interpreter has 4096 trampolines, one per live body: a compile that
needs more than are free now fails with `[limit]` before it changes anything, where it crashed the host.

**Threads.** wika-mt.wasm runs split as well: memory is shared, and applying a patch installs its modules through
the table log (`tableInstall`, `logged`) that every thread catches up with, as a compile does. A reload with isolates running stops them first, as without split. A failed reload's revert
patch then has to let them go too (undone, `wika_isolates_verdict(0)`), or they stay stopped and the next reload
waits forever. `python3 build.py test --wasm-mt` runs split jobs for the hot reloads and the specs that start
isolates.

## Step 4, first part: the function table is the client's

A patch names table slots by the server's numbers, and the client gives each its own (`slotIn`, `src/wasm.cpp`): the
same number where that one is free there, else another. Where a module holds a slot is in the patch (`Install`'s
relocs: each call through a stub's slot in code, as a 5-byte LEB128, and each export's and function name's slot, as
10 digits), and a client whose slots differ rewrites those before it installs the module. Loading maps the slots in
globals' stubs, functions' code, line tables, stubs' targets and cells. A client that has applied only patches has
the server's numbers, so its modules are the server's, byte for byte: a Cloudflare Worker, which can't compile a
rewritten module, relies on it. The slots wika_init made are the same everywhere.

So the server no longer mirrors the client's retires: the client frees a slot when the server's patch retires it,
and a top level once it has also run it there (a client may still be running it). Its free list, retired list and
module counts are its own (state section `slots`, which `reloc.mjs` compares between compiling twins only).

`reloc.mjs` checks a fourth instance, a skewed client: a patched client with code of its own (slots it takes before
each step, `wika_slots_take`), whose modules are rewritten, and whose output and stack traces must be the client's.

Still the server's numbers, which a client must have the same of: symbols, globals' slots, image objects'
addresses, inline caches, type, effect and expect sites, cells and extern records. Only compiling allocates these,
and a client doesn't compile, so a client that applied every patch has them; one that compiles too (the REPL) would
need them mapped like slots. Tier 2 doesn't compile on a client: its server does (below).

**Extern fns.** An extern's index is the host's (wika.js binds it as the compiler asks), and its thunk's code points at
a record (`Ext`) of it. The records and what each index names are state, in the patch. A patched client's host binds
an index by name when it is first called, as a thread whose host didn't compile does (`externResolve`). An instance
that makes patches runs none of the code, so an extern its host lacks (a DOM function, on a server), or a module's it
can't load, binds to a stand-in, at the index a client's host would give it. The cases call a C library stand-in
(`hypot`), a function only the clients' host has, and one added in a reload.

Patches form a chain: each is made from the state after the one before, and a client must apply them all, in order.
The server must also do what the client does to state between compiles: retire each top level (`wika.patch` does),
and, when the client says a reload failed, make the revert patch before the next one.
The host asking for a function by name (`wika_fn`, `wika_pin_fn`) no longer interns the name, which would give the
client a symbol the server lacks.

## Step 4, second part: addresses and builds are the client's (done)

A patch no longer needs the server's build, only its runtime: `build/wika-run.wasm`, wika.wasm without the compiler
or the interpreter (683 KB of 1.86 MB, 264 KB gzipped of 671 KB; `src/client.cpp` stands in for compile.cpp,
api.cpp, pkg.cpp, testcache.cpp and interp.cpp), applies wika.wasm's patches. It runs their modules as compiled, so a
patch made interpreting (WIKA_INTERP, whose tag says so) is for wika.wasm; the interpreter stays in "wika-abi", so the two
builds still share it. Code and state held absolute addresses, and wika's own table numbers,
which matched only because both instances were the same build and placed everything at the same bytes.

- **State holds an address as its area and an offset** (`addrOut`, `addrIn` in `StateIO::raw` for pointers and
  `StateIO::val` for values): the image (in the heap's region), the cell arena or the extern records'. A field that
  holds a slot, not an address, says so (`StateIO::bits`). So the state is the same wherever an instance's areas
  are, and the patches' byte deltas of it apply.
- **Code's addresses are recorded** where the generator writes them (`RelKind`: `REL_BOX`, a boxed image object;
  `REL_ADDR`, a closure's fn or an extern's record; `REL_OWN`, a body's cell), padded to full width. A patch lists
  them (`Install::addrs`) and says where the server's areas were (`whereState`, in its install part), and a client
  whose areas sit elsewhere rewrites them (`movedHere`).
- **The areas sit at one address** in every build where they can (`layout`, at wika_init): the cell arena, the extern
  records' and the heap's region from 12 MB, past the stack and data (malloc is at 9.2 MB in wika.wasm, wika-run.wasm
  and wika-mt.wasm). So wika-run.wasm's modules are wika.wasm's, byte for byte, and a Cloudflare Worker (which can't
  compile a rewritten module) runs the ones compiled with wika.wasm. wika-mt.wasm, whose memory is shared, is linked
  with wika.wasm's initial memory too, and grows it to 768 MB at wika_init, after `layout` and before any thread runs
  (growing it while threads run is slow to reach them), so its areas are at 12 MB as well. (Where malloc is already
  past 12 MB, the areas go where it puts them, and patches' addresses are rewritten.)
- **wika's table slots start at 8192** (`SLOTS_FROM`), past the C++ functions the linker numbers (about 4600, fewer
  without the compiler), and each helper gets a slot of wika's own at wika_init (code called C++ functions by the
  linker's index). What wika_init made (its modules, their line tables, natives' stubs that lead to C++ functions) is
  each instance's own and stays out of the state, and adapters pad the C++ index they call.
- **The tag names the runtime, not the build:** `abi`, which build.py stamps (a hash of the headers, every source
  file but the compiler's, and whether memory is shared). wika.wasm, wika-small.wasm and wika-run.wasm from the same
  sources share it; the build is still in the tag, but not checked.

**The live relay streams patches** (`web/live-source-worker.mjs`, `docs/durable-workers.md`): a publisher with
`patches: true` compiles each save into a patch and sends it with the save's edits; the relay keeps the chain (from
seq 0, the publisher's first compile) and sends it on `/live/patches`; a page with wika-run.wasm
(`web/live-patch-client.mjs`) replays it, then applies each patch as it comes. A page that joins late runs every
step's top level as the others did, so it ends as they are. A reload that fails at a page puts its data back but
keeps the code (`applyPatch` without a revert): every page has the same code, the chain's, and no server reverts
for one of them. `relay-check.mjs` runs it in Node (the Durable Object over a stand-in for workerd): two pages, one
joining at the end, must print what a client compiling the sources prints and end with the same state, through a
compile error, a failed reload and a new chain.

`reloc.mjs` runs three more clients: a moved one (`wika_move`: its areas start further in), whose modules are rewritten,
and one on wika-run.wasm, whose modules must be wika.wasm's (not under WIKA_INTERP: it has no interpreter). Each one's output and state must match the client's at
every step, and so must a third's, with a 48 MB heap where the server's is 32 MB: the image hangs from the region's
top, and state holds its addresses as how far below the top (so the heap's size isn't in the tag's check). Worker
bundles carry wika-run.wasm and its own startup modules (whose code calls its C++ functions); all of tests/specs the
wasm build runs passes in shards on it (56 files, 322 tests). The REPL on a client (which compiles, so it allocates
ids too) would need ids mapped, as slots are.

**Tier 2 is the server's.** A tier-1 body counts its calls, and at the count it hands `rt_hot` its tier: the
compiler's record of it, by address, which code a server compiled names by the server's address. A client that has
no such tier (wika-run.wasm, or wika.wasm applying patches) passes it to its host (`tierElsewhere`, the `hot` import,
wika.js `opts.hot`), and the server compiles that function's tier 2 (`wika_tier_up`, wika.js `tierPatch`: a patch that
installs it, among the others in order; the client applies it at a safepoint, `tierArrived`). The server checks the
tier is one of its own first (a client sent it), and compiles each once. Tier 2 compiles again from the function's
text and which arguments were numbers, nothing the run left, so the server, which never ran it, compiles what the
client would have. Split mode, `patch-serve.mjs` (`/hot`) and the relay (`tier: true`: a page tells the relay, the
relay the publisher, once a chain, and every page gets the patch) do this; `relay-check.mjs` and `serve-test.mjs`
check it. (On wasm tier 2 gains 0 to 2%, V8 optimizing the module anyway: this is so a patched client runs as one
that compiled.)

## A dev server for pages without sources

```
node web/patch-serve.mjs app.wika [port]     # then open http://localhost:8000/
```

The page gets wika.js and wika.wasm, the files the program reads as it runs (data, std's JavaScript modules), and
patches, but no `.wika` file (asking for one gets 403). For each page that connects, the server keeps a wika instance
that mirrors it. That instance compiles the program and sends the page a patch (server-sent events), then compiles
again and sends another whenever a source changes. A page whose reload fails asks its instance for the revert patch
(`POST /revert`). Each page needs an instance of its own because its history is its own: which reloads failed there
depends on its data. In wika.js, `wika.patchArrived(bytes, error)` hands a patch over, `wika.run(null, true)` starts from
the first one, and the rest reload at safepoints, as edits to files do. A failed compile's patch carries the
server's error text. `serve-test.mjs` runs a client without sources against it: an edit, a reload that fails and is
rolled back, a compile error, and its fix (in `python3 build.py test --wasm`).

## A site without sources

`node web/site.mjs --patches app.wika outdir` builds a static site whose page has no sources: in place of
`files.json` it has `patch.bin`, the program compiled ahead of time by an instance that starts as the page's will
(build/wika.wasm, no tier 2), which the page applies and runs. `site-check.mjs` builds a site both ways and checks that
their pages are the same (`examples/hello-ui.wika`, in the build's test). For hello-ui, `patch.bin` is 489 KB.

## Workers without sources

`node web/worker.mjs build prog.wika` (a Worker whose `fn serve(req)` answers requests), `--library fn` and `--durable`
no longer ship the sources (`bundle.files`) or recompile them at each cold start. The build makes `patch.bin` with an instance whose options are the Worker's
(the same heap, no tier 2), and keeps the modules it installs. Its patch names each module by key (`wika.patch(file,
false)`: length and FNV-1a of its bytes, as `moduleKey`) and leaves out the bytes, which are uploaded once, in `m/`.
`openWorkerProgram` applies the patch to a fresh instance, whose `moduleByKey` hook hands back the uploaded module (a
Worker can't compile; wika.js's `install_key`), and runs the top level. Test bundles (`--tests`) too: each test file
is a patch (`wika.testPatch`, in `p/`), with what its compile printed and what checking its interfaces found, and so
is each program its tests start with `run()`, which the build runs them to find. In the Worker, `wika.test` runs as
in split mode, with a stand-in compiler that hands back the patch and replays the output (`replayCompiler`). The
build compiles with the host's externs (not stand-ins), so a missing one is a compile error, as it was, and reads
std, which a test bundle never carried (a child importing `std/lists` failed in Workers): the patches don't need it.
JavaScript modules externs come from (std/ui's `dom.js`) go in test bundles as in libraries. A module named that way can't be rewritten, so
the instance must have the server's slots, which a fresh one does. The JavaScript modules a patch's externs come from load as it's applied (`wika.externModules()`), since
a synchronous call (`applySync`) can't wait for one. `tests/worker-program.mjs` checks a library and the durable
example with code generation off, and the Workers runner a serve bundle, test shards (five specs, with `run()`
children) that have no sources, and that a bundle missing a module fails with its key (both in `python3 build.py test
--wasm`). All of tests/specs that the wasm build runs passes in shards (`--root .`, for the four that import
examples): 53 files, 322 tests. With sources, 44 of them built (none that imported std or used std/ui's
JavaScript module), and a syntax2 test failed.

## Native apps from a patch

`wika --save-patch app.patch app.wika` compiles a program into a patch, and `build/wika-run app.patch` runs it (or
`wika --patch app.patch`) without the sources (src/patch.cpp). wika-run is wika without its compiler and driver (1.0 MB
against 2.15 MB; src/run.cpp stands in for them), as wika-run.wasm is wika.wasm's. `wika bundle [-o App.app] app.wika`
makes a macOS app of it: Contents/MacOS has wika-run (as the app's name) and the libraries the program's externs use,
each with its companions (`name_*.dylib` beside it, which a library may load itself: libwikagpu.dylib's
libwikagpu_dawn.dylib); Contents/Resources has app.patch, which wika-run finds there (or beside itself, as
`<binary>.patch`). System libraries, and those the binary loads itself, stay out.

The patch is the state sections a wasm patch carries (symbols through gpu), then the JIT's code as it is (from its
start: what the runtime wrote at start is the same in every run) and its tables (free blocks, direct-call sites,
retired bodies, stubs, line tables), then what the compile returned. Its header is the sources' stamp (build.py: a
hash of every source file and the build's kind, linked into both binaries), so wika and wika-run take each other's
patches, and a binary from other sources refuses one.

Code holds addresses: of image objects (in the heap's region), of extern records and of other code. ASLR puts each
run's mappings elsewhere, so a run that makes or runs a patch maps those three areas at fixed addresses (patchLayout:
0x3000_0000_0000 and up), and a run that can't have them stops there. C++ functions, which are elsewhere in each
binary and each run, code reaches through the helpers at x28, or state holds: a native's `Fn::code` goes through
`StateIO::bits`, as which native it is (bit 62, then its index: rtInit binds every native, in the same order in both
binaries), and an extern's C function by its library's path (dladdr) and the extern's name: dlopen and dlsym, from a
library of that name beside the binary first. One in a system library, or in one the binary loads itself (ASan's
runtime, in wika-debug), is looked up by name, as the compile did. Tier 2 is off: a hot function's counter holds its Tier's address,
which is malloc's, and wika-run has no compiler.

`python3 build.py test` runs each of tests/*.wika that should succeed through a patch, run by wika-run (`patch:`),
and bundles an app whose extern library and its companion are then deleted from where they were built, which it
runs from its own (`wika bundle: ...`). Every program and example gives its source run's output through a patch;
paddle and the std/gpu examples open their windows, from a bundle too (on the bundle's copies of libwikagpu and
Dawn), also when opened from the Finder.

### Reloads: a chain of native patches

`wika --publish dir app.wika` writes a chain: `dir/chain`, its id (new each time the publisher starts), `dir/0.patch`,
and another patch each time the program's files change, a failed compile's too (it changes state; the client runs
nothing of it). Each lands whole: written beside, then renamed. `wika-run dir` (or `wika --patch dir`, or an app's
binary, `App.app/Contents/MacOS/app dir`) runs 0's program and follows the chain: a watcher thread sees the next
patch, and at a safepoint the client applies it, as `wika -w` applies a compile: the new top level and `reload()` in
a transaction (with isolates: in each, all or none commit), and `main()` restarts if it changed. A reload that fails
puts the data back and keeps the code, as a wasm client without a revert does: there is no compiler to make the old
code again, and the next patch replaces it. A new chain (the publisher restarted) starts the client again (it execs
itself). If the first compile fails, the publisher starts again from nothing once the files change.

A patch's code is the publisher's as it is, and the client may still run any body a later patch retired (its frames,
which the publisher, that runs nothing, doesn't have). So in a chain's processes retired code is never freed: none
of it is reused or overwritten, and the code area only grows, until a new chain. A reload writes only the words of
code that differ, each a single aligned store (a stub, a direct call's site), as wika -w patches a stub.

`python3 build.py test` follows a chain through a new function, a `reload()` that moves the data, a compile error, a
`reload()` that fails, a publisher restart and the program's end (`wika --publish: ...`). paddle and the std/gpu
triangle reload as they run (a new `draw`, a reset `gravity`, a shader).

Not yet in patches:

- A native chain over the network: it is files in a directory (a relay's chain is the wasm build's), each patch
  whole (no WIKP2 delta), and with tier 2 off (a hot function's counter holds its Tier's address). (The
  interpreting Worker, `--interp`, compiles what it is sent, by design.)
