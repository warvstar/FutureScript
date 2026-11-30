# Profiling

`fut --profile out file.fut` runs a program and writes what it measured to `out`, one JSON object per line: a
header (`"type":"profile"`, with the pass and its totals), then records. Every record about a function is keyed
as `fut map --json` keys its declaration (`file`, `name`, `line`, `end`, `hash`, `deep`), so a tool can join a
profile with the map, with another profile, or with an older run of the same code, and know when a number is
stale: `hash` changes when the function's text does, `deep` when its text or that of anything it may call does.

A pass measures one thing, so one instrument's overhead never shows up in another's numbers. `--pass` picks it.

## counts (the default): exact, the same everywhere

```
fut --profile out game.fut
node web/run.mjs --profile out game.fut      # the same numbers, in wasm
```

Each function that ran gets `calls`, `iters` (the iterations of its loops: each back-edge) and `allocs` (the
objects allocated while it was the innermost fut function running, the builtins it called included). The header
has the allocations in all, and `topAllocs`, those made while no fut function ran.

These are counts, not times. They are the same natively and in wasm, with one isolate or many, on every run, so
CI can check them without noise; `expect steps { ... } <= n` and `expect allocs { ... } <= n` check the same
quantities in a test (a function's steps are its `calls` plus its `iters`). To count exactly, every function stays
in tier 1 (nothing tiers up), and each call and return also calls into the runtime: a call-heavy loop runs 10-20x
slower than optimized code. An entry outlives hot reloads: a reload that changes a function starts a new entry
(its `hash` differs), and `deep` is the latest compile's.

What it doesn't follow: a fiber's `yield` (the count goes on with whatever function ran last on that isolate), and
an error a builtin catches (fut code's `catch` puts the count back where it was).

A wasm host passes `profile: true` to `createFut` and reads `fut.profileReport()` when it wants the numbers.

## frames

`present()` ends a frame (a program that doesn't call it can call `frameMark()`). With frames, a profile also has
`{"type":"frames"}`, the frame times' percentiles and their log2 histogram (`msLog2`: frames by lower bound in ms),
then a `{"type":"frame","n","ms"}` record per frame; the counts pass adds each frame's exact `steps` and `allocs`.
A function's record gets `callsPerFrame` (and `itersPerFrame`): how many frames called it 1, 2-3, 4-7, ... times,
keyed by the lower bound. A total says how much; the distribution says whether it is the same every frame or a
spike, and how big N gets, which is what deciding where code should run (the GPU, gangs of lanes) turns on.

## counters

`profileCount("spawned", n)` adds to a counter of the profile's (and does nothing when not profiling). Every
pass's header has each counter's total (`"counters":{"spawned":120}`); with frames, the `frames` record has each
one's per-frame `p50`, `p95` and `max`, and each `frame` record the counts it made. A library outside fut counts
the same way: natively with `fut_profile_counter(name)` (an id, or -1 when not profiling) and
`fut_profile_add(id, n)`, found with dlsym; a JavaScript module through its host's `fut.count(name, n)`.

std/gpu counts, per frame: `gpu.uploads` and `gpu.uploadBytes` (buffers made with data, writes, texture writes),
`gpu.readbacks`, `gpu.readBytes` and `gpu.readWaitUs` (reads of buffers, textures and pixels, and how long the CPU
waited for the GPU: its work so far, then the copy), `gpu.dispatches`, `gpu.draws`, `gpu.submits`, `gpu.buffers`
(made) and `gpu.buffersRead` (buffers the CPU has read back, each once: the rest stay on the GPU). A count ending
in `Us` is a time in microseconds, so not the same from run to run. In the browser, a module that runs on the page's
thread (std/gpu with fut-mt.wasm) can't reach the profile, and counts nothing.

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

A replay does the same work every time (`fut --record log game.fut`, then `--replay log`), so one recording can be
measured once per instrument:

```
fut --replay play.log --profile out --passes counts,samples,wall --repeat 20 game.fut
```

runs the program once per pass (the samples pass 20 times, its counts summed: 20 replays of a 16 ms hitch at 1 kHz
give some 300 samples of it), and writes their reports to `out`, one after another. Each must end in the same
`state`; one that doesn't changed what the program did, and the exit status is 1. Only the first run's output is
shown. Without a replay, runs differ, so `--passes` asks for one.

## time: chosen functions, every call

```
fut --profile out --time update,draw game.fut
node web/run.mjs --profile out --time update,draw game.fut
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
fut --profile out --pass samples game.fut
```

About once a millisecond (jittered, so it doesn't beat with 60 Hz frames), each thread running isolates that is on
a core is interrupted and its stack recorded: the program runs as it does unprofiled (tier 2, inlining, on-stack
replacement), and waiting isn't sampled. Each function gets `self` (samples whose innermost fut frame was its own:
code inlined into another counts as its own function), `total` (samples with it anywhere on the stack), and, of
its self samples, `native` (taken in the runtime on its behalf: a builtin, a helper such as `%`, the gpu runner),
`compile` and `gc`. The header has the samples in all, `outside` (no fut frame: the runtime between calls),
`compile`, `gc` and `dropped` (the recorder was full).

`{"type":"line"}` records count self samples per source line; `{"type":"stack","stack":"main;draw;shade","n":12}`
records are collapsed stacks, outermost first, ready for a flame graph (`jq -r 'select(.type=="stack") | "\(.stack) \(.n)"'`
gives the format flamegraph.pl and speedscope read).

Natively only: wasm can't be interrupted, and `node web/run.mjs --pass samples` says so.

## What a profile can't promise

- Memory: collection is conservative (it scans stacks for anything that looks like a pointer), so what is retained,
  and when a collection runs, can differ between two runs of one replay. Allocation counts don't.
- Isolates: a replay runs background calls inline and doesn't log the order messages arrive in, so a program of
  several isolates isn't profiled exactly as it ships. Counts per function still add up across isolates.
- wasm: it can't be interrupted, so there is no samples pass there; a clock read is coarser.
- Times (`seconds`, `ms`, counters ending in `Us`) vary from run to run; counts don't.
