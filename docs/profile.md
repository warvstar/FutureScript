# Profiling

`wika --profile out file.wika` runs a program and writes what it measured to `out`, one JSON object per line: a
header (`"type":"profile"`, with the pass and its totals), then records. Every record about a function is keyed
as `wika map --json` keys its declaration (`file`, `name`, `line`, `end`, `hash`, `deep`), so a tool can join a
profile with the map, with another profile, or with an older run of the same code, and know when a number is
stale: `hash` changes when the function's text does, `deep` when its text or that of anything it may call does.

A pass measures one thing, so one instrument's overhead never shows up in another's numbers. `--pass` picks it.

## counts (the default): exact, the same everywhere

```
wika --profile out game.wika
node web/run.mjs --profile out game.wika      # the same numbers, in wasm
```

Each function that ran gets `calls`, `iters` (the iterations of its loops: each back-edge) and `allocs` (the
objects allocated while it was the innermost wika function running, the builtins it called included). The header
has the allocations in all, and `topAllocs`, those made while no wika function ran.

These are counts, not times. They are the same natively and in wasm, with one isolate or many, on every run, so
CI can check them without noise; `expect steps { ... } <= n` and `expect allocs { ... } <= n` check the same
quantities in a test (a function's steps are its `calls` plus its `iters`). To count exactly, every function stays
in tier 1 (nothing tiers up), and each call and return also calls into the runtime: a call-heavy loop runs 10-20x
slower than optimized code. An entry outlives hot reloads: a reload that changes a function starts a new entry
(its `hash` differs), and `deep` is the latest compile's.

What it doesn't follow: a fiber's `yield` (the count goes on with whatever function ran last on that isolate), and
an error a builtin catches (wika code's `catch` puts the count back where it was).

A wasm host passes `profile: true` to `createWika` and reads `wika.profileReport()` when it wants the numbers.

### allocation sites

The counts pass also says where objects were made, most first:

```
{"type":"allocsite","file":"game.wika","name":"update","line":42,"kind":"list","count":400000,"bytes":38400000,"survived":7,"young":22867}
```

A site is the function and line running when the object was made (a builtin's allocations go to the line that
called it) and what it is: `list`, `map`, `string`, `closure`, a buffer's type (`f32s`), or an instance's class.
`bytes` are the heap cells they took (a list's elements are outside the heap). Of those a collection has looked at,
`survived` is how many it found still reachable after they were made; `young` (when there are any) were made after
the last collection. A site with a large `count` and a `survived` near 0 is short-lived garbage, the kind a hot loop
should stop making: the optimizing tier removes some of it (vectors and instances that go nowhere), and the rest is
the code's to change. One with `survived` near its `count` is kept, and grows the heap.

JIT code allocates inline, without calling the runtime; the sites are read off the allocator's runs at each line and
call, so they're counted the same. The sites' counts add up to the header's `allocs`. Each statement tells the
runtime its line, which makes the counts pass slower still.

In a test, `expect allocs { ... } == n` names what the block made when it fails:

```
  a_test.wika:3: expect allocs { ... } == 0
    allocs { ... } is 3
    made 2 P, 1 list
```

## wika perf: what hot code shouldn't do

`wika perf f.wika [args]` runs three passes (counts, wall, in which the optimizing tier says what its code still does,
and samples) and reports lines in hot code (1% of all calls and loop iterations, of the samples, or of all
allocations) that do what hot code shouldn't, each with a code `wika explain` describes, most time first:

```
f.wika:15:3: warning: 2997000 string made here, in mixed (83% of all allocations, 100% of the time on this line), 863 lived through a collection: an operation on values it doesn't know the types of (+ on strings makes a string) [hot-alloc]
f.wika:15:3: warning: `+` here isn't always on numbers (both operands, in mixed (3000 calls, 3000000 iterations), 100% of the time on this line): the optimized code calls the runtime for it each time [hot-generic]
f.wika:21:1: warning: big isn't optimized: it has a long list (3000 calls, 300000 iterations), 0.1% of the time in it [hot-unoptimized]
f.wika:10:3: warning: 300000 Q made here, in kept (8.3% of all allocations, under 0.1% of the time on this line), 100 lived through a collection: the optimized code keeps it: it escapes (stored in a field, list or global, returned, or passed to a call it didn't inline) [hot-alloc]
f.wika:19:1: warning: the optimized code for go kept failing a check here and was compiled again; its operand was an f32s of 2 (4000 calls, 40000 iterations), 0% of the time in go [hot-deopt]
where the time goes:
  f.wika:13 mixed: 100% of the time, 2 findings
  f.wika:21 big: 0.1% of the time, 1 finding
  f.wika:8 kept: under 0.1% of the time, 1 finding
  f.wika:19 get: under 0.1% of the time, nothing above: its cost is the work itself (the algorithm, or how often it runs)
  f.wika:3 gone: under 0.1% of the time, nothing above: its cost is the work itself (the algorithm, or how often it runs)
  f.wika:20 go: 0% of the time, 1 finding
```

- `hot-alloc`: an allocation site the optimizing tier didn't remove, and why: it escapes, a call (a builtin's, or one
  not inlined) makes it, a literal, string formatting, generic arithmetic, an object of a class it doesn't know, or
  the code that ran wasn't optimized. An instance that never escapes is scalarized and isn't reported.
- `hot-generic`: arithmetic or a comparison on values that aren't always numbers, and which operand.
- `hot-deopt`: optimized code whose guard kept failing, with the shape it met.
- `hot-unoptimized`: a hot fn the optimizing tier can't compile, or whose optimized code most calls pass over (an entry
  guard failing), and allocations at the top level, which is never optimized.

"Where the time goes" lists the hottest functions with their findings: a hot function with none costs what its work
costs, and the way to make it faster is to do less of it. (Here `mixed`'s string building is nearly all of the time.)

- `--replay log` runs the passes from a recording (`wika --record log f.wika`), so they do the same work; without it a
  program that reads the clock or input may not, and wika perf says so. `--repeat n`: n samples runs, summed.
- `--save run.prof` keeps the three passes; `wika perf run.prof` reports from a profile that has a counts and a wall
  pass (`wika --replay log --profile run.prof --passes counts,wall,samples f.wika`), without running anything.
- `--json`: one `finding` per line (`code`, `key`, `file`, `line`, `col`, `fn` and its `fnLine`, `fnEnd`, `hash`
  and `steps`, `allocs`, `time` (% of the samples), `message`, `rule`, `fix`), a `hot` record for each of the hottest
  functions (`time`, `calls`, `iters`, `allocs`, `findings`), and a `perf` summary (`seconds` of the wall pass,
  `steps`, `allocs`, `samples`).
- `--baseline report.json`: an earlier `--json` report. Each finding is `new` or `still` there (by its `key`:
  code, file, function and what, so it holds while lines move), those gone are `fixed`, and the summary has the
  baseline's seconds, steps and allocations beside these. `--check` exits 1 when there's a finding (with a baseline:
  a new one), for CI.

An agent's loop: `wika perf --json --save before.prof f.wika > before.json`, change the code the first finding names,
`wika perf --json --baseline before.json f.wika`, and keep the change if its finding is fixed and nothing new came.

Which allocations the optimizing tier removed is read per line from its code, so two allocations on one line count
together. The runs are native only; the report is a wika program, std/tools/perf.wika, which wika perf runs on the
profile (`wika std/tools/perf.wika -- [--json] [--baseline b] run.prof` anywhere wika runs, wasm too).

## frames

`present()` ends a frame (a program that doesn't call it can call `frameMark()`). With frames, a profile also has
`{"type":"frames"}`, the frame times' percentiles and their log2 histogram (`msLog2`: frames by lower bound in ms),
then a `{"type":"frame","n","ms"}` record per frame; the counts pass adds each frame's exact `steps` and `allocs`.
A function's record gets `callsPerFrame` (and `itersPerFrame`): how many frames called it 1, 2-3, 4-7, ... times,
keyed by the lower bound. A total says how much; the distribution says whether it is the same every frame or a
spike, and how big N gets, which is what deciding where code should run (the GPU, gangs of lanes) turns on.

## hitches

Every pass also keeps the events wika owns, each in the frame it happened in: a collection (`gc`, named with the heap
it kept and the memory its live lists, maps and buffers hold outside it), a compile (`compile`: tier 2, on-stack replacement, named with the function), a hot reload (`reload`), and
std/gpu's shader and pipeline compiles (`pipeline`, named with the entry point). `{"type":"events","kinds":{"gc":{"n",
"us","maxUs","slowest"},...}}` sums them (`slowest`: the kind's ten longest, named: which functions' compiles took
the time), and each frame slower than twice the median and 4 ms more gets a record of what
happened in it, longest first:

```
{"type":"hitch","n":20,"ms":11.7,"p50":0.17,"eventsMs":2.0,"events":[{"kind":"gc","name":"16384 KB kept, 4775 KB in lists, maps and buffers","us":1321}]}
```

The frame's own record has the rest: its counters, among them `gc.pauseUs`, `compileUs`, `gpu.pipelineUs` and
`gpu.readWaitUs` (a readback's wait). A hitch with little in `eventsMs` is the program's own work, which the counts
pass's `steps` and `allocs` for the frame show. Live is where pacing shows: a replay skips sleeps and runs flat out,
so its frames measure throughput. Record with `--record log` while profiling to explain a live hitch with exact
counts in replay later.

**Isolates.** Counters for `isolate.spawns` and `isolate.spawnBytes` (its arguments and every global, copied),
`isolate.sends` and `isolate.sendBytes`, `chan.full` (sends that waited for room), `isolate.blockedUs` (time
waiting on another isolate), `isolate.background` (host calls on a thread of their own) and `atomic.retries`
(atomic blocks run again after a conflict).

**GPU memory.** A buffer record's `held` and `heldBytes` are the buffers made there and never freed, still held as
the program exits: `wika map --profile` says "never freed". Handles are freed by hand, so this is where leaks show.

## counters

`profileCount("spawned", n)` adds to a counter of the profile's (and does nothing when not profiling). Every
pass's header has each counter's total (`"counters":{"spawned":120}`); with frames, the `frames` record has each
one's per-frame `p50`, `p95` and `max`, and each `frame` record the counts it made. A library outside wika counts
the same way: natively with `wika_profile_counter(name)` (an id, or -1 when not profiling) and
`wika_profile_add(id, n)`, found with dlsym; a JavaScript module through its host's `wika.count(name, n)`.

std/gpu counts, per frame: `gpu.uploads` and `gpu.uploadBytes` (buffers made with data, writes, texture writes),
`gpu.readbacks`, `gpu.readBytes` and `gpu.readWaitUs` (reads of buffers, textures and pixels, and how long the CPU
waited for the GPU: its work so far, then the copy), `gpu.dispatches`, `gpu.draws`, `gpu.submits`, `gpu.buffers`
(made) and `gpu.buffersRead` (buffers the CPU has read back, each once: the rest stay on the GPU). A count ending
in `Us` is a time in microseconds, so not the same from run to run. In the browser, a module that runs on the page's
thread (std/gpu with wika-mt.wasm) can't reach the profile, and counts nothing.

## gpu fns run on the CPU

A gpu fn run on the CPU (`gpuDispatch`, a pipeline's stages drawn by `gpuDraw`, std/gpu without a GPU) gets a
`{"type":"gpu"}` record, keyed as its declaration is: `invocations`; `alone`, those run one at a time (a
workgroup that meets at barriers and is larger than a gang of lanes); `nodes`, the IR nodes its gangs evaluated;
`laneFill`, the share of the gangs' lanes live at those nodes (divergence: lanes an `if` turned off still take
their turn); `byLane`, nodes evaluated a lane at a time, not across the gang (a table read, a texture's sample, an
atomic); and `gathers`, reads of a table or local list whose index varies across the lanes. The CPU runs gangs as
a GPU runs subgroups, so these say how the code would sit on one, without one.

## wall, and several passes over one replay

`--pass wall` measures nothing but the run's wall time (`seconds`) and its frames: the program as it runs
unprofiled. Every header has `seconds` and `state`: a hash of the program's state at exit (every global's value,
followed through lists, maps, instances and closures, by content, never by address).

A replay does the same work every time (`wika --record log game.wika`, then `--replay log`), so one recording can be
measured once per instrument:

```
wika --replay play.log --profile out --passes counts,samples,wall --repeat 20 game.wika
```

runs the program once per pass (the samples pass 20 times, its counts summed: 20 replays of a 16 ms hitch at 1 kHz
give some 300 samples of it), and writes their reports to `out`, one after another. Each must end in the same
`state`; one that doesn't changed what the program did, and the exit status is 1. Only the first run's output is
shown. Without a replay, runs differ, so `--passes` asks for one.

## time: chosen functions, every call

```
wika --profile out --time update,draw game.wika
node web/run.mjs --profile out --time update,draw game.wika
```

times each call of the functions named (a method by its name, or as `Class.name`) on entry and exit: `ms`, the
time in it in all; `selfMs`, the time in it less that in timed functions it called; `callUs`, a log2 histogram of
its calls' durations (calls by lower bound in microseconds; `"0"`: under 2 us), where a hitch shows as the few
calls far to the right. With `calls` and `iters`. Nothing else is instrumented, so the rest of the program runs as
it does unprofiled; the timed functions stay in tier 1 (they never tier up or get inlined), and a call costs two
clock reads, so time a function that does some work per call, not a two-line helper called a million times a
frame. It works without a replay, natively and in wasm (where a clock read is coarser), and as a pass of
`--passes counts,time,wall --time update,draw`.

## samples: where the time goes

```
wika --profile out --pass samples game.wika
```

About once a millisecond (jittered, so it doesn't beat with 60 Hz frames), each thread running isolates that is on
a core is interrupted and its stack recorded: the program runs as it does unprofiled (tier 2, inlining, on-stack
replacement), and waiting isn't sampled. Each function gets `self` (samples whose innermost wika frame was its own:
code inlined into another counts as its own function), `total` (samples with it anywhere on the stack), and, of
its self samples, `native` (taken in the runtime on its behalf: a builtin, a helper such as `%`, the gpu runner),
`compile` and `gc`. The header has the samples in all, `outside` (no wika frame: the runtime between calls),
`compile`, `gc` and `dropped` (the recorder was full).

`{"type":"line"}` records count self samples per source line; `{"type":"stack","stack":"main;draw;shade","n":12}`
records are collapsed stacks, outermost first, ready for a flame graph (`jq -r 'select(.type=="stack") | "\(.stack) \(.n)"'`
gives the format flamegraph.pl and speedscope read).

Natively only: wasm can't be interrupted, and `node web/run.mjs --pass samples` says so.

## wika map --gpu: what could run where

```
wika --profile run.prof game.wika
wika map --gpu --profile run.prof game.wika
```

says, of each top-level function, `gpu fn`, `could be a gpu fn (numbers as f32s)`, or `not a gpu fn:` and why, with
the line that stops it (a string, a closure, recursion, a global it reads, a call to something that isn't a gpu fn),
and how exact it is (with the line that makes it so, which may be in a function it calls):

- `exact`: the same bits on the CPU (wika runs gpu fns in exact f32) and on any GPU.
- `within tolerance`: `sin`, `exp`, a division, `a * b + c` (a GPU may fuse it into one rounding): a few ulps apart.
- `order-dependent`: float atomics, subgroup sums: the result depends on the order the GPU ran them in.

Only an exact function can move between the CPU and the GPU without changing what the program does. With a profile,
each function also shows its calls (and per frame); an exact one that could be a gpu fn and runs over a thousand times
a frame is `a candidate`. `--json` gives the same as fields: `gpu` (`fn`, `could`, `no`), `gpuWhy`, `gpuWhyLine`,
`exact`, `exactWhy`, `exactLine`, `calls`, `iters`, `frames`, `parity`.

**Parity.** `gpu.open({parity: n})` runs every nth `g.map` on the CPU too and compares the bits: `g.parityLog` has
each gpu fn's checks, values and differing values (and the largest difference, in ulps and absolutely), and a
profile has a `{"type":"parity"}` record per check, which `wika map --gpu --profile` sums: "the same bits on the
profiled GPU (8192 values checked)", or how many differed and by how much. It costs a readback and a CPU run per
check, so it's for development.

**Evidence.** For a function that could be a gpu fn, how much would it matter that its numbers become f32s?

```
wika --record play.log game.wika
wika --replay play.log --profile out --evidence step game.wika
```

replays twice: once as the program is, once with `step` run as a gpu fn would run it (in exact f32), each call
also run the other way to compare. `out` gets `{"type":"evidence","calls","differ","maxAbs","maxRel"}` (its calls'
largest difference), then `{"type":"parted","frame","frames","sameEnd"}`: the first frame whose program state
(the `state` hash, at each frame's end) differs between the two runs, and whether they end the same. A function
whose difference never reaches the state is safe to move; one that parts the runs at frame 0 changes the game.

**Where buffers go.** When profiling natively, std/gpu remembers the line of your code that made each buffer, and
the profile gets a `{"type":"buffer","site"}` record per line: the buffers made there, their bytes, the CPU's writes
(and bytes), the dispatches and draws that used them, the CPU's reads back, and the frames they were used in.
`wika map --profile` lists them as `read back`, `stays on the GPU`, `drawn`, `computed and drawn on the GPU` or
`unused`: a buffer that is read back every frame waits on the GPU every frame; one only drawn could be computed
there.

## Placing work

`g.map(f, data, args)` over an f32s sends it to the GPU and reads it back: about 0.4 ms on an M-series Mac whatever
its size, more than the CPU takes to do 65,536 numbers of a small fn itself. `gpu.open()` (`place: "auto"`, the default) runs
such a map on the CPU instead (`gpuMap`: in gangs of 64 lanes, on the cores) where `f` is exact and the data is smaller
than `placeBelow` (65536 numbers unless given) and no frame is being recorded (`g.record`); `{place: "cpu"}` runs
every f32s map there, `{place: "gpu"}` none (and `{parity: n}`, which compares the GPU's maps, means "gpu" unless
place is given). `g.cpuMaps` counts
them, and so does the profile's `gpu.mapsOnCpu`. A Buffer's map stays on the GPU, where its data is.

Only exact fns move: `wgsl(f).exact` is `"exact"` where the CPU's f32 and a GPU's give the same bits, `"tolerance"`
where a GPU may differ by a few ulps (`sin`, a division, `a * b + c`, which it may fuse) with `exactWhy` saying
where, and `"order"` where the result depends on the order invocations run in. `wika map --gpu` lists the same. One
caveat: WGSL lets a GPU flush subnormal numbers (below 1.2e-38) to zero, which the CPU doesn't. The choice depends
only on `f`, the data's size and the options, never on a timing, so a replay places each map where the recorded
run did.

## The GPU, as the CPU models it

The CPU runs gpu fns as a GPU does: in gangs of lanes, masked where they diverge. So it can say what each line of a
draw or dispatch costs, exactly, on any machine, without a GPU's counters:

```
var r = gpuDispatch(cull, {workgroups: n, groups: [...], profile: true})
var pic = gpuDraw({vertex: vs, fragment: fs, ..., profile: true})      // pic.profile: {vertex, fragment, cost, shaded}
g.record(true)  ...one frame...  var r = g.replay({profile: true})     // every dispatch and draw of the frame
```

Each fn's report: `invocations`; `nodes`, the IR nodes it ran, a lane each (the work); `laneFill`, of the lanes its
gangs had, those that ran (divergence); `gathers` (a table or local list read with an index that varies across the
lanes); `byLane` (run a lane at a time: a texture's sample, an atomic); `atomics` and `conflicts` (lanes of a gang on
the same place as another: they wait on each other); then `lines`, the same by wika line, most work first, and
`loops`, each loop's runs and how many times it went round (`trips`, a log2 histogram: `{"0": runs that didn't, "1",
"2": 2-3, "4": 4-7, ...}`), the spread that sets how long a gang's slowest lane keeps the rest waiting. A draw's
picture also has `cost` (f32s, each pixel's fragments' nodes: where shading costs, as an image), `shaded` (u32s, each
pixel's fragments: overdraw), and `helpers` (lanes a GPU runs in 2x2 quads outside the triangle: small triangles waste
them). gpuDispatch runs on one thread when profiling.

`g.replay({profile: true})` does a recorded frame again on the CPU (its dispatches, passes into textures, draws,
`drawIndirect`s, with counts as the replay's dispatches wrote them, and paints) and returns its picture with `profile`
(a report for each dispatch and draw, in order), `cost` and `shaded` summed over the frame's draws, and `passes`;
`wika --profile` gets a `{"type":"gpuReplay"}` record for each fn of each. A buffer or texture the GPU changed is read
back where the frame first uses it; a WGSL pipeline can't run on the CPU, so a WGSL dispatch's buffers, and a pass a
WGSL pipeline drew into, are read back after it (a WGSL draw into the frame isn't replayed). These are counts of the
CPU's model, the same on every machine: what a particular GPU does with them (its subgroup size, its caches) is the
GPU's timestamps' and counters' to say.

## The GPU's own times

Where the device has `timestamp-query`, `wika --profile` times each GPU pass. Natively (Dawn) a dispatch or a draw is a
pass of its own, so each is timed as it runs, nothing changed but the timestamps written, and Dawn is told not to
round them. Each pipeline gets a `{"type":"gpuPass"}` record: its `name` (its gpu fn's, `vs/fs` for a render
pipeline's two, or the `label` given to `g.compute` / `g.render`), `passes`, their `ms`, `meanUs` and `maxUs`;
`{"type":"gpuFrames"}` gives the GPU time of wika's frames (`n`, and `us`: p50, p95, max), and `{"type":"gpuDevice"}`
what the device can time. Each frame counts `gpu.passes` and `gpu.passUs`, in the frame the times come back in (a
frame or two after the passes: they are read without waiting).

```
{"type":"gpuDevice","name":"Apple M2 Max","timestamps":"per pass","quantized":false,"metalCounterSets":["timestamp"],"metalSampleAt":["stage"]}
{"type":"gpuPass","name":"twice","passes":20,"ms":2.2343,"meanUs":111.71,"maxUs":118.25}
```

On Apple's GPUs Dawn takes these from Metal's counter sample buffers at pass boundaries; `metalCounterSets` and
`metalSampleAt` say what else the device has (Apple's GPUs: timestamps, at stage boundaries only, so a vertex
stage's time apart from its fragments' would need Metal encoding of wika's own, not Dawn's). Apple's GPUs are
tile-based: a pass's vertex and fragment work overlap other passes', so the passes' times needn't add up to the
frame's. In the browser (gpu.js) the passes are counted (`gpu.passes`, `gpu.passUs`) but not by pipeline, since a
frame's draws go as one pass, and the browser rounds the times (Chrome to 100 µs, unless its developer features are
on), so a short pass may count 0. Without `timestamp-query` there are no GPU times; the frames' CPU times remain.

## Starting warm

A function goes to tier 2 (the optimizing compiler) after 1000 calls (`WIKA_HOT`), and until then runs as tier 1
does. A profile records the functions that went there, or (counting keeps functions in tier 1) were called often
enough to: `{"type":"tier","name"}`. Given it, a run starts them nearly hot, 32 calls from tier 2, enough for their
inline caches to see their types:

```
wika --profile run.prof game.wika
wika --warm run.prof game.wika
```

A hot reload does the same for what it recompiles: a function that was in tier 2 before the reload starts nearly hot
again instead of counting to 1000 calls, so a live update isn't slow for the first seconds after it. Which functions
start warm comes from the profile, never from timing: replaying a warm run with the same `--warm` profile tiers the
same functions at the same calls.

## Comparing, exporting and importing

`wika profile diff a.prof b.prof` lists the functions that moved between two profiles of one pass, the most moved
first (counts: steps; samples: their share of the samples in wika's code; time: ms), and why, from their hashes:
"its code changed", "its own code unchanged; a function it calls changed", or "its code and its callees'
unchanged: its callers or the input moved it". A function whose counts and hashes are both the same isn't listed:
it needn't be measured again. `--json` gives a record per function (`code`: changed, callees changed, unchanged,
new, gone; `from`, `to` and each count as `[a, b]`) and per counter that changed.

Other profilers can show wika's names instead of wika doing their work. Natively, `WIKA_PERF_MAP=1` writes
`/tmp/perf-<pid>.map`, a line per compiled body (`start size name (file)`), which samply (`samply record wika
game.wika`), perf and other profilers read to name JIT code: full native stacks and the machine's own counters.
wika.wasm names its functions in each module's name section (`name@slot`), so Chrome's and Node's profilers show
them. `wika profile import x.cpuprofile -o out.prof` (Chrome's Performance panel saved, or `node --cpu-prof`) turns
one into a samples pass: each wika function's `self` and `total` and its stacks, the rest (wika's runtime,
JavaScript, the browser) counted `outside`. Such a profile has names but no files or hashes; `wika profile diff`
matches it to a native one by name.

`wika profile diff` and `import` are wika programs, std/tools/profile.wika (`wika profile ...` runs it; it finds std/
beside build/ or at $WIKA_STD). So are the runs `--passes`, `--ablate`, `--causal`, `--evidence`, `--gpu-ablate` and
`wika perf` make, and how their reports are put together: std/tools/runs.wika, which runs wikaPath() again. A
run's stdin is /dev/null, and its output is passed on a line at a time.

**Players' sessions.** `wika --record s.log --profile s.prof --pass wall --keep-if-slower 50 game.wika` costs a
session what recording and the wall pass do (no per-function instrumentation; frame times, counters and events),
and keeps the log and the profile only if a frame took 50 ms or more: a session that went well leaves nothing to
upload. One that didn't leaves its log, which `wika --replay s.log --profile out game.wika` runs again under full
instrumentation, the same run with exact counts, and its hitch records. The functions' hashes let sessions on
different builds be compared where the functions didn't change.

## What if: ablation and causal profiling

Samples say where the time went; these two say what changing it would give.

**Ablation**: `wika --replay s.log --profile out --ablate f game.wika` runs the replay three times: as it is, keeping
each of f's results, and returning those results instead of running f. The `{"type":"ablation"}` record gives f's
calls, both runs' `seconds`, the time `saved` and its `share`, both runs' median and slowest frame (`frameP50`,
`frameMax`), and `sameEnd`: whether the run without f ended in the same state. It answers "what if f cost nothing"
with f's real results, so the frame times are the program's own. Only a pure f can be ablated: if f does anything
but return its result (writes a global, prints), the replay leaves the recording and wika says so. f runs in
tier 1 in every run (its calls are counted and its results kept), and its results may be numbers, bools, nil,
strings, buffers (f32s, u32s, i32s, u8s), and lists and maps of them (a fresh copy each call, as f would make).

**Causal profiling** (as [Coz](https://github.com/plasma-umass/coz) does): `wika --profile out --causal f
[--speedups 0,25,50,75,100] game.wika` runs the program once for each speedup s. While f runs on one isolate, every
other isolate pauses s times as long (at its next safepoint, frame, channel operation or end: a ticker asks every
half millisecond while f runs). An isolate woken by another was waiting and would have waited anyway, so it owes
nothing for that time. The run is then longer by the delay owed, and its frames per second of virtual time
(seconds minus the delay) are the program's as if f were s faster. Each `{"type":"causal"}` record gives the
speedup, f's calls, frames, `seconds`, `virtual`, `fps` and `gain` over the run at 0 (f hooked, nothing delayed).
A function on the critical path gains; one an isolate runs while another waits on something slower gains nothing,
however much time samples put in it:

```
fn heavy(n) { ... }                  // 4 ms, on a spawned isolate
fn side(n) { ... }                   // 1 ms, on the main one
for f in 0..30 { var t = spawn heavy(400000)  side(100000)  t.join()  frameMark() }
```

`--causal heavy`: 50% faster gives about +95% frames per second; `--causal side`: about 0. Progress is counted in
frames (`frameMark()`, `g.frame()`), so the program must mark them. It needs isolates on threads: a single-threaded
program (and wika.wasm) gets nothing from it that ablation doesn't give. f runs as it does unprofiled: it tiers up
as it would, and its optimized code times its calls, as does code that inlines it, so the delays are what f
really costs, not what tier 1 would. (Only the main isolate is sampled: on a spawned one, f tiers up by its call
count.) Times vary from run to run; a gain under a few percent is noise.

**The GPU's part**: `wika --profile out --gpu-ablate fragment,quarter game.wika` runs the program as it is, then once
per mode with std/gpu's work cut down: `fragment`, every render pipeline's fragment stage replaced by one writing
zeros (nothing shaded); `quarter`, the frame's draws covering its top-left quarter (a quarter of the pixels shaded,
the geometry the same). Each `{"type":"gpuAblation"}` record gives both runs' `seconds`, median and 95th-percentile
frame (`frameP50`, `frameP95`), the GPU's median frame where it times passes (`gpuP50`, -1 where it can't), and the
frame time `saved`. A frame that gets much faster without its fragments was bound by shading; one that doesn't was
bound by the CPU, the vertices, or waiting. The pictures are wrong in these runs, so this is natively only, and what
reads pixels back reads the ablated ones.

## What a profile can't promise

- Memory: collection is conservative (it scans stacks for anything that looks like a pointer), so what is retained,
  and when a collection runs, can differ between two runs of one replay. Allocation counts don't.
- Isolates: a replay runs background calls inline and doesn't log the order messages arrive in, so a program of
  several isolates isn't profiled exactly as it ships. Counts per function still add up across isolates.
- wasm: it can't be interrupted, so there is no samples pass there; a clock read is coarser.
- Times (`seconds`, `ms`, counters ending in `Us`) vary from run to run; counts don't.
