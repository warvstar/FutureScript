// wika's WebAssembly host, shared by Node (web/run.mjs) and the browser (web/index.html). It instantiates build/wika.wasm
// (the compiler and runtime), installs the modules that compiler emits into the shared function table, suspends and
// resumes fiber stacks with JSPI, and drives the program: run it, reload changed files at safepoints, rerun main().
//
// createWika(opts) options:
//   wasm: wika.wasm (its bytes, or a WebAssembly.Module)
//   module(bytes): the WebAssembly.Module for a module the compiler emitted (default: compile it; a Cloudflare Worker,
//     which can't compile code, finds the one compiled ahead of time -- web/worker.mjs)
//   noTier: bool -- no tier 2, so nothing compiles once the program has loaded
//   split: bool -- compile in a second instance, which makes a patch of each compile (tools/wasm-reloc), and only
//     apply patches in this one, as a client without sources does: one way for code to change, local or remote.
//     Programs, reloads, the REPL and `wika test`; api and map still compile here. No tier 2 (it would compile here).
//     wika-mt.wasm too: the other threads install a patch's modules from the table log, as a compile's.
//   compiler(write): what split's second instance is, made some other way: an object with its patch(file),
//     testPatch(file, json), apiCheck(json) (and replPatch, revertPatch, for those), whose output goes to
//     write(fd, text). A Cloudflare Worker's replays the patches web/worker.mjs made (worker-runtime.js).
//   interp: bool -- execute the emitted bytecode with the interpreter in wika.wasm.
//     tryModule: tryCallBytes() as a WebAssembly.Module (compiled from them if absent)
//   interpOpt: bool -- allow supported optimizing-tier code in the single-threaded interpreter.
//   fetch(url, init): the platform's fetch, for wika's fetch() and fetchAll() (default: globalThis.fetch)
//           read(path): file bytes or null      write(fd, bytes): stdout (1) / stderr (2)
//   verbose: bool                     getenv(name): string or undefined   window(w, h): bool, present(rgba, w, h): Promise
//   run(args, file, source, timeout, extras): {code, out, err, timedOut}, or a Promise of it -- wika in a child process (run()), if
//                     possible; extras {programArgs, env, cwd, input} (or null) only where run.extras is true
//   save(path, text): bool -- write a file (text null: remove it), for `wika api`
//   importModule(path, stamp): Promise of a JS module's namespace (stamp: change it to load the file again)
//   stamp(path): anything that changes when the file does (a modification time), for reloading modules
//   std: the directory of the standard library's packages (import "std/strings")
//   exit(code): end the process (an isolate called exit(), or failed in the host); default: the error is thrown
//   poolSize: (wika-mt.wasm) at most this many threads run a program's isolates (default: cores)
//   cores: how many threads can run at once (default navigator.hardwareConcurrency)
//   seed: the seed that picks how a program's isolates take turns (they share the one thread; default 1)
//   serve: bool -- run(file, true) keeps going after the program finishes: events call the wika functions it gave
//     JavaScript (a page std/ui built), and edits reload it, until the page closes
//   fallback: () => bool -- run()'s first compile failed: true if read() now gives other files to try once (a page
//     whose live sources need a newer compiler goes back to its deployed ones)
//   threads: (wika-mt.wasm, the threads build) {start(thread)}: start a worker that runs createWika({...options,
//     thread}) with this thread's {module, memory, tid, arg} (web/thread.mjs). Without it, wika-mt.wasm runs every
//     isolate on this thread, seeded.
//   thread: (set by thread.mjs) this is one of wika-mt.wasm's threads: run it (wasi_thread_start), not a program
//   main: (a thread that isn't the host's main thread, in a browser: web/wika-worker.js) {ctl, data, bell(), post(msg)}:
//     the line to the page's thread (web/browser.js), which runs the JavaScript a thread proxies to it
//   proxy: which JavaScript runs on the host's main thread (through opts.main) rather than the thread calling it:
//     "declared" (default): a package's modules declared main (wika.pkg: js dom ./dom.js main), and globals only the
//     main thread has (document, alert); "all": every js module and global function too; "none": nothing.
//     A small libc and Math always run where they are called.
//   pending: (with main) an Int32Array the page counts the messages it sent this thread in, unread
//   screen: (a page) its window, for a JS module that draws it itself (std/gpu, with WebGPU): {take(present): a canvas
//     in the window's place (null before window()), present() then calling present() instead of showing the pixel
//     buffer, and opts.present getting null for rgba (the buffer isn't copied out); give(): the window back}. See
//     giveHost.
// The interpreter's try_call(cb, ctx): runs the C++ callback cb(ctx) (a try_table's body) and returns its result, or
// catches a wika exception, stores its payload (i64) at ctx, puts the stack pointer back and returns -1. Static, so a
// Worker can upload it compiled.
export function tryCallBytes(shared) {  // shared: for wika-mt.wasm, whose memory is
  const str = (t) => [t.length, ...new TextEncoder().encode(t)], sec = (id, b) => [id, b.length, ...b];
  const imp = (name, desc) => [...str("env"), ...str(name), ...desc];
  const code = [2, 1, 0x7f, 1, 0x7e,                       // locals: the saved sp (i32), the payload (i64)
    0x23, 0, 0x21, 2,                                        // saved = sp
    0x02, 0x7e, 0x1f, 0x40, 1, 0, 0, 0,                      // block (result i64) try_table (catch tag 0 -> 0)
    0x20, 1, 0x20, 0, 0x11, 0, 0, 0x0f,                      //   return cb(ctx)
    0x0b, 0x00, 0x0b,                                        // end; unreachable; end
    0x21, 3, 0x20, 1, 0x20, 3, 0x37, 3, 0,                   // *ctx = payload
    0x20, 2, 0x24, 0, 0x41, 0x7f, 0x0b];                     // sp = saved; -1
  return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, [3, 0x60, 1, 0x7f, 1, 0x7f, 0x60, 2, 0x7f, 0x7f, 1, 0x7f, 0x60, 1, 0x7e, 0]),
    ...sec(2, [4, ...imp("table", [1, 0x70, 0, 0]), ...imp("memory", shared ? [2, 3, 0, 0x80, 0x80, 0x04] : [2, 0, 0]), ...imp("sp", [3, 0x7f, 1]), ...imp("tag", [4, 0, 2])]),
    ...sec(3, [1, 1]),
    ...sec(7, [1, ...str("try_call"), 0, 0]),
    ...sec(10, [1, code.length, ...code])]);
}
// Values of type any (and fn) cross as JSON text; what is not data crosses by reference (see jsval.cpp): wika
// functions as JS functions that call them (fnOf(id)), JS objects that are not plain data as ids wika holds as Refs
// (refOf(value) -> id, refGet(id) -> value). wika functions made by fnOf carry their id under WIKA.
export const MARK = "\0", WIKA = Symbol("wika function");
export function jsonCodec(fnOf, refOf, refGet) {
  const fromWika = (s) => s.charCodeAt(0) == 34 && s.indexOf("\\") < 0 ? s.slice(1, -1)  // a plain string
    : s.indexOf("\\u0000") < 0 ? JSON.parse(s)  // no references in it
    : JSON.parse(s, (k, v) => {
    if (!v || typeof v != "object" || Array.isArray(v) || !(MARK in v)) return v;
    return v[MARK] == "fn" ? fnOf(v.id) : v[MARK] == "js" ? refGet(v.id) : Number(v.v);
  });
  const toWika = (v) => JSON.stringify(v, (k, x) => {
    // The FFI reserves NUL as its reference tag. External data cannot supply a pre-encoded host handle.
    if (x && typeof x === "object" && Object.hasOwn(x, MARK))
      throw new TypeError("a JavaScript value passed to Wika contains the reserved NUL key");
    if (typeof x == "number") return Number.isFinite(x) ? x : { [MARK]: "num", v: String(x) };
    if (typeof x == "bigint") return Number(x);
    if (x === undefined) return null;
    if (typeof x == "function") return x[WIKA] != null ? { [MARK]: "fn", id: x[WIKA] } : { [MARK]: "js", id: refOf(x) };
    if (typeof x == "symbol") return { [MARK]: "js", id: refOf(x) };
    if (x && typeof x == "object" && !Array.isArray(x) && !(MARK in x)) {
      const p = Object.getPrototypeOf(x);
      if (p !== Object.prototype && p !== null) return { [MARK]: "js", id: refOf(x) };  // a class's instance, a DOM node
    }
    return x;
  });
  return { fromWika, toWika };
}
// A worker thread's line to the page's thread, for calls the page runs (opts.main): a word of state and the
// message (JSON text) in a growable buffer, both shared. The worker waits (Atomics.wait); the page, which can't, is
// rung (a message) and spins only while a wika function it called synchronously runs on the worker.
//   IDLE -> REQ (worker: a call) -> TAKEN (page) -> REPLY (page: its result) -> IDLE (worker)
//   while TAKEN: CB (page: call wika function) -> CBREPLY (worker: its result) -> TAKEN (page); a REQ may come
//   meanwhile (that wika function calls the page too)
// A JS module that exports `wika` (an object) gets what its host can give it there (by whoever loads it: this thread's
// host, or the page's, browser.js): memory, wika's WebAssembly.Memory, in which a ptr argument is an address (good
// during the call; shared in wika-mt.wasm, so the page sees it too), screen (opts.screen), and count(name, n), which
// adds to a counter of wika --profile's (this thread's host only: on the page's thread a module counts nothing).
export function giveHost(m, host) {
  if (m?.wika && typeof m.wika == "object") Object.assign(m.wika, host);
}
export const CH = { IDLE: 0, REQ: 1, TAKEN: 2, REPLY: 3, CB: 4, CBREPLY: 5 };
export function channel() {
  return { ctl: new Int32Array(new SharedArrayBuffer(8)), data: new SharedArrayBuffer(1 << 16, { maxByteLength: 1 << 30 }) };
}
export function chanPut(ch, state, msg) {
  const b = new TextEncoder().encode(JSON.stringify(msg));
  if (ch.data.byteLength < b.length) ch.data.grow(Math.max(b.length, ch.data.byteLength * 2));
  new Uint8Array(ch.data, 0, b.length).set(b), (ch.ctl[1] = b.length);
  Atomics.store(ch.ctl, 0, state), Atomics.notify(ch.ctl, 0);
}
export const chanGet = (ch) => JSON.parse(new TextDecoder().decode(new Uint8Array(ch.data, 0, Atomics.load(ch.ctl, 1)).slice()));

// A patch's tag (tools/wasm-reloc): what made it, which an instance that applies it must match: { build: wika.wasm's
// "wika-build" section, heapMB, noTier, interp, interpOpt }, and sources: a hash of the files it was compiled from, and files,
// their paths ("" and [] if it didn't compile). null if bytes isn't a patch. sourcesFresh(tag, read) tells a cache of
// patches whether the files still are what it was compiled from (read(path): bytes, or null).
export function patchTag(bytes) { return readTag(bytes)?.tag ?? null; }
export function sourcesFresh(tag, read) {
  if (!tag?.sources) return false;
  let h = 0xcbf29ce484222325n;  // as src/compile.cpp, sourcesHash: FNV-1a, 64 bits, each byte string then 0xff
  const add = (b) => { for (const c of [...b, 0xff]) h = ((h ^ BigInt(c)) * 0x100000001b3n) & 0xffffffffffffffffn; };
  for (const f of tag.files) {
    const b = read(f);
    if (!b) return false;
    add(new TextEncoder().encode(f)), add(b);
  }
  return h.toString(16).padStart(16, "0") == tag.sources;
}
const TAG = "WIKP2 ";  // (WIKP1: only the state part was a delta)
function readTag(b) {
  for (let i = 0; i < TAG.length; i++) if (b[i] != TAG.charCodeAt(i)) return null;
  const end = b.indexOf(10);
  return end < 0 ? null : { tag: JSON.parse(new TextDecoder().decode(b.subarray(TAG.length, end))), at: end + 1 };
}
export class Restart extends Error {}  // unwinds to the driver, which reruns main()
export class Exit extends Error { constructor(code) { super("exit " + code), (this.code = code); } }
export class WikaError extends Error { constructor(text) { super(text.split("\n")[0]), (this.text = text); } }  // from apply()

// The memory a module imports, if it does (wika-mt.wasm's: shared): its limits in pages, from the import section.
function memoryImport(bytes) {
  let p = 8;
  const u = () => { let r = 0, k = 0, b; do { b = bytes[p++]; r += (b & 0x7f) * 2 ** k, (k += 7); } while (b & 0x80); return r; };
  const name = () => { const n = u(), s = new TextDecoder().decode(bytes.subarray(p, p + n)); return (p += n), s; };
  while (p < bytes.length) {
    const id = bytes[p++], size = u(), end = p + size;
    if (id == 2) {
      for (let n = u(); n-- > 0;) {
        const mod = name(), field = name(), kind = bytes[p++];
        if (kind == 0) u();
        else if (kind == 1) p++, bytes[p++] & 1 ? (u(), u()) : u();
        else if (kind == 3) p += 2;
        else if (kind == 4) p++, u();
        else if (kind == 2) {
          const flags = bytes[p++], initial = u(), maximum = flags & 1 ? u() : undefined;
          return { module: mod, name: field, initial, maximum, shared: !!(flags & 2) };
        }
      }
      return null;
    }
    p = end;
  }
  return null;
}

// opts.run for a host that can't start processes (a page): wika in another instance of the same module, on this
// thread. base: the options each child starts from (wasm, or a function giving it; read, std, importModule, ...); args as a child process's
// ("test", --json, --filter text, --seed n; --threads n is one thread here). A child that never waits can't be
// stopped from this thread, so its timeout only marks it.
export function runInInstance(base) {
  let n = 0;
  return async (args, file, source, timeout) => {
    const dec = new TextDecoder(), out = [], err = [], path = source != null ? `/tmp/wika-run-${++n}.wika` : file;
    const read = (p) => (source != null && p == path ? new TextEncoder().encode(source) : base.read(p));
    let seed = 0, code = 1, timedOut = false, ended, tid;
    args = args.filter((a, i) => {
      if (a == "--seed" || a == "--threads") return a == "--seed" && (seed = +args[i + 1]), false;
      return !(i > 0 && (args[i - 1] == "--seed" || args[i - 1] == "--threads"));
    });
    const exited = new Promise((r) => (ended = r)), timer = new Promise((r) => (tid = setTimeout(() => r((timedOut = true), -1), timeout * 1000)));
    try {
      if (args.length && args[0] != "test") throw new Error(`run() with args ${JSON.stringify(args)}: a page runs a program, or its tests (args: ["test", ...])`);
      const wika = await createWika({ ...base, wasm: await (typeof base.wasm == "function" ? base.wasm() : base.wasm), read, seed, verbose: false, pending: undefined, write: (fd, b) => (fd == 2 ? err : out).push(typeof b == "string" ? b : dec.decode(b)), exit: (c) => ended(c), problem: undefined, files: undefined, run: runInInstance(base) });
      const fi = args.indexOf("--filter");
      const ran = args[0] == "test" ? wika.test(path, args.includes("--json"), fi > 0 ? args[fi + 1] : "") : wika.run(path, false);
      code = await Promise.race([ran, exited, timer]);
    } catch (e) { err.push(`wika: ${e?.message ?? e}\n`); } finally { clearTimeout(tid); }
    return { code, out: out.join(""), err: err.join(""), timedOut };
  };
}
export async function createWika(opts) {
  const enc = new TextEncoder(), dec = new TextDecoder();
  // opts.split: the instance that compiles (its stderr, apart from [wika] lines, comes out with its patch)
  let compiler = null, compilerErr = [], compilerOut = [];
  // (tier 2 as the program asks: a hot function's goes from the compiler as a patch, opts.hot, tierPoll)
  const makeCompiler = opts.compiler ?? (opts.split && ((w) => createWika({ ...opts, split: false, verbose: false, dump: undefined,
    exit: undefined, standIns: false, write: (fd, b) => w(fd, dec.decode(b)) })));
  if (makeCompiler) {
    compiler = await makeCompiler((fd, s) => (fd == 2 ? compilerErr : compilerOut).push(s));
    opts = { ...opts, noTier: !!opts.noTier || !compiler.tierPatch, revertPatch: () => compiler.revertPatch(), hot: (t, m) => (hotQueue.push([t, m]), poke()) };
  }
  const tag = new WebAssembly.Tag({ parameters: ["i64"] });
  let ex, mem, table, spG, held = new Uint8Array(0);
  let u8v, dvv;  // views of the memory, made again when it grows (a new buffer)
  const u8 = () => (u8v?.buffer === mem.buffer ? u8v : (u8v = new Uint8Array(mem.buffer)));
  const dv = () => (dvv?.buffer === mem.buffer ? dvv : (dvv = new DataView(mem.buffer)));
  let shared = false;  // wika-mt.wasm: the memory is shared (and TextDecoder takes no view of shared memory)
  let taken = false;  // a module draws the window (opts.screen.take): present() doesn't copy out the pixel buffer
  const screen = opts.screen && {
    take(present) { const c = opts.screen.take(present); return (taken = !!c), c; },
    give() { taken = false, opts.screen.give(); },
  };
  const cstr = (p) => {
    const m = u8();
    let e = p, hi = 0;
    while (m[e]) hi |= m[e++];
    if (hi < 128 && e - p < 64) return String.fromCharCode.apply(null, m.subarray(p, e));  // short ASCII: no decoder
    return dec.decode(shared ? m.slice(p, e) : m.subarray(p, e));
  };
  let caught = null;  // what went to stderr since a reload began (its compile errors), while one is under way
  const write = (fd, s) => {
    if (fd == 2 && caught != null) caught += typeof s == "string" ? s : dec.decode(s);
    opts.write(fd, typeof s == "string" ? enc.encode(s) : s);
  };
  const problem = (text) => opts.problem?.(text);  // the page's banner: what's wrong now (null: nothing)
  function withStr(s, f) {  // f(pointer to s as a C string)
    const b = enc.encode(s), p = ex.wika_alloc(b.length + 1);
    u8().set(b, p), (u8()[p + b.length] = 0);
    try { return f(p); } finally { ex.wika_free(p); }
  }
  const str = (v) => cstr(ex.wika_str(v));
  const counterIds = new Map();
  function profileCount(name, n) {  // a JS module's per-frame counter (gpu.js's): src/profile.cpp's, when profiling
    let id = counterIds.get(name);
    if (id === undefined) counterIds.set(name, (id = withStr(name, (p) => ex.wika_profile_counter(p))));
    if (id >= 0) ex.wika_profile_add(id, BigInt(n));
    return id >= 0;  // (whether wika is profiling)
  }
  Error.stackTraceLimit = 64;

  // ---- WASI: just what the C library uses ----
  const wasi = {
    fd_write(fd, iov, n, nw) {
      const d = dv(), parts = [];
      let total = 0;
      for (let i = 0; i < n; i++) {
        const p = d.getUint32(iov + i * 8, true), l = d.getUint32(iov + i * 8 + 4, true);
        parts.push(u8().slice(p, p + l)), (total += l);
      }
      const all = new Uint8Array(total);
      for (let i = 0, o = 0; i < parts.length; o += parts[i++].length) all.set(parts[i], o);
      write(fd, all), d.setUint32(nw, total, true);
      return 0;
    },
    environ_sizes_get(n, size) { const d = dv(); d.setUint32(n, 0, true), d.setUint32(size, 0, true); return 0; },  // no environment
    environ_get() { return 0; },
    fd_fdstat_get(fd, p) {  // a character device: stdout is line buffered
      const d = dv();
      d.setUint8(p, 2), d.setUint16(p + 2, 0, true), d.setBigUint64(p + 8, 0n, true), d.setBigUint64(p + 16, 0n, true);
      return 0;
    },
    clock_time_get(id, _prec, p) {  // 3: this thread's CPU time (expect grows), where the host can say (Node), else the wall's
      const cpu = id == 3 && globalThis.process?.threadCpuUsage?.();
      const ns = cpu ? (cpu.user + cpu.system) * 1e3 : id == 0 ? Date.now() * 1e6 : (performance.timeOrigin + performance.now()) * 1e6;  // (one clock on every thread)
      return dv().setBigUint64(p, BigInt(Math.round(ns)), true), 0;
    },
    fd_close: () => 0, fd_seek: () => 70,
    proc_exit(code) {
      if (opts.thread) ex.wika_exit_request(code);  // not the main thread: the main thread ends the process
      throw new Exit(code);
    },
    sched_yield: () => 0,
    poll_oneoff(inP, outP, n, nP) {  // threads: usleep (the ticker's), one clock subscription: wait it out
      const d = dv();
      let ms = 0;
      for (let i = 0; i < n; i++) if (d.getUint8(inP + i * 48 + 8) == 0) ms = Math.max(ms, Number(d.getBigUint64(inP + i * 48 + 24, true)) / 1e6);
      Atomics.wait(sleeper, 0, 0, ms);
      for (let i = 0; i < n; i++) {
        d.setBigUint64(outP + i * 32, d.getBigUint64(inP + i * 48, true), true);
        d.setUint16(outP + i * 32 + 8, 0, true), d.setUint8(outP + i * 32 + 10, d.getUint8(inP + i * 48 + 8));
      }
      return d.setUint32(nP, n, true), 0;
    },
  };
  const sleeper = typeof SharedArrayBuffer == "function" ? new Int32Array(new SharedArrayBuffer(4)) : null;

  // ---- extern fn: JS functions. No library: a small libc, then Math, then globals; "a.b": that object's ----
  const libc = {
    strlen: (s) => enc.encode(s).length, abs: Math.abs, labs: Math.abs, atoi: (s) => parseInt(s, 10) || 0,
    atof: (s) => parseFloat(s) || 0, getenv: (n) => opts.getenv?.(n) ?? null, ldexp: (x, e) => x * 2 ** e,
    pow: Math.pow, sqrt: Math.sqrt, floor: Math.floor, ceil: Math.ceil, fabs: Math.abs, fmod: (a, b) => a % b,
    memset: (p, c, n) => (u8().fill(c, p, p + Number(n)), p),  // a ptr is an address in wika's memory (a buffer's bytes)
  };
  const externs = [], externWasm = [];  // by index; a function, or {lib, name} the main thread runs (proxied)
  const proxyMode = opts.main ? opts.proxy ?? "declared" : "none";
  // A package's modules (js jwt ./jwt.js, wasm zlib ./zlib.wasm), by lib ("js:/path"): loaded before the compile that
  // binds them (it asks: wika_info(3)), and again when their file changes; each bound function keeps its index, so a
  // reloaded module's functions replace the old ones under the code already calling them.
  const modules = new Map(), bound = new Map();  // bound: lib + "\n" + name -> extern index
  const callable = (f) => typeof f == "function" || f?.lib != null;
  const pick = (m, file, name) => (callable(m.exports?.[name]) ? m.exports[name]
    : () => { throw new Error(`${name} is not exported by ${file} any more`); });
  const isModule = (lib) => /^(js|js\+main|wasm):/.test(lib);
  const proxied = (lib) => proxyMode == "all" ? lib.startsWith("js") : proxyMode == "declared" && lib.startsWith("js+main:");
  // A call the host's main thread runs (opts.main), waiting for it here. A wika function it calls meanwhile
  // (synchronously, as Array.map does) runs here, as if called during an extern call.
  let mainExc = null;  // a wika error from such a function, which fails the call: thrown again here when it does
  // Calls to the main thread that give nothing back, or a new object (a function the module marks fresh, as std/ui's
  // create is), don't wait for it: they queue here, and go in order ahead of the next call that waits (mainCall), or
  // when this thread is about to wait or let go (flush). A fresh call's object gets an id from opts.freshBase (this
  // thread's own ids, among the main thread's), so wika has it at once.
  const queued = [];
  let freshNext = 0;
  function flush() {
    if (!queued.length) return;
    try { mainCall({ op: "flush" }); } catch (e) { write(2, `[wika] ${e.message}\n`); }
  }
  function mainCall(req) {
    const ch = opts.main;
    if (queued.length) req.before = queued.splice(0);
    chanPut(ch, CH.REQ, req), opts.main.bell();
    for (;;) {
      let s;
      while ((s = Atomics.load(ch.ctl, 0)) != CH.REPLY && s != CH.CB) Atomics.wait(ch.ctl, 0, s);
      const m = chanGet(ch);
      if (s == CH.REPLY) {
        Atomics.store(ch.ctl, 0, CH.IDLE);
        if (m.err == null) return m.value;
        const e = mainExc ?? new Error(m.err);
        throw ((mainExc = null), e);
      }
      let r;
      ex.wika_sync(1);
      try { r = { value: cstr(withStr(m.json, (p) => ex.wika_apply(m.id, p))) }, flush(); } catch (e) {
        if (e instanceof Restart || e instanceof Exit) throw e;
        r = { err: e instanceof WebAssembly.Exception && e.is(tag) ? cstr(ex.wika_error_line(e.getArg(tag, 0))) : String(e?.message ?? e) };
        if (e instanceof WebAssembly.Exception) mainExc = e;
      } finally { ex.wika_sync(-1); }
      chanPut(ch, CH.CBREPLY, r);
    }
  }
  const libObject = (lib) => { let o = globalThis; for (const k of lib.split(".")) if ((o = o?.[k]) == null) return null; return o; };
  const lookupGlobal = (lib, name) => {  // a function of this thread's globals, or null
    const o = lib ? libObject(lib) : globalThis, f = lib ? o?.[name]?.bind?.(o) : o[name];
    return typeof f == "function" ? f : null;
  };
  // An instance that makes patches (tools/wasm-reloc) runs none of the code: an extern its host lacks, or a module's
  // that it can't load, binds to a stand-in, at the index a client's host would give it (which binds it by name).
  // Not opts.split's compiler (opts.standIns false): its host is the program's.
  const standIn = () => { throw new Error("an extern called on an instance that makes patches"); };
  async function loadModule(lib) {
    const at = lib.indexOf(":"), kind = lib.slice(0, at), file = lib.slice(at + 1), stamp = opts.stamp?.(file), old = modules.get(lib);
    try {
      let exports;
      if (patching && opts.standIns !== false) exports = new Proxy({}, { get: () => standIn });
      else if (proxied(lib)) {  // the page loads it; here, a stand-in for each function it exports
        exports = {};
        const got = mainCall({ op: "load", lib, stamp });
        for (const name of got.names) exports[name] = { lib, name, fresh: got.fresh.includes(name), freshList: got.lists.includes(name) };
      } else if (kind.startsWith("js")) {
        if (!opts.importModule) throw new Error("this host cannot load JavaScript modules");
        exports = await opts.importModule(file, stamp);
        if (!patching) giveHost(exports, { memory: mem, screen, count: profileCount });  // (opts.split's compiler: the program's instance does)
      } else {
        const bytes = opts.read(file);
        if (!bytes) throw new Error("cannot read it");
        exports = (await WebAssembly.instantiate(bytes, {})).instance.exports;
      }
      const m = { exports, stamp, kind: kind.startsWith("js") ? "js" : kind };
      modules.set(lib, m);
      for (const [key, i] of bound) if (key.startsWith(lib + "\n")) externs[i] = pick(m, file, key.slice(lib.length + 1));
      if (old) opts.verbose && write(2, `[wika] reloaded ${file}\n`);
      return true;
    } catch (e) {
      write(2, `cannot load module ${file}: ${e?.message ?? e}\n`);
      modules.set(lib, old && !old.failed ? { ...old, stamp } : { failed: true, stamp });  // a broken edit keeps the old one
      return false;
    }
  }
  async function refreshModules() {  // before a compile: modules whose files changed load again
    if (!opts.stamp) return;
    for (const [lib, m] of [...modules]) if (opts.stamp(lib.slice(lib.indexOf(":") + 1)) !== m.stamp) await loadModule(lib);
  }
  // While a compile runs, each file is read once (it may ask for one more than once, and for ones that aren't there:
  // in a browser, each a request): a file edited meanwhile is the next compile's.
  let readCache = null;
  async function compileWith(f) {  // f() compiles; when it waits for modules (-2), load them and compile again
    await refreshModules();
    readCache = new Map();
    try {
      for (;;) {
        const s = f();
        if (s != -2) return s;
        let any = false;
        for (const lib of cstr(ex.wika_info(3)).split("\n").filter(Boolean)) if (!modules.has(lib)) await loadModule(lib), (any = true);
        if (!any) return 0;
      }
    } finally { readCache = null; }
  }
  // at: the index another thread's host bound it to (this thread binds it the same), else a new one
  function externLookup(lib, name, at) {
    const put = (f) => (at != null ? ((externs[at] = f), at) : externs.push(f) - 1);
    if (isModule(lib)) {
      const m = modules.get(lib);
      if (!m) return -3;  // not loaded yet: the compile reports it, and compileWith loads it
      if (m.failed) return -2;
      if (!callable(m.exports[name])) return -1;
      const key = lib + "\n" + name;
      let i = at ?? bound.get(key);
      if (i == null) i = externs.push(null) - 1;
      return bound.set(key, i), (externs[i] = m.exports[name]), (externWasm[i] = m.kind == "wasm"), i;
    }
    const builtin = !lib && (libc[name] ?? Math[name]);
    if (builtin) return put(builtin);
    // the main thread's: what proxy says goes there, and what only it has (document, alert)
    if (!patching && (proxyMode == "all" || (proxyMode == "declared" && !lookupGlobal(lib, name)))) {
      const has = mainCall({ op: "has", lib, name });
      if (has) return put({ lib, name });
    }
    const f = lookupGlobal(lib, name) ?? (patching && opts.standIns !== false && standIn);
    return f ? put(f) : lib && !libObject(lib) ? -2 : -1;
  }
  // A host function another thread's host bound (its compile ran there): bound here at the same index, by name.
  function externResolve(fn) {
    const nm = cstr(ex.wika_extern_name(fn)), at = nm.indexOf("\n");
    if (at < 0) return;
    const lib = nm.slice(0, at), name = nm.slice(at + 1);
    const bind = () => void (externLookup(lib, name, fn) < 0 && (externs[fn] = () => { throw new Error(`${name} isn't a function on this thread`); }));
    if (isModule(lib) && !modules.has(lib)) return loadModule(lib).then(bind);
    bind();
  }
  // Values of type any (and fn) cross as JSON text; what is not data crosses by reference (see jsval.cpp): wika
  // functions as JS functions that call them, JS objects that are not plain data as ids wika holds as Refs.
  // (ids from 2^31 are the page's: values its JavaScript gave wika, through opts.main)
  const refs = new Map(), refIds = new Map();  // id -> value, value -> id: one id per value while wika holds it
  let refNext = 1;  // never reused, so an id names one value
  const refOf = (v) => { let id = refIds.get(v); if (id == null) refIds.set(v, (id = refNext++)), refs.set(id, v); return id; };
  // A wika function JavaScript dropped is unpinned, but not while a call to it waits in callbacks (its wrapper may be
  // collected once the call is queued, and the page's drop may come right after its call).
  const waiting = new Map(), dropped = new Set();  // id -> queued calls to it; ids dropped meanwhile
  const unpinNow = (id) => (waiting.has(id) ? dropped.add(id) : ex.wika_unpin(id));
  const awaitCall = (id) => waiting.set(id, (waiting.get(id) ?? 0) + 1);
  const ran = (id) => {
    const n = waiting.get(id) - 1;
    if (n) return void waiting.set(id, n);
    waiting.delete(id);
    if (dropped.delete(id)) ex.wika_unpin(id);
  };
  const unpin = globalThis.FinalizationRegistry ? new FinalizationRegistry(unpinNow) : { register() {} };  // (older Workers lack it)
  function wikaFn(id) {
    const f = (...args) => callWika(id, args);
    return (f[WIKA] = id), unpin.register(f, id), f;
  }
  const { fromWika, toWika } = jsonCodec(wikaFn, refOf, (id) => refs.get(id));
  const byRef = (v) => typeof v == "symbol" || (typeof v == "function" && v[WIKA] == null)  // what toWika sends as a Ref
    || (typeof v == "object" && !Array.isArray(v) && !(MARK in v) && Object.getPrototypeOf(v) !== Object.prototype && Object.getPrototypeOf(v) !== null);
  // A wika function called from JavaScript. During an extern call (wika is waiting for it: a callback, as Array.map
  // makes) it runs right away and returns its result; otherwise it runs at the program's next safepoint, and the
  // call returns a Promise of its result.
  let ffiDepth = 0, pollLater = false;
  const callbacks = [];
  function callWika(id, args) {
    const json = toWika(args);
    if (ffiDepth) {  // synchronously: nothing it calls may suspend (externs go through ffi_now; polls wait)
      ex.wika_sync(1);
      try { return fromWika(cstr(withStr(json, (p) => ex.wika_apply(id, p)))); } finally { ex.wika_sync(-1); }
    }
    if (opts.thread) return Promise.reject(new Error("JavaScript can call a wika function later (not during an extern call) only if the program's main isolate gave it"));
    return new Promise((res, rej) => (awaitCall(id), callbacks.push({ id, json, res, rej }), poke()));
  }
  // The page calls a wika function (browser.js): JSON in and out, as it has its own JavaScript values
  const callRaw = (id, json) => new Promise((res, rej) => (awaitCall(id), callbacks.push({ id, json, res, rej, raw: true }), poke()));
  async function runCallbacks() {
    for (const c of callbacks.splice(0)) {
      try {
        c.res(await (c.raw ? applyRaw(c.id, c.json) : applyFn(c.id, () => c.json)));
      } catch (e) {
        if (e instanceof Restart || e instanceof Exit) throw e;
        report(e), c.rej(new Error(errorText(e).split("\n")[0]));
      } finally { ran(c.id); }
    }
    flush();  // what a handler did shows now
  }
  async function withStrAsync(s, f) {
    const b = enc.encode(s), p = ex.wika_alloc(b.length + 1);
    u8().set(b, p), (u8()[p + b.length] = 0);
    try { return await f(p); } finally { ex.wika_free(p); }
  }
  // An extern call. A JS function that returns a Promise suspends the wika code calling it (that fiber, or the
  // program) until it settles, as sleep() does. A JS exception becomes a wika error (try catches it).
  function rawArgs(sig, args) {  // for the page: strings and JSON text as they are (its JavaScript reads them)
    const d = dv();
    return [...sig].map((t, i) => {
      const x = d.getFloat64(args + i * 8, true);
      if (t == "a" && x < 0) return JSON.stringify({ [MARK]: "js", id: -x });  // a JavaScript value, by id (see ffi)
      return t == "s" || t == "a" || t == "f" ? cstr(x) : t == "i" ? x | 0 : t == "l" ? Math.trunc(x) : x;
    });
  }
  function ffi(fn, sigP, args, ret, failedP, now) {
    const sig = cstr(sigP);
    const done = (r) => {
      if (ret == 115 /* s */) return r == null ? -1 : ((held = enc.encode(String(r))), held.length);
      if (ret == 97 /* a */) {
        if (r == null) return -1;
        if (byRef(r)) return -2 - refOf(r);  // a JavaScript value (a DOM node): its id, without JSON either way
        return (held = enc.encode(toWika(r))), held.length;
      }
      return ret == 118 /* v */ ? 0 : Number(r);
    };
    const failed = (e) => {
      if (e instanceof WebAssembly.Exception || e instanceof Restart || e instanceof Exit) throw e;  // a wika error, from a callback
      dv().setInt32(failedP, 1, true);
      return (held = enc.encode(String(e?.message ?? e))), held.length;
    };
    if (externs[fn] === undefined) {  // bound by another thread's host: bind it here
      const p = externResolve(fn);
      if (p) return now ? failed(new Error("its module isn't loaded on this thread yet, and wika code JavaScript called synchronously can't wait for it")) : p.then(() => ffi(fn, sigP, args, ret, failedP, now));
    }
    const f = externs[fn];
    if (typeof f != "function") {  // the main thread's (proxied): it reads the arguments, and gives the result, as text
      const fresh = (f.fresh || f.freshList) && ret == 97 /* a */ && freshNext < 2 ** 30;
      // nothing to wait for: queued (the root's only: see flush). Not a call given a ptr: its memory is the call's.
      if (opts.freshBase && (ret == 118 /* v */ || fresh) && !sig.includes("p")) {
        const c = { lib: f.lib, name: f.name, sig, ret, args: rawArgs(sig, args) };
        if (fresh && f.freshList) c.ids = Array.from({ length: c.args.at(-1) }, () => opts.freshBase + freshNext++);
        else if (fresh) c.id = opts.freshBase + freshNext++;
        queued.push(c);
        if (queued.length >= 8192) flush();
        if (c.ids) return (held = enc.encode(JSON.stringify(c.ids.map((id) => ({ [MARK]: "js", id }))))), held.length;
        return fresh ? -2 - c.id : 0;
      }
      ffiDepth++;
      try {
        const r = mainCall({ op: "call", lib: f.lib, name: f.name, sig, ret, args: rawArgs(sig, args) });
        return ret == 115 /* s */ || ret == 97 /* a */ ? (r == null ? -1 : ((held = enc.encode(r)), held.length)) : ret == 118 /* v */ ? 0 : Number(r);
      } catch (e) { return failed(e); } finally { if (!--ffiDepth && pollLater) (pollLater = false), poke(); }
    }
    const d = dv(), a = [], big = externWasm[fn];
    for (let i = 0; i < sig.length; i++) {
      const x = d.getFloat64(args + i * 8, true), t = sig[i];
      a.push(t == "s" ? cstr(x) : t == "a" && x < 0 ? refs.get(-x) : t == "a" || t == "f" ? fromWika(cstr(x)) : t == "i" ? x | 0 : t == "l" ? (big ? BigInt(Math.trunc(x)) : Math.trunc(x)) : x);
    }
    let r;
    ffiDepth++;
    try { r = f(...a); } catch (e) { return failed(e); } finally { if (!--ffiDepth && pollLater) (pollLater = false), poke(); }
    if (r && typeof r.then == "function") {
      if (now) return failed(new Error("it returned a Promise, which wika code JavaScript called synchronously can't wait for"));
      return Promise.resolve(r).then(done).catch(failed);
    }
    try { return done(r); } catch (e) { return failed(e); }
  }

  // ---- fibers: each runs in its own promising call; resume and yield hand control back and forth ----
  const fibers = new Map(), fiberTraces = new Map();  // trace text by error value, until reported
  let fiberStart;
  function fiberFailed(f, e) {
    if (e instanceof Restart) return ex.wika_fiber_fail(f, 2, 0n);
    if (e instanceof WebAssembly.Exception && e.is(tag)) {
      const v = e.getArg(tag, 0);
      return fiberTraces.set(v, (fiberTraces.get(v) ?? "") + trace(e)), ex.wika_fiber_fail(f, 1, v);
    }
    withStr(describe(e), (p) => ex.wika_fiber_fail(f, 3, BigInt(p)));
  }
  const resume = (f, start) => new Promise((res) => {
    let fb = fibers.get(f);
    if (!fb) fibers.set(f, (fb = {}));
    fb.back = res;
    if (start) fiberStart(f).then(() => fb.back(), (e) => (fiberFailed(f, e), fb.back()));
    else { const c = fb.cont; fb.cont = null, c(); }
  });
  const yieldTo = (f) => new Promise((res) => { const fb = fibers.get(f); fb.cont = res, fb.back(); });

  // ---- isolates (isolate.cpp): each a wasm stack of its own, on the one thread; a switch suspends the running one
  // and, once it has suspended, resumes the next (or starts it: a promising call of wika_ctx_start) ----
  const ctxs = new Map();  // a waiting context (its shadow stack pointer) -> what resumes it
  let ctxStart, lastThrown = null, trySlot = 0;
  const tryCallSlot = () => trySlot || (trySlot = table.grow(1, new WebAssembly.Instance(opts.tryModule ?? new WebAssembly.Module(tryCallBytes(shared)), { env }).exports.try_call));
  const ctxSwitch = (save, to) => new Promise((res) => {
    ctxs.set(save, res);
    queueMicrotask(() => {
      const c = ctxs.get(to);
      if (c) return ctxs.delete(to), c();
      // An isolate catches wika's errors itself (catchWika): what escapes is the host's (exit(), a trap). The program
      // can't go on: its isolates wait on each other.
      ctxStart(to).catch(hostFailed);
    });
  });

  function hostFailed(e) {  // not wika's error (exit(), a trap): it ends the process
    if (!(e instanceof Exit)) report(e);
    if (opts.thread) return void (e instanceof Exit || ex.wika_exit_request(1));  // the main thread ends it
    if (opts.exit) return opts.exit(e instanceof Exit ? e.code : 1);
    setTimeout(() => { throw e; });
  }

  // ---- stack traces: V8 names our frames name@slot and gives the module offset; wika_where maps it to a line ----
  function trace(e) {
    const fr = e?.wikaTrace != null ? e.wikaTrace.split(/(?<=\n)/).filter(Boolean) : [];
    if (e?.wikaTrace == null) for (const l of String(e.stack ?? "").split("\n")) {
      const m = /@(\d+) \(.*:0x([0-9a-f]+)\)\s*$/.exec(l);
      const d = m && cstr(ex.wika_where(+m[1], parseInt(m[2], 16)));
      if (d) for (const x of d.split("\n")) fr.push("  at " + x + "\n");  // (inlined code: a frame each)
    }
    if (fr.length > 16) fr.splice(10, fr.length - 15, "  ... more frames\n");
    return fr.join("");
  }
  function describe(e) {
    if (e instanceof RangeError && /call stack/i.test(e.message)) return "stack overflow [stack-overflow]";  // V8's own: the code errors.cpp gives rt.cpp's
    return "internal error: " + (e?.message ?? e);
  }
  function errorText(e) {  // the message, a newline, the trace
    let msg, t = "";
    if (e instanceof WebAssembly.Exception && e.is(tag)) {
      const v = e.getArg(tag, 0);
      (msg = cstr(ex.wika_error_line(v))), (t = (fiberTraces.get(v) ?? "") + trace(e));
    } else (msg = describe(e)), opts.verbose && !(e instanceof RangeError) && (t = String(e.stack) + "\n");
    return fiberTraces.clear(), msg + "\n" + t;
  }
  const report = (e) => (write(2, "runtime error: " + errorText(e)), problem("runtime error: " + errorText(e)));

  // ---- the program's events: changed files and typed lines, handled at the next safepoint ----
  let fileChanged = false, inbox = [], replBuf = "", inMain = false, wake = null, path = "", mainChanged = false, patching = null, patched = false;
  const poke = () => { if (ex) Atomics.or(new Uint32Array(mem.buffer), pollAt >> 2, 1); wake?.(), (wake = null); };  // (threads set bits too)
  let pollAt = 0;
  async function enter(f) {  // Keep the interrupted program's stack, effects, and transactions.
    const sp = spG.value, txn = ex.wika_txn_depth(), eff = ex.wika_eff_enter();
    try {
      return await f();
    } catch (e) {
      spG.value = sp, ex.wika_txn_unwind(txn), opts.interp && ex.wika_interp_reset();
      throw e;
    } finally { ex.wika_eff_leave(eff); }
  }
  const call = (slot) => enter(() => callP(slot));
  const applyFn = (id, json) => enter(async () => fromWika(cstr(await withStrAsync(json(), (p) => applyP(id, p)))));
  const applyRaw = (id, json) => enter(async () => cstr(await withStrAsync(json, (p) => applyP(id, p))));
  // Threads (unseeded: on the pool's threads): a reload patches code that isolates the program started run too, so it
  // stops them first (as main.cpp's hotReload does). Otherwise (one thread, or seeded) the others aren't running.
  const stopping = () => shared && !!opts.threads && !opts.seed && !!ex.wika_isolates_stop;
  async function compileStopped(f) {
    const stopped = stopping() && ex.wika_isolates_stop();
    try {
      const s = await compileWith(f);
      if (stopped && s > 0) ex.wika_isolates_sync();
      return s;
    } finally { if (stopped) ex.wika_isolates_verdict(1); }
  }
  // opts.split: what the compiler printed (its [wika] lines aside), then v
  const flushCompiler = (v) => {
    const out = compilerOut.join(""), err = compilerErr.join("").replace(/^\[wika\].*\n/gm, "");
    return (compilerOut.length = compilerErr.length = 0), out && write(1, out), err && write(2, err), v;
  };
  async function applyFrom({ bytes }) {  // opts.split: a patch from the compiler, applied here: its top level's slot (0: none)
    flushCompiler();
    const full = (lastPatch = patchDecode(bytes, lastPatch)), c = withBytes(full, (b) => ex.wika_patch_apply(b, full.length));
    return (patched = true), await loadPatchModules(), c;
  }
  async function evalRepl(more) {  // compile and run replBuf, unless it is unfinished and `more` may follow
    let s, unfinished = () => cstr(ex.wika_info(2));
    if (compiler) {  // opts.split: the compiler's patch (its status: as wika_compile's), applied here
      compilerErr.length = 0;
      const r = await compiler.replPatch(replBuf), text = compilerErr.join("").replace(/^\[wika\].*\n/gm, "");
      const full = (lastPatch = patchDecode(r.bytes, lastPatch)), c = withBytes(full, (b) => ex.wika_patch_apply(b, full.length));
      patched = true, await loadPatchModules();
      if (text) write(2, text);
      (s = r.status > 0 ? c : r.status), (unfinished = () => r.error);
    } else s = await compileStopped(() => withStr(replBuf, (p) => withStr("<repl>", (n) => ex.wika_compile(n, 0, 1, p))));
    if (s == -1 && more) return;
    if (s == -1) write(2, unfinished() + "\n");
    if (s > 0) {
      try { await call(s); } catch (e) { if (e instanceof Restart || e instanceof Exit) throw e; report(e); }
      ex.wika_retire(s);
    }
    replBuf = "";
  }
  async function evalInbox() {
    for (const l of inbox.splice(0)) (replBuf += l), await evalRepl(l.length > 1);  // an empty line gives up on unfinished input
  }
  // A reload's new top level, then reload() if the program has one, as one transaction (hostPoll, with one isolate).
  // If either fails, undo() puts back the data and the code. Did it commit?
  async function reloadRun(c, undo) {
    ex.wika_txn_begin();
    try {
      await call(c);
      const r = withStr("reload", (p) => ex.wika_fn(p));
      if (r) await call(r);
    } catch (e) {
      if (e instanceof Restart || e instanceof Exit) throw e;
      return report(e), ex.wika_retire(c), await undo(), false;
    }
    return ex.wika_retire(c), ex.wika_txn_commit(), true;
  }
  const takeBytes = (p, lp) => { const b = u8().slice(p, p + new Uint32Array(mem.buffer, lp, 1)[0]); return ex.wika_free(lp), b; };
  const stateNow = () => { const lp = ex.wika_alloc(4); return takeBytes(ex.wika_state(lp), lp); };  // (tools/wasm-reloc)
  // A patch on the wire: a delta from the patch before it (which the client keeps, checks against the patch's hash of
  // it, and applies the delta to), all of it: the state, and the modules, which a reload of a file compiles again
  // (whole, and mostly as they were: the delta keeps what changed). It copies from the patch before that one too, so a
  // reload after a compile error (whose patch has no modules) copies the modules of the last that compiled.
  // dict: the bytes a delta copies from, base then the patch before it (both checked by length and hash). Each side
  // keeps the one before base as base changes (encoding and decoding apart: an instance may do both).
  const history = () => { let last = null, older = new Uint8Array(0); return (base) => (base !== last && ((older = last ?? older), (last = base)), older); };
  const encOlder = history(), decOlder = history();
  const dictOf = (base, older) => { const d = new Uint8Array(base.length + older.length); return d.set(base), d.set(older, base.length), d; };
  function patchEncode(base, full, compiled) {  // compiled: did the compile succeed (its sources go in the tag)
    const older = encOlder(base), dict = dictOf(base, older), b = full, out = [];
    const num = (n) => { for (; n >= 128; n = Math.floor(n / 128)) out.push((n & 127) | 128); out.push(n); };
    num(base.length), num(fnv32(base)), num(older.length), num(fnv32(older)), num(b.length);
    const K = 16, hash = (x, i) => { let h = 0; for (let j = 0; j < K; j++) h = (Math.imul(h, 31) + x[i + j]) | 0; return h; };
    const blocks = new Map();
    for (let i = 0; i + K <= dict.length; i += K) { const h = hash(dict, i); if (!blocks.has(h)) blocks.set(h, i); }
    let i = 0, lit = 0;
    const literal = (end) => { if (end > lit) { out.push(2), num(end - lit); for (let k = lit; k < end; k++) out.push(b[k]); } };
    while (i + K <= b.length) {
      let j = blocks.get(hash(b, i)), n = 0;
      if (j !== undefined) while (i + n < b.length && j + n < dict.length && b[i + n] == dict[j + n]) n++;
      if (n < K) { i++; continue; }
      while (i > lit && j > 0 && b[i - 1] == dict[j - 1]) i--, j--, n++;  // (the match may start before the block)
      literal(i), out.push(1), num(j), num(n), (lit = i += n);
    }
    literal(b.length), out.push(0);
    const [sources, ...files] = compiled ? cstr(ex.wika_sources_hash()).split("\n") : ["", ""];
    const tag = enc.encode(TAG + JSON.stringify({ ...ownTag(), sources, files: files.filter(Boolean) }) + "\n");
    const head = Uint8Array.from(out), wire = new Uint8Array(tag.length + head.length);
    return wire.set(tag), wire.set(head, tag.length), wire;
  }
  function patchDecode(wire, base) {
    const t = readTag(wire);
    if (!t) throw new Error("not a wika patch, or one an older wika made: make it again");
    // (the build may differ, wika-run.wasm applying wika.wasm's patches, and so may the heap's size: the abi may not; an
    // unstamped one is not checked)
    const own = ownTag(), received = { interpOpt: false, ...t.tag };
    const diff = Object.keys(own).filter((k) =>
      k != "build" && k != "heapMB" && received[k] !== own[k] && !(k == "abi" && (!received.abi || !own.abi)));
    if (diff.length) throw new Error(`this patch was made by ${tagText(t.tag)}, and this instance is ${tagText(own)} (${diff.join(", ")} differ): make it again with this wika.wasm and these options`);
    let i = t.at;
    const num = () => { let n = 0; for (let m = 1; ; m *= 128) { const c = wire[i++]; n += (c & 127) * m; if (c < 128) return n; } };
    const len = num(), h = num(), olen = num(), oh = num(), b = new Uint8Array(num());
    if (len != base.length || h != fnv32(base)) throw new Error("this patch follows another than the one this client applied last: apply every patch, in order (and start as the server did: the same wika.wasm and options)");
    const older = decOlder(base);
    if (olen != older.length || oh != fnv32(older)) throw new Error("this patch follows others than the two this client applied last: apply every patch, in order");
    const dict = dictOf(base, older);
    for (let o = 0, op; (op = wire[i++]); ) {
      if (op == 1) { const j = num(), n = num(); b.set(dict.subarray(j, j + n), o), (o += n); }
      else { const n = num(); b.set(wire.subarray(i, i + n), o), (o += n), (i += n); }
    }
    if (i != wire.length) throw new Error("a wika patch with bytes after its end: it was cut or joined to another");
    return b;
  }
  // What a patch's tag says of the instance that made it (patchTag), and of this one
  let buildId = "", abiId = "";  // (build.py stamps them: the module's hash, and that of what a patch depends on)
  const optimizeInterpreter = () => !!(opts.interp && opts.interpOpt && !opts.noTier && (opts.opt ?? true) && !shared);
  const ownTag = () => ({ build: buildId, abi: abiId, heapMB: opts.heapMB || 0, noTier: !!opts.noTier,
    interp: !!opts.interp, interpOpt: optimizeInterpreter() });
  const tagText = (t) => `wika.wasm ${t.build || "(unstamped)"}${t.abi ? ` (abi ${t.abi})` : ""} with ${t.heapMB ? "a " + t.heapMB + " MB" : "the default"} heap${t.noTier ? ", no tier 2" : ", tier 2"}${t.interp ? ", interpreting" : ""}${t.interpOpt ? ", optimizing within the interpreter" : ""}`;
  const fnv32 = (x) => { let h = 2166136261; for (const c of x) h = Math.imul(h ^ c, 16777619); return h >>> 0; };
  const withBytes = (b, f) => { const p = ex.wika_alloc(b.length); u8().set(b, p); try { return f(p); } finally { ex.wika_free(p); } };
  // A client without sources (tools/wasm-reloc): what it runs comes as patches (wika.patchArrived), each in the place
  // of a compile, in order. The server compiled it for this client: a failed compile's patch says what failed, and
  // a failed reload is undone with the patch opts.revertPatch() gets from the server.
  const patchInbox = [];  // {bytes, error, tier}: tier, a hot function's tier 2 (tierArrived), with no top level
  // Hot functions whose tier 2 code a server compiled names (opts.hot gets them; opts.split: its compiler's, in tierPoll)
  const hotQueue = [], tierAsked = new Set();
  // The last patch applied, which the server made the next one a delta from; before the first, the state this
  // instance started with (startState), which a server's started the same, so its first patch is small too.
  let lastPatch = new Uint8Array(), startState = lastPatch;
  let patchedMode = false;
  function applyNext() {  // as wika_compile: the top level's slot, 0
    const p = patchInbox.shift();
    if (!p) return 0;
    fileChanged = patchInbox.some((q) => !q.tier);  // (more came meanwhile: the next safepoint reloads them too)
    if (patchInbox.length) poke();
    const full = (lastPatch = patchDecode(p.bytes, lastPatch)), s = withBytes(full, (b) => ex.wika_patch_apply(b, full.length));
    patched = true;
    if (!s && p.error) write(2, p.error.endsWith("\n") ? p.error : p.error + "\n");
    return s;
  }
  // The modules a patch's externs come from, loaded now: a call binds its extern by name, and one JavaScript makes
  // synchronously (applySync) can't wait for a module to load.
  const externModules = () => [...new Set(Array.from({ length: ex.wika_extern_count() }, (_, i) => {
    const nm = cstr(ex.wika_extern_name(i));
    return nm.slice(0, Math.max(0, nm.indexOf("\n")));
  }).filter(isModule))];
  async function loadPatchModules() { for (const lib of externModules()) if (!modules.has(lib)) await loadModule(lib); }
  // At a safepoint, before a reload: hot functions' tier 2, as patches, in the order they came among the others
  // (opts.split: the compiler makes them now). They install code and run nothing. Not while isolates run.
  function tierPoll() {
    if (compiler) for (const [t, m] of hotQueue.splice(0)) if (!tierAsked.has(t)) tierAsked.add(t), patchInbox.push({ bytes: compiler.tierPatch(t, m).bytes, tier: true });
    if (!patchInbox[0]?.tier) return;
    if (ex.wika_isolates() > 1) return void setTimeout(poke, 50);
    while (patchInbox[0]?.tier) {
      const full = (lastPatch = patchDecode(patchInbox.shift().bytes, lastPatch));
      withBytes(full, (b) => ex.wika_patch_apply(b, full.length));
    }
  }
  async function load(reload) {
    const t0 = performance.now();
    if (compiler) {  // opts.split: the compiler's patch, as if it had come from a server
      compilerErr.length = 0;
      const { bytes, ok } = await compiler.patch(reload ? null : path), text = compilerErr.join("").replace(/^\[wika\].*\n/gm, "");
      if (ok && text) write(2, text);
      patchedMode = true, patchInbox.push({ bytes, error: ok ? "" : text.trim() || "the program doesn't compile" });
    }
    if (patchedMode) await refreshModules();  // (JavaScript modules whose files changed)
    const s = patchedMode ? applyNext() : await compileWith(() => withStr(path, (p) => ex.wika_compile(p, reload, 0, 0)));
    if (!s) return 0;
    if (patchedMode) await loadPatchModules();
    mainChanged = !!ex.wika_main_changed();
    if (!patchedMode) opts.files?.(cstr(ex.wika_info(1)).split("\n").filter(Boolean));  // (opts.split: the compiler says)
    if (reload) write(2, `[wika] ${cstr(ex.wika_info(0))} (${(performance.now() - t0).toFixed(2)} ms, ${ex.wika_live() >> 10} KB code)\n`);
    return s;
  }
  let polling = 0;  // hostPoll depth: a callback it runs reaches safepoints too
  async function hostPoll() {  // at a safepoint (not inside atomic { }): typed lines, callbacks, then a reload if a file changed
    // The page's messages, which set this poll (browser.js): read them first. Not inside a callback, where they
    // would run (to completion) before the callback had done its part: as on one thread, events come in order.
    if (!polling) while (opts.pending && Atomics.load(opts.pending, 0) > 0) await new Promise((r) => setTimeout(r));
    polling++;
    try { await evalInbox(), await runCallbacks(); } finally { polling--; }
    if (!ffiDepth) tierPoll();
    if (!fileChanged) return;
    // Isolates the program started share its code, but not its globals. On the pool's threads a reload stops them,
    // and each runs the new top level and reload() too (see stopping); otherwise it waits until they have ended.
    if (ex.wika_isolates() > 1 && !stopping()) return void setTimeout(poke, 50);
    fileChanged = false;
    const stopped = stopping() && !!ex.wika_isolates_stop();
    caught = "";
    let c;
    try { c = await load(true); } finally { var text = caught; caught = null; }
    if (!c) return void (problem(text.replace(/^\[wika\].*\n/gm, "").trim() || "the file doesn't compile"), stopped && ex.wika_isolates_verdict(1));  // compile error: keep running the old code
    if (stopped) ex.wika_isolates_sync();
    const restart = mainChanged && inMain;
    // The new top level and the reload() hook (which migrates state) run as one transaction. If either fails, the
    // reload is undone: the data they changed, then the code. The program goes on as if the file had not changed.
    // With isolates, each runs them in a transaction of its own, and all commit or all roll back.
    const depth = ex.wika_txn_depth();
    ex.wika_txn_begin();
    // (patched, with no server to revert it: a relay's pages, which apply the same patches: only the data goes back)
    const undo = patchedMode && !opts.revertPatch ? () => (ex.wika_retire(c), ex.wika_txn_unwind(depth), write(2, "[wika] reload failed: its data is as it was, and its code stays\n"),
      stopped && (ex.wika_isolates_sync(), ex.wika_isolates_verdict(0))) : patchedMode ? async () => {
      ex.wika_retire(c);
      const b = (lastPatch = patchDecode(await opts.revertPatch(), lastPatch));
      withBytes(b, (p) => ex.wika_patch_revert(p, b.length));
      if (stopped) ex.wika_isolates_sync(), ex.wika_isolates_verdict(0);  // (the isolates, stopped: undone too, and go on)
    } : () => (ex.wika_retire(c), ex.wika_reload_failed(), stopped && (ex.wika_isolates_sync(), ex.wika_isolates_verdict(0)));
    try {
      await call(c);
      const r = withStr("reload", (p) => ex.wika_fn(p));
      if (r) await call(r);
      const failed = stopped ? cstr(ex.wika_isolates_parts(c, r)) : "";
      if (failed) return write(2, `[wika] reload failed in ${failed}\n`), problem(`reload failed in ${failed}`), undo();
    } catch (e) {
      if (e instanceof Restart || e instanceof Exit) throw e;
      return report(e), undo();
    }
    ex.wika_retire(c), ex.wika_txn_commit(), problem(null);
    if (stopped) ex.wika_isolates_verdict(1);
    await retest();
    if (restart) throw new Restart();
  }
  // -w: after a reload, the tests it may have changed the outcome of, each in the program as it now is and in a
  // transaction that is rolled back, so the program goes on as if they had not run (main.cpp's retest)
  async function retest() {
    const n = ex.wika_retest_count?.() ?? 0;
    if (!n) return;
    ex.wika_retest_begin();
    for (let k = 0; k < n; k++) {
      const s = ex.wika_retest_start(k), depth = ex.wika_txn_depth();
      let err = null;
      ex.wika_txn_begin();
      try { await call(s); } catch (e) {
        if (e instanceof Restart || e instanceof Exit) throw (ex.wika_txn_unwind(depth), e);
        err = errorText(e);
      }
      ex.wika_txn_unwind(depth);
      withStr(err ?? "", (p) => ex.wika_retest_finish(k, err != null ? 1 : 0, p));
    }
    ex.wika_retest_end();
  }
  async function runCode(slot) {  // 0 ok, 1 runtime error, 2 restart requested
    try { return await call(slot), 0; } catch (e) {
      if (e instanceof Restart) return 2;
      if (e instanceof Exit) throw e;
      return report(e), 1;
    }
  }
  // The program ended (st: 0, or 1 after an uncaught error): wait for the isolates it started, stopping them if it
  // failed. A deadlock among them, or one that failed with nothing joining it: "" or the text that fails it now.
  const isolatesFinish = async (failed) => cstr(await finishP(failed ? 1 : 0));
  async function finish(st) {
    flush();
    const r = await isolatesFinish(st != 0);
    if (!r || st) return st;
    return write(2, "runtime error: " + r + "\n"), 1;
  }
  async function start(c) {  // the top level, then main() (rerun when a reload changes it)
    let st = await runCode(c);
    ex.wika_retire(c), (inMain = true);
    for (let m; !st && (m = withStr("main", (p) => ex.wika_fn(p))) && (st = await runCode(m)) == 2; st = 0)
      write(2, "[wika] main() changed: restarting it\n");
    return (inMain = false), finish(st);
  }
  // the next event; at once if one came while the last was handled (a poke then found no one waiting)
  const event = () => (flush(), callbacks.length || inbox.length || fileChanged ? Promise.resolve() : new Promise((r) => (wake = r)));
  async function waitChange() {  // typed lines still run meanwhile, so the stopped program's state can be inspected
    for (;;) {
      await event(), await evalInbox();
      if (fileChanged) return void (fileChanged = false);
    }
  }

  async function httpFetch(f, q) {  // -> {status, body, headers}, or {status: 0, error} when nothing came back
    // idleTimeout: abort when no data came for that long: the clock restarts at the response and at each body chunk
    // (fetch() shows nothing finer: not the request's bytes going out, nor a header line by itself)
    let idle = null, timer = 0, idled = false;
    const touch = () => { clearTimeout(timer); timer = setTimeout(() => ((idled = true), idle.abort()), q.idleTimeout * 1000); };
    try {
      let signal = AbortSignal.timeout((q.timeout ?? 60) * 1000);
      if (q.idleTimeout) (idle = new AbortController()), (signal = AbortSignal.any([signal, idle.signal])), touch();
      const init = { method: q.method ?? "GET", headers: q.headers ?? {}, redirect: "follow", signal };
      if (q.body != null) init.body = q.body;
      const r = await f(q.url, init), headers = {};
      let body = "";
      if (init.method != "HEAD" && idle && r.body) {
        touch();
        const rd = r.body.getReader(), dec = new TextDecoder();
        for (let c; !(c = await rd.read()).done; ) touch(), (body += dec.decode(c.value, { stream: true }));
        body += dec.decode();
      } else if (init.method != "HEAD") body = await r.text();
      r.headers.forEach((v, k) => (headers[k] = v));
      return { status: r.status, body, headers };
    } catch (e) {
      return { status: 0, error: idled ? `idle timeout: no data for ${q.idleTimeout} s (idleTimeout)` : String(e?.message ?? e) };
    } finally { clearTimeout(timer); }
  }

  const installModule = (m) => { for (const [k, f] of Object.entries(new WebAssembly.Instance(m, { env }).exports)) table.set(+k, f); };
  const tableOps = (ops, nops) => {  // table[dst] = table[src] (src -1: null)
    const o = new Int32Array(mem.buffer, ops, nops * 2).slice();
    for (let i = 0; i < o.length; i += 2) table.set(o[i], o[i + 1] < 0 ? null : table.get(o[i + 1]));
  };
  // ---- instantiate ----
  const S = (f) => new WebAssembly.Suspending(f);
  const env = {}, vmG = new WebAssembly.Global({ value: "i32", mutable: true }, 0);  // the running isolate's VM block
  const host = {
    pow: libc.pow,
    install(mod, len, ops, nops) {
      if (mod) {
        const bytes = u8().slice(mod, mod + len);
        opts.dump?.(bytes);
        installModule(opts.module ? opts.module(bytes) : new WebAssembly.Module(bytes));
      }
      tableOps(ops, nops);
    },
    install_key(k, ops, nops) {  // a patch named the module (moduleKey) without its bytes: the host has it
      const key = cstr(k), m = opts.moduleByKey?.(key);
      if (!m) throw new Error(`module ${key}: the patch has only its name, and this host has no module of that name (opts.moduleByKey)`);
      installModule(m), tableOps(ops, nops);
    },
    grow: (n, fill) => table.grow(n, table.get(fill)),
    throw(v) {
      const e = (lastThrown = new WebAssembly.Exception(tag, [v], { traceStack: true }));
      if (opts.interp) e.wikaTrace = cstr(ex.wika_interp_trace());  // interpreted frames aren't V8's: wika_where them now
      throw e;
    },
    restart() { throw new Restart(); },
    read(p) {
      const path = cstr(p);
      let b = readCache?.get(path);
      if (b === undefined) (b = opts.read(path) ?? null), readCache?.set(path, b);
      return b ? ((held = b), b.length) : -1;
    },
    take(dst) { u8().set(held, dst); },
    list(p) {  // a directory's entries, each ended by \0 (opts.list(path): names, or null)
      const names = opts.list?.(cstr(p));
      return names ? ((held = enc.encode(names.map((n) => n + "\0").join(""))), held.length) : -1;
    },
    save: (p, t) => (opts.save?.(cstr(p), t ? cstr(t) : null) ? 1 : 0),
    extern: (lib, name) => externLookup(cstr(lib), cstr(name)),
    ffi: S(ffi),
    ffi_now: (...a) => ffi(...a, true),  // inside a synchronous callback (wika_sync): a Promise can't be waited for
    ref_gone(id) { id >= 2 ** 31 ? opts.main?.post({ refGone: id }) : (refIds.delete(refs.get(id)), refs.delete(id)); },
    resume: S(resume), yield: S(yieldTo), fiber_gone: (f) => fibers.delete(f),
    vm: (p) => void (vmG.value = p),
    ctx_switch: S(ctxSwitch), ctx_gone: (c) => ctxs.delete(c),
    trycall: () => tryCallSlot(),
    cores: () => opts.cores ?? ((typeof navigator == "object" && navigator.hardwareConcurrency) || 1),
    where() {  // the innermost wika frame: the first of a trace taken here
      const t = trace(opts.interp ? { wikaTrace: cstr(ex.wika_interp_trace()) } : { stack: new Error().stack });
      return (held = enc.encode(t.split("\n")[0].replace(/^ {2}at /, ""))), held.length;
    },
    last_trace: () => ((held = enc.encode(lastThrown ? trace(lastThrown) : "")), held.length),
    sleep: S((s) => (flush(), new Promise((r) => setTimeout(r, Math.max(0, s * 1000))))),
    poll: S(() => (ffiDepth ? void (pollLater = true) : hostPoll())),  // not inside a callback: after the extern call
    hot: (t, m) => opts.hot?.(t >>> 0, m),  // a hot function a server compiled: its tier 2 is the server's to compile
    run: S(async (argsP, srcP, timeout, xP) => {  // run(): wika in a child process, if the host can (opts.run)
      const args = cstr(argsP).split("\n"), file = args.pop(), x = xP ? JSON.parse(cstr(xP)) : null;
      const r = x && !opts.run?.extras  // (programArgs, env, cwd, input: a host that starts processes)
        ? { code: 1, out: "", err: "wika: run(): programArgs, env, cwd and input need a host that starts processes (Node, or the native build)\n", timedOut: false }
        : await opts.run?.(args, file, srcP ? cstr(srcP) : null, timeout, x);
      if (!r) return -1;
      const out = enc.encode(r.out), err = enc.encode(r.err), head = enc.encode(`${r.code} ${r.timedOut ? 1 : 0} ${out.length}\n`);
      held = new Uint8Array(head.length + out.length + err.length);
      return held.set(head), held.set(out, head.length), held.set(err, head.length + out.length), held.length;
    }),
    fetch: S(async (p) => {  // fetch(), fetchAll(): the requests (checked in wasm.cpp) at once; results in order, as sys.cpp's
      const f = opts.fetch ?? globalThis.fetch;
      if (!f) return -1;
      const reqs = JSON.parse(cstr(p)).map((q) => (typeof q == "string" ? { url: q } : q));
      held = enc.encode(JSON.stringify(await Promise.all(reqs.map((q) => httpFetch(f, q)))));
      return held.length;
    }),
    window: (w, h) => (opts.window?.(w, h) ? 1 : 0),
    present: S(async (px, w, h) => {
      flush();  // what the program did on the page (a GPU frame drawn there) comes first
      if (taken) return (await opts.present(null, w, h)) ? 1 : 0;  // (its present() shows the module's frame)
      const src = new Uint8Array(mem.buffer, px, w * h * 4), rgba = new Uint8ClampedArray(w * h * 4);
      for (let i = 0; i < src.length; i += 4) (rgba[i] = src[i + 2]), (rgba[i + 1] = src[i + 1]), (rgba[i + 2] = src[i]), (rgba[i + 3] = 255);
      return (await opts.present(rgba, w, h)) ? 1 : 0;
    }),
  };
  const wasmMod = opts.wasm instanceof WebAssembly.Module ? opts.wasm : await WebAssembly.compile(opts.wasm);
  const stamp = (name) => dec.decode(WebAssembly.Module.customSections(wasmMod, name)[0] ?? new ArrayBuffer(0));
  (buildId = stamp("wika-build")), (abiId = stamp("wika-abi"));
  // wika-mt.wasm: one memory, shared by every thread's instance; a thread asks for another (wasi thread-spawn)
  const memImp = opts.thread ? null : opts.wasm instanceof WebAssembly.Module ? opts.memoryLimits : memoryImport(opts.wasm);
  if (opts.thread) mem = opts.thread.memory, (shared = true);
  else if (memImp) mem = new WebAssembly.Memory({ initial: memImp.initial, maximum: memImp.maximum, shared: memImp.shared }), (shared = memImp.shared);
  const tids = opts.thread?.tids ?? (shared ? new Int32Array(new SharedArrayBuffer(4)).fill(1) : null);
  const spawn = (arg) => {  // a new thread: its tid (> 0), or -1 if the host cannot start one
    if (!opts.threads) return -1;
    const tid = Atomics.add(tids, 0, 1);
    try { opts.threads.start({ module: wasmMod, memory: mem, tid, arg, tids }); } catch (e) { return report(e), -1; }
    return tid;
  };
  const inst = await WebAssembly.instantiate(wasmMod, { host, wasi_snapshot_preview1: wasi, wasi: { "thread-spawn": spawn }, env: { memory: mem } });
  ex = inst.exports, (mem ??= ex.memory), (table = ex.__indirect_function_table), (spG = ex.__stack_pointer);
  Object.assign(env, { memory: mem, table, sp: spG, tag, vm: vmG });
  const callP = WebAssembly.promising(ex.wika_call), applyP = WebAssembly.promising(ex.wika_apply);
  fiberStart = WebAssembly.promising(ex.wika_fiber_start), ctxStart = WebAssembly.promising(ex.wika_ctx_start);
  const finishP = WebAssembly.promising(ex.wika_isolates_finish);
  if (opts.thread) {  // one of wika-mt.wasm's threads: it runs (wasi_thread_start) until the process ends
    tryCallSlot();  // the slot the main thread's table grew for it, before anything was logged
    WebAssembly.promising(ex.wasi_thread_start)(opts.thread.tid, opts.thread.arg).catch(hostFailed);
    return null;
  }
  // try_call's slot, made now rather than when first needed: the table grows only as the compiler asks, so its slots,
  // and the code that names them, depend on what was compiled, not on what the program did (tools/wasm-reloc)
  ex.wika_set_trycall(tryCallSlot());
  ex._initialize();
  if (opts.untimed) ex.wika_untimed(1);  // a Worker's clock moves only across I/O: expect grows can't time code there
  if (opts.move) ex.wika_move(...opts.move);  // (tools/wasm-reloc: [pages, cells, externs] further in, as another build's)
  if (opts.heapMB) ex.wika_heap(opts.heapMB);  // the heap's size (default 256 MB): a Cloudflare Worker has 128 MB in all
  ex.wika_init((opts.verbose ? 1 : 0) | (opts.noTier ? 2 : 0) | (opts.interp ? 4 : 0) | (opts.opt ?? true ? 16 : 0) |
    (opts.hotTest ? 32 : 0) | (opts.osr === false ? 64 : 0) | (opts.profile === true ? 128 : 0) |
    (optimizeInterpreter() ? 256 : 0));
  pollAt = ex.wika_poll();
  if (opts.profile?.time) withStr(opts.profile.time, (p) => ex.wika_profile_time(p));  // {time: "f,g"}: those functions timed
  if (opts.std) withStr(opts.std, (p) => ex.wika_std(p));
  for (const a of opts.args ?? []) withStr(a, (p) => ex.wika_arg(p));  // args(): what follows the program's file
  if (opts.poolSize) ex.wika_threads(opts.poolSize);  // wika-mt.wasm: at most this many threads run isolates (default cores)
  if (opts.seed || (shared && !opts.threads)) ex.wika_seed(opts.seed || 1);  // (no threads: seeded, on this one)  // how a program's isolates interleave (default 1)  // where the standard library's packages are
  lastPatch = startState = stateNow();  // (wika_state is wika_patch's first part: what a patch is a delta of)

  const pinned = new Map();  // name -> id, for apply()
  let applying = Promise.resolve();  // one apply at a time: they share the main shadow stack
  let asyncCalls = 0;
  function namedFunction(name) {
    let id = pinned.get(name);
    if (id == null) {
      id = withStr(name, p => ex.wika_pin_fn(p));
      if (id < 0) throw new Error(`the program has no function ${name}()`);
      pinned.set(name, id);
    }
    return id;
  }
  function applySynchronously(name, run) {
    if (asyncCalls) throw new Error("a Wika call is already queued or suspended");
    const id = namedFunction(name), sp = spG.value, txn = ex.wika_txn_depth(), eff = ex.wika_eff_enter();
    ex.wika_sync(1);
    try { return run(id); }
    catch (e) {
      spG.value = sp, ex.wika_txn_unwind(txn), opts.interp && ex.wika_interp_reset();
      throw e instanceof Restart || e instanceof Exit ? e : new WikaError(errorText(e));
    } finally { ex.wika_sync(-1); ex.wika_eff_leave(eff); }
  }

  return {
    exports: ex,
    memory: mem,
    callRaw,  // (browser.js) the page calls a wika function: JSON text in, a Promise of JSON text
    unpin: unpinNow,  // (wika-worker.js) the page dropped a wika function it was given
    async compile(file, tests) {  // compile only (errors printed), as test() would if tests: did it compile?
      if (!tests) return (path = file), !!(await load(false));
      withStr("", (p) => ex.wika_tests_begin(1, p));
      return !!(await compileWith(() => withStr((path = file), (p) => ex.wika_compile(p, 0, 0, 0, 1))));
    },
    // Compile file, or without one reload the changed files, and run the top level if run (a reload's as hostPoll
    // does, with reload(), undone if either fails): did it compile and run? Without run, the compiler's state ends as
    // a run's would (tools/wasm-reloc).
    async step(file, run) {
      if (file) path = file;
      const c = await load(!file);
      if (!c) return false;
      if (run && !file) return reloadRun(c, () => ex.wika_reload_failed());
      const st = run ? await runCode(c) : 0;
      return ex.wika_retire(c), st == 0;
    },
    // A server for clients that have no sources (tools/wasm-reloc): compile as step(file, false) does, and return the
    // patch a client applies instead ({bytes, ok}; a failed compile changes state too, so it has a patch as well).
    async patch(file, modules = true) {  // modules false: patches name modules by key only (opts.moduleByKey)
      if (!patching) ex.wika_patch_record(modules ? 1 : 0), (patching = startState);
      if (file) path = file;
      const c = await load(!file), lp = ex.wika_alloc(4), full = takeBytes(ex.wika_patch(lp, c), lp), bytes = patchEncode(patching, full, !!c);
      if (c) ex.wika_retire(c);
      return (patching = full), { bytes, ok: !!c };
    },
    // The modules the code binds externs from ("js:/std/ui/dom.js", ...): a client loads them as it applies a patch
    externModules,
    // opts.split's compiler: compile REPL input (as evalRepl does) and make a patch of it: {bytes, status: what
    // wika_compile returned (-1: the input is unfinished, and error says why)}
    async replPatch(src) {
      if (!patching) ex.wika_patch_record(1), (patching = startState);
      const st = await compileWith(() => withStr(src, (p) => withStr("<repl>", (n) => ex.wika_compile(n, 0, 1, p))));
      const lp = ex.wika_alloc(4), full = takeBytes(ex.wika_patch(lp, st > 0 ? st : 0), lp), bytes = patchEncode(patching, full, false);
      if (st > 0) ex.wika_retire(st);
      return (patching = full), { bytes, status: st, error: st == -1 ? cstr(ex.wika_info(2)) : "" };
    },
    // opts.split's compiler: compile a test file (as test() does) and make a patch of it: {bytes, status}
    async testPatch(file, json, modules = true) {
      if (!patching) ex.wika_patch_record(modules ? 1 : 0), (patching = startState);
      withStr("", (p) => ex.wika_tests_begin(json ? 1 : 0, p));
      const st = await compileWith(() => withStr((path = file), (p) => ex.wika_compile(p, 0, 0, 0, 1)));
      const lp = ex.wika_alloc(4), full = takeBytes(ex.wika_patch(lp, st > 0 ? st : 0), lp), bytes = patchEncode(patching, full, st > 0);
      if (st > 0) ex.wika_retire(st);
      return (patching = full), { bytes, status: st };
    },
    apiCheck: (json) => withStr(path, (p) => ex.wika_api(json ? 1 : 0, p)),  // (opts.split's compiler, after testPatch)
    // The client's reload failed (after patch()): the patch that brings back the code it replaced
    revertPatch() {
      const lp = ex.wika_alloc(4), full = takeBytes(ex.wika_revert_patch(lp), lp), bytes = patchEncode(patching, full, true);
      return (patching = full), bytes;
    },
    // A server: compile a client's hot function's tier 2 (opts.hot gave it tier, the server's name for it, and which
    // arguments were numbers) into a patch that installs it: {bytes, ok: did it compile}. Every call makes one (the
    // client applies it among the others, in order: tierArrived); a tier this compiler doesn't have compiles nothing.
    tierPatch(tier, numArgs) {
      if (!patching) ex.wika_patch_record(1), (patching = startState);
      const ok = !!ex.wika_tier_up(tier, numArgs), lp = ex.wika_alloc(4), full = takeBytes(ex.wika_patch(lp, 0), lp), bytes = patchEncode(patching, full, false);
      return (patching = full), { bytes, ok };
    },
    // A client without sources: a tier patch from its server (tierPatch), installed at a safepoint, in order
    tierArrived(bytes) { patchedMode = true, patchInbox.push({ bytes, tier: true }), poke(); },
    // A client: apply a patch from patch() and run its top level if run, as step() does: did it run? If a reload
    // fails, revert() gives the server's revertPatch(), which it applies once it has put back the data. Without
    // revert (a page following a relay's patches, which every page applies alike: web/live-patch-client.mjs) only
    // the data goes back: the code stays the patch's, so the next patch, made from it, applies.
    async applyPatch(bytes, run, revert) {
      const full = (lastPatch = patchDecode(bytes, lastPatch)), c = withBytes(full, (p) => ex.wika_patch_apply(p, full.length)), reload = patched;
      patched = true;
      if (!c) return false;
      await loadPatchModules();
      const depth = ex.wika_txn_depth();
      if (run && reload) return reloadRun(c, revert ? async () => {
        const b = (lastPatch = patchDecode(await revert(), lastPatch));  // (the data isn't in the state: wika_patch_revert puts it back)
        withBytes(b, (p) => ex.wika_patch_revert(p, b.length));
      } : () => (ex.wika_txn_unwind(depth), write(2, "[wika] reload failed: its data is as it was, and its code stays\n")));
      const st = run ? await runCode(c) : 0;
      return ex.wika_retire(c), st == 0;
    },
    async start(file) {  // compile, then run the top level (not main()): 0 ok, 1 runtime error, 2 compile error
      path = file;
      const c = await load(false);
      if (!c) return 2;
      const st = await runCode(c);
      return ex.wika_retire(c), st;
    },
    checkApi: () => withStr(path, (p) => ex.wika_api(1, p)),  // after compile(file, true): report out-of-date interfaces (JSON); how many
    has: (name) => withStr(name, (p) => ex.wika_pin_fn(p)) >= 0,  // a top-level function name?
    tests: () => Array.from({ length: ex.wika_test_count() }, (_, i) => cstr(ex.wika_test_name(i))),  // after compile(file, true)
    // Call the program's top-level function name with args (JSON data): its result. Calls queue, one at a time (each
    // may wait on fetch() meanwhile). A wika error rejects with a WikaError (its text: the message and trace).
    apply(name, args) {
      const go = async () => {
        try { return await applyFn(namedFunction(name), () => toWika(args)); }
        catch (e) { throw e instanceof Restart || e instanceof Exit ? e : new WikaError(errorText(e)); }
        finally { asyncCalls--; }
      };
      asyncCalls++;
      const r = applying.then(go, go);
      return (applying = r.catch(() => {})), r;
    },
    // A library started with start() can participate in a synchronous host transaction. Its callback
    // cannot suspend or overlap an async apply(). Unwind the shadow stack if the callback throws.
    applySync(name, args) {
      return applySynchronously(name, id => fromWika(cstr(withStr(toWika(args), p => ex.wika_apply(id, p)))));
    },
    // The same host transaction for a named, fixed-arity function with numeric inputs and output.
    applySyncNumbers(name, ...args) {
      if (args.length > 7 || args.some(arg => typeof arg !== "number"))
        throw new TypeError("a numeric Wika call takes at most seven numbers");
      return applySynchronously(name, id => ex.wika_apply_numbers(id, args.length, ...args));
    },
    changed() { (fileChanged = true), poke(); },   // a watched file changed
    // A client without sources: the next patch from the server, which run() (file null) starts from, and which
    // later ones reload, at a safepoint. error: what the server's compile said, when it failed.
    patchArrived(bytes, error) { patchedMode = true, patchInbox.push({ bytes, error }), (fileChanged = true), poke(); },
    type(line) { inbox.push(line), poke(); },      // a line typed into the running program
    async run(file, watch) {  // exit status
      path = file;
      ex.wika_watch_tests?.(watch ? 1 : 0);  // -w: a save reruns the tests it may affect (retest)
      try {
        let c = await load(false);
        if (!c && opts.fallback?.()) c = await load(false);  // (a page's live sources don't compile here: its own)
        let loaded = !!c, st = loaded ? await start(c) : 1;
        for (;;) {
          while (st && watch) {  // after an error: wait for a fix, patch it in, rerun main()
            write(2, "[wika] waiting for changes...\n"), await waitChange();
            if ((c = await load(loaded))) (loaded = true), (st = await start(c));
          }
          if (!(watch && opts.serve)) return st ? 1 : 0;
          // opts.serve (a page): the program has finished, but its page stays. Events call the wika functions it gave
          // JavaScript (std/ui's handlers), and edits reload it (its top level runs again), until the page closes.
          await event(), await hostPoll();
        }
      } catch (e) { if (e instanceof Exit) return e.code; throw e; }
    },
    async test(file, json, filter) {  // wika test: the top level, then each test block; exit status
      path = file;
      const errorOf = async (slot) => {  // null, or the uncaught error's message and trace (or what its isolates did)
        let err = null;
        try { await call(slot); } catch (e) {
          if (e instanceof Restart || e instanceof Exit) throw e;
          err = errorText(e);
        }
        const r = await isolatesFinish(err != null);
        return err ?? (r ? r + "\n" : null);
      };
      try {
        // The filter is set after the compile: nothing before it may depend on the filter, so the code a test file
        // compiles to doesn't either (a Cloudflare Worker runs it as compiled ahead of time, whatever the filter).
        withStr("", (p) => ex.wika_tests_begin(json ? 1 : 0, p));
        const c = compiler ? await applyFrom(await compiler.testPatch(path, json)) : await compileWith(() => withStr(path, (p) => ex.wika_compile(p, 0, 0, 0, 1)));
        if (!c) return 2;
        if (filter) withStr(filter, (p) => ex.wika_tests_begin(json ? 1 : 0, p));
        const top = await errorOf(c);
        ex.wika_retire(c);
        // a public interface out of date fails the run too (reported last, by the status)
        const apiOf = () => (compiler ? (compilerOut.length = compilerErr.length = 0, flushCompiler(compiler.apiCheck(json))) : withStr(path, (p) => ex.wika_api(json ? 1 : 0, p)));
        const api = (st) => (apiOf() ? Math.max(st, 1) : st);
        if (top != null) return withStr(top, (p) => ex.wika_test_top_error(p)), api(1);
        for (let i = 0, n = ex.wika_test_count(); i < n; i++) {
          const s = ex.wika_test_start(i);
          if (!s) continue;
          const err = await errorOf(s);
          withStr(err ?? "", (p) => ex.wika_test_finish(i, err != null ? 1 : 0, p));
        }
        return api(ex.wika_tests_end());
      } catch (e) { if (e instanceof Exit) return e.code; throw e; }
    },
    async api(file, check) {  // wika api [--check]: write (or just report) each interface; exit status
      path = file;
      if (!(await compileWith(() => withStr(path, (p) => ex.wika_compile(p, 0, 0, 0, 0))))) return 2;
      const n = withStr(path, (p) => ex.wika_api(check ? 0 : 2, p));
      return (check && n) || n < 0 ? 1 : 0;  // n < 0: a breaking change held back until the version moves
    },
    async map(file, pub, json, only, effects, budget = 64000) {  // only: names, space-separated; budget: tokens (0: no limit)  // wika map: the packages, files and declarations the program uses; exit status
      path = file;
      ex.wika_infer_effects((effects ? 1 : 0) | (json ? 2 : 0));  // --effects: and what each function does (--json: its deep hash)
      if (!(await compileWith(() => withStr(path, (p) => ex.wika_compile(p, 0, 0, 0, 0))))) return 2;
      const n = withStr(only ?? "", (o) => withStr(path, (p) => ex.wika_map(pub ? 1 : 0, json ? 1 : 0, o, p, budget)));
      if (!n && only) write(2, `nothing matches '${only}'\n`);
      return !n && only ? 1 : 0;
    },
    explain(code) { return withStr(code ?? "", (c) => ex.wika_explain(c)); },  // wika explain [code]: an error code's rule and fix
    profileReport() { return cstr(ex.wika_profile_report()); },  // opts.profile: the counts so far, as wika --profile writes them
    async line(l) {  // REPL without a program: returns the next prompt
      (replBuf += l), await evalRepl(l.length > 1);
      return replBuf ? ". " : "> ";
    },
  };
}
