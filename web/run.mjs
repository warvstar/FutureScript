#!/usr/bin/env node
// Run wika on WebAssembly in Node: node web/run.mjs [-w | -v] [file.wika]   (no file: REPL). Same flags as build/wika,
// including `node web/run.mjs test [--json] [--filter text] file.wika`.
import { readFileSync, statSync, writeFileSync } from "node:fs";
import { resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { setFlagsFromString } from "node:v8";
import { Worker } from "node:worker_threads";
import { createWika } from "./wika.js";
import { nodeOptions } from "./node.mjs";

// Node 26 can hang in process.exit(): it joins V8's worker threads, and one compiling baseline code in the background
// may be waiting for a garbage collection that only this thread, now exiting, would run (1 run in about 160 of a busy
// suite's; build.py's hang sample). Baseline code compiled on this thread instead can't wait on it.
setFlagsFromString("--no-concurrent-sparkplug");

let file = "", watch = false, verbose = false, json = false, filter = "", check = false, pub = false, only = "", effects = false, budget = 64000;
const testFiles = [];
const argv = process.argv.slice(2), testing = argv[0] == "test", api = argv[0] == "api", map = argv[0] == "map", explain = argv[0] == "explain";
const usage = "usage: node web/run.mjs [-w | -v] [--seed n] [--profile out] [file.wika]   (no file: REPL)\n       node web/run.mjs test [--json] [--filter text] file.wika\n       node web/run.mjs api [--check] file.wika\n       node web/run.mjs map [--pub] [--json] [--effects] [--budget n] file.wika [name...]\n       node web/run.mjs explain [code]\n";
let seed = 0, threads = 0, args = [], profile = "", timed = "";  // profile: --profile out (src/profile.cpp); timed: --time f,g  // args: what follows the program's file (args()); --seed n: which interleaving of a program's isolates; --threads n: the pool's size (wika-mt.wasm)
for (let i = testing || api || map ? 1 : 0; i < argv.length && !explain; i++) {
  const a = argv[i];
  if (!testing && !api && !map && file) { args = argv.slice(i + (a == "--")); break; }  // args(): all that follows the program's file, flags too (a "--" first dropped)
  if (map && a == "--pub") pub = true;
  else if (map && a == "--json") json = true;
  else if (map && a == "--effects") effects = true;
  else if (map && a == "--budget" && /^\d+[kK]?$/.test(argv[i + 1] ?? "")) budget = parseInt(argv[++i]) * (/k$/i.test(argv[i]) ? 1000 : 1);  // tokens (0: no limit)
  else if (map && file && a[0] != "-") only += (only ? " " : "") + a;
  else if (api && a == "--check") check = true;
  else if (testing && a == "--json") json = true;
  else if (testing && a == "--filter" && i + 1 < argv.length) filter = argv[++i];
  else if (testing && a == "--timeout" && i + 1 < argv.length) i++;  // tests share one process here: no per-test timeout
  else if (testing && a == "--changed") {}  // ... and no traces: every test runs
  else if (a == "--seed" && i + 1 < argv.length) seed = +argv[++i];
  else if (a == "--threads" && i + 1 < argv.length) threads = +argv[++i];
  else if (a == "--profile" && i + 1 < argv.length && !testing && !api && !map) profile = resolve(argv[++i]);
  else if (a == "--time" && i + 1 < argv.length && !testing) timed = argv[++i];
  else if (a == "--pass" && i + 1 < argv.length && !testing) {  // what --profile measures: only counts here
    if (argv[++i] != "counts" && argv[i] != "time") process.stderr.write(`--pass ${argv[i]}: wasm can't be interrupted to sample it; profile time natively (build/wika --profile out --pass samples)\n`), process.exit(2);
  }
  else if (a == "-w" && !testing) watch = verbose = true;
  else if (a == "-v") verbose = true;
  else if (a[0] == "-") process.stderr.write(usage), process.exit(2);
  else { file = resolve(a); if (testing) testFiles.push(file); }
}
if (profile && process.env.WIKA_SPLIT) process.stderr.write("--profile: the program's own instance must compile it (no WIKA_SPLIT)\n"), process.exit(2);
if (testFiles.length > 1) {
  let status = 0;
  for (const path of testFiles) {
    const args = ["test", ...(json ? ["--json"] : []), "--filter", filter, path];
    const child = spawnSync(process.execPath, [fileURLToPath(import.meta.url), ...args], { stdio: "inherit" });
    status = Math.max(status, child.status ?? 2);
  }
  process.exit(status);
}
let watched = [file], rewatch = () => {};
const pending = new Int32Array(new SharedArrayBuffer(4));  // the watcher's messages not yet read (see opts.pending)
// WIKA_WASM: another build of wika.wasm (build/wika-mt.wasm, the threads build: isolates run on workers)
const wasmPath = process.env.WIKA_WASM ? resolve(process.env.WIKA_WASM) : fileURLToPath(new URL("../build/wika.wasm", import.meta.url));
const wika = await createWika({
  ...nodeOptions({
    std: process.env.WIKA_STD || fileURLToPath(new URL("../std", import.meta.url)),
    verbose,
    args,
    seed: seed || (testing ? 1 : 0),  // a test's isolates interleave the same way every run
    threads,
    interp: !!process.env.WIKA_INTERP,  // WIKA_INTERP=1: interpret the compiled code (as a static Cloudflare Worker would)
  }),
  wasm: readFileSync(wasmPath),
  interpOpt: !!process.env.WIKA_INTERP_OPT,  // optimize hot functions before interpreting them
  profile: timed ? { time: timed } : !!profile,
  opt: process.env.WIKA_OPT !== "0",  // the optimizing tier (src/lower_wasm.h) before tier 2, unless WIKA_OPT=0 (as natively)
  hotTest: !!process.env.WIKA_HOT,
  osr: !process.env.WIKA_NO_OSR,  // WIKA_NO_OSR=1: a tier-1 frame doesn't carry on in optimized code  // WIKA_HOT=1: functions tier up after 2 calls (testing the tiers)
  split: !!process.env.WIKA_SPLIT,  // WIKA_SPLIT=1: a second instance compiles, and this one applies its patches (wika.js)
  exit: (code) => process.exit(code),
  files: (f) => ((watched = f), rewatch()),
  pending,
  dump: process.env.WIKA_DUMP && ((n) => (b) => writeFileSync(`${process.env.WIKA_DUMP}/m${n++}.wasm`, b))(0),  // debugging: emitted modules
});

const lines = [];  // stdin, split into lines (each keeps its "\n")
let waiting = null, ended = false, partial = "";
function listen(onLine) {
  process.stdin.setEncoding("utf8");
  process.stdin.on("data", (d) => {
    partial += d;
    for (let i; (i = partial.indexOf("\n")) >= 0; partial = partial.slice(i + 1)) onLine(partial.slice(0, i + 1));
  });
  process.stdin.on("end", () => onLine(null));
}

if (explain) process.exit(wika.explain(argv[1]));
if (testing || api || map) {
  if (!file) process.stderr.write(usage), process.exit(2);
  process.exit(testing ? await wika.test(file, json, filter) : api ? await wika.api(file, check) : await wika.map(file, pub, json, only, effects, budget));
}
if (!file) {  // REPL
  listen((l) => { if (l == null) ended = true; else lines.push(l); waiting?.(), (waiting = null); });
  let prompt = "> ";
  for (;;) {
    process.stdout.write(prompt);
    while (!lines.length && !ended) await new Promise((r) => (waiting = r));
    if (!lines.length) process.stdout.write("\n"), process.exit(0);
    prompt = await wika.line(lines.shift());
  }
}
// Poll modification times, like the native watcher, on a thread of its own: this one may be waiting (wika-mt.wasm's
// main isolate, blocked on a channel), so the watcher sets the program's poll bit and counts its message, which the
// program reads at its next poll, or while it waits (see waitFor). Lines typed run in the program.
const watcher = `
  const { parentPort, workerData: { pending, memory, pollAt } } = require("node:worker_threads");
  const { statSync } = require("node:fs");
  let files = [], last = "";
  const stamp = () => files.map((f) => { try { return statSync(f).mtimeMs; } catch { return 0; } }).join();
  parentPort.on("message", (f) => ((files = f), (last = stamp())));  // the files a reload compiled: changes count from now
  setInterval(() => {
    const s = stamp();
    if (s == last) return;
    last = s;
    setTimeout(() => {
      last = stamp(), Atomics.add(pending, 0, 1);
      if (memory) Atomics.or(new Uint32Array(memory.buffer), pollAt >> 2, 1);
      parentPort.postMessage("changed");
    }, 30);
  }, 100);`;
if (watch) {
  const shared = wika.memory.buffer instanceof SharedArrayBuffer;
  const w = new Worker(watcher, { eval: true, workerData: { pending, memory: shared ? wika.memory : null, pollAt: wika.exports.wika_poll() } });
  w.unref(), w.on("message", () => (Atomics.sub(pending, 0, 1), wika.changed()));
  (rewatch = () => w.postMessage(watched))();
  listen((l) => l != null && wika.type(l));
}
if (profile) writeFileSync(profile, ""), process.on("exit", () => writeFileSync(profile, wika.profileReport()));  // however it exits
const st = await wika.run(file, watch);
process.exit(st);
