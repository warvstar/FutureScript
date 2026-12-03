// wika in a Cloudflare Worker. A Worker can't compile WebAssembly at run time: only the modules uploaded with it can be
// instantiated. So web/worker.mjs runs each program's compile ahead of time, under Node, and keeps every module the
// compiler emits; here createWika's module() hook hands back the uploaded module with the same bytes, in the same order.
// The compile is deterministic (same files, same steps, same heap), so it emits the same bytes; tier 2, which
// compiles while the program runs, is off. A module that doesn't match fails loudly.
//
// No bundle has sources, and nothing in one compiles: the build made patches (tools/wasm-reloc), which fresh instances
// apply, and which name their modules by key (the uploaded ones). A program that serves requests, or a library
// (worker.mjs build, --library, --durable: openWorkerProgram) has one (bundle.patch). So has each test file, and each
// program its tests start (run()), with what its compile printed, which a stand-in for the compiler replays
// (replayCompiler: createWika's opts.compiler).
//
// createWorker(bundle) -> the Worker's { fetch }. bundle (written by web/worker.mjs):
//   wasm: wika.wasm (a WebAssembly.Module)       modules: { key: WebAssembly.Module }  (moduleKey of its bytes)
//   files: { "/app/path": text }                the files the tests read as they ran at build time (readFile)
//   serve: { main } | null                      the program whose fn serve(req) answers requests
//   patch: Uint8Array                           the serve program (or library) compiled, as a patch
//   jsModules: { "/std/...js": module }         the JavaScript modules externs come from (its, and the tests')
//   patches: { key: Uint8Array }                the tests' and their programs' patches (moduleKey of the bytes)
//   tests: [{ main, names, ...compiled }]       test files: POST or GET /__wika/test runs them (see runTests)
//   children: { id: compiled }                  the programs the tests start with run() (see runChild)
// compiled: { patch: key, ok, out, err, api: { n, out, err } }: the compile's patch, did it compile, what it printed,
// and (a test file's) what checking its interfaces found and printed.
import { createWika, WikaError } from "./wika.js";

export const ROOT = "/app";  // where wika sees the bundle's files (the same path at build time)
export function moduleKey(b) {  // length and FNV-1a: install() is synchronous, so no crypto.subtle
  let h = 0x811c9dc5;
  for (let i = 0; i < b.length; i++) h = Math.imul(h ^ b[i], 0x01000193);
  return b.length + "-" + (h >>> 0).toString(16).padStart(8, "0");
}
const enc = new TextEncoder(), dec = new TextDecoder();

// The options both sides give createWika: whatever could change the heap before or during a compile must match.
// The wasm heap: a Worker has 128 MB in all. Code compiled ahead of time is compiled for one heap size, so a bundle
// records the size it was built with (worker.mjs build --heap-mb) and runs with it.
let heapMB = 32;
export const setHeapMB = (mb) => { heapMB = mb || 32; };
// untimed: a Worker's clock moves only across I/O, so `expect grows` can't time code there (its summary says so).
export function wikaOptions({ wasm, read, module, write, fetch, run, interp, tryModule }) {
  return { wasm, read, module, write, fetch, run, interp, tryModule, verbose: false, noTier: true, heapMB, untimed: true };
}

// run(): a child program, in a fresh instance. A Worker has no processes, and can't compile, so the build runs the
// tests that call run() and compiles each child they start ahead of time, by id: its args, and its file or source.
// ctx: { wasm, read(path), program(id, {path, source, test, json}): createWika's options for that child (the
// compiled program it applies), or null if it has none; interp, tryModule: for the interpreting Worker }.
const sourceKey = (s) => moduleKey(enc.encode(s));
export const childId = (args, file, source) => JSON.stringify([args, source != null ? "source " + sourceKey(source) : file]);
export async function runChild(ctx, args, file, source) {
  const id = childId(args, file, source), path = source != null ? `/tmp/wika-run-${sourceKey(source)}.wika` : file;
  const read = (p) => (source != null && p == path ? enc.encode(source) : ctx.read(p)), out = [], err = [];
  const write = (fd, b) => (fd == 2 ? err : out).push(dec.decode(b));
  let code = 1, seed = 0;
  args = args.filter((a, i) => {  // --seed n: how its isolates interleave; --threads n: (one thread here)
    if (a == "--seed" || a == "--threads") return a == "--seed" && (seed = +args[i + 1]), false;
    return !(i > 0 && (args[i - 1] == "--seed" || args[i - 1] == "--threads"));
  });
  try {
    if (args.length && args[0] != "test") throw new Error(`run() with args ${JSON.stringify(args)}: a Worker runs a program, or its tests (args: ["test", ...])`);
    const how = await ctx.program(id, { path, source, test: args[0] == "test", json: args.includes("--json") });
    if (!how) throw new Error(`run(${source != null ? "a source" : file}): not compiled ahead of time. The build runs the tests to find the programs they run(); one that changes from run to run can't be known`);
    const wika = await createWika({ ...wikaOptions({ wasm: ctx.wasm, read, write, run: (a, f, s) => runChild(ctx, a, f, s), interp: ctx.interp, tryModule: ctx.tryModule }), ...how, seed });
    const fi = args.indexOf("--filter");
    code = args[0] == "test" ? await wika.test(path, args.includes("--json"), fi > 0 ? args[fi + 1] : "") : await wika.run(path, false);
  } catch (e) { err.push(`wika: ${e?.message ?? e}\n`); }
  return { code, out: out.join(""), err: err.join(""), timedOut: false };
}
const bundleCtx = (bundle) => ({  // a bundle compiled ahead of time
  wasm: bundle.wasm, tryModule: bundle.tryModule, read: (p) => (p in bundle.files ? enc.encode(bundle.files[p]) : null),
  program: (id) => (bundle.children?.[id] ? compiledProgram(bundle, bundle.children[id]) : null),
});
// createWika's options for a program compiled ahead of time (a test file, or a program one runs): wika_init's modules
// and the patch's, the uploaded ones, and a compiler that replays its compile.
export const compiledProgram = (bundle, c) => ({
  module: uploadedModule(bundle.modules), moduleByKey: (k) => bundle.modules[k] ?? missing(k), importModule: jsModule(bundle),
  compiler: replayCompiler({ ...c, patch: bundle.patches[c.patch] ?? missing(`patch ${c.patch}`) }),
});
const jsModule = (bundle) => async (p) => {  // a JavaScript module an extern comes from: imported by worker.js
  if (!Object.hasOwn(bundle.jsModules ?? {}, p)) throw new Error(`foreign module absent from Worker bundle: ${p}`);
  return bundle.jsModules[p];
};
const uploadedModule = (modules) => (b) => modules[moduleKey(b)] ?? missing(moduleKey(b));
const missing = (k) => { throw new Error(`${/^patch /.test(k) ? k : `module ${k}`} is not in the bundle: rebuild it with web/worker.mjs (did wika.wasm or wika.js change?)`); };

// A compiler for createWika (opts.compiler) that replays one compile done at build time (c: compiled, with its patch's
// bytes): the patch, and what it printed. A program compiled ahead of time doesn't reload, and has no REPL.
export const replayCompiler = (c) => (write) => {
  const say = (o) => { if (o?.out) write(1, o.out); if (o?.err) write(2, o.err); };
  const no = (what) => () => { throw new Error(`${what}: a program compiled ahead of time doesn't compile`); };
  return {
    patch: async () => (say(c), { bytes: c.patch, ok: !!c.ok }),
    testPatch: async () => (say(c), { bytes: c.patch, status: c.ok ? 1 : 0 }),
    apiCheck: () => (say(c.api), c.api?.n ?? 0),
    replPatch: no("the REPL"), revertPatch: no("a reload"),
  };
};

function lineWriter(log) {  // write(fd, bytes) -> console, a line at a time
  const part = ["", "", ""];
  return (fd, b) => {
    const s = part[fd] + dec.decode(b), lines = s.split("\n");
    part[fd] = lines.pop();
    for (const l of lines) log(fd, l);
  };
}
const logLine = (fd, l) => (fd == 2 ? console.error(l) : console.log(l));

// Boot a library once per stateful caller, or share one instance for stateless functions. A library has no sources:
// a fresh instance applies its patch (web/worker.mjs: what its compile changed), whose modules are the uploaded ones,
// and runs its top level. Worker imports are already-compiled modules; readProgramBundle compiles the same files where
// that is allowed (Node and browsers).
export async function openWorkerProgram(bundle, log = logLine) {
  const errors = [];
  const wika = await createWika({
    ...wikaOptions({ wasm: bundle.wasm, read: () => null, module: uploadedModule(bundle.modules), tryModule: bundle.tryModule,
      write: lineWriter((fd, line) => { if (fd === 2) errors.push(line); log(fd, line); }) }),
    moduleByKey: (k) => bundle.modules[k] ?? missing(k),  // (startup's modules have bytes; the patch names its own)
    heapMB: bundle.heapMB, std: "/std", importModule: jsModule(bundle),
  });
  if (!await wika.applyPatch(bundle.patch, true)) throw new Error(`${bundle.serve.main} did not start:\n${errors.join("\n")}`);
  return wika;
}

export async function readProgramBundle(base, bytes) {
  const read = path => bytes(new URL(path, base));
  const b = JSON.parse(dec.decode(await read("bundle.json")));
  if (!b.library) throw new Error("expected a Wika library bundle");
  const compile = async path => WebAssembly.compile(await read(path));
  const [wasm, tryModule, modules, patch, jsModules] = await Promise.all([
    compile("wika.wasm"), compile("try.wasm"),
    Promise.all(b.modules.map(async key => [key, await compile(`m/${key}.wasm`)])),
    read("patch.bin"),
    Promise.all(b.jsFiles.map(async path => [path, await import(new URL(path.slice(1), base))])),
  ]);
  return { ...b, wasm, tryModule, modules: Object.fromEntries(modules), patch: new Uint8Array(patch), jsModules: Object.fromEntries(jsModules) };
}

export function createWorker(bundle) {
  setHeapMB(bundle.heapMB);
  let served = null;  // the serve program's instance, created by the first request: { wika, failed }

  async function bootServe() {  // from its patch, as a library (the build checked it defines serve)
    try { return { wika: await openWorkerProgram(bundle) }; }
    catch (e) { return { failed: e?.message ?? String(e) }; }
  }

  async function serve(request) {
    if (!bundle.serve) return new Response("this bundle has no program to serve requests (only tests: /__wika/test)\n", { status: 404 });
    served ??= bootServe();
    const s = await served;
    if (s.failed) return console.error(s.failed), new Response(s.failed + "\n", { status: 500 });
    const req = { method: request.method, url: request.url, headers: Object.fromEntries(request.headers), body: await request.text() };
    let v;
    try { v = await s.wika.apply("serve", [req]); } catch (e) {
      console.error("runtime error: " + (e instanceof WikaError ? e.text : e?.stack ?? e));
      return new Response("internal error\n", { status: 500 });
    }
    return toResponse(v);
  }

  // Each test file runs in a fresh instance, as `wika test --json` would run it; the response is its lines (each
  // file's summary gets "file"), then a summary of them all. Query (GET) or JSON body (POST): file (repeatable) or
  // files, to run some of the bundle's files (by path below /app, or name); filter, to run the tests whose names
  // contain it.
  async function runTests(request) {
    const url = new URL(request.url);
    let files = url.searchParams.getAll("file"), filter = url.searchParams.get("filter") ?? "";
    if (request.method == "POST") {
      const b = await request.json().catch(() => ({}));
      files = b.files ?? files, filter = b.filter ?? filter;
    }
    const picked = files.length ? bundle.tests.filter((t) => files.some((f) => t.main == f || t.main == ROOT + "/" + f || t.main.endsWith("/" + f))) : bundle.tests;
    if (files.length && !picked.length) return new Response(`none of the bundle's test files match ${files.join(", ")}\n`, { status: 404 });
    const t0 = Date.now(), total = { type: "summary", files: picked.length, passed: 0, failed: 0, errors: 0, pending: 0, ms: 0 };
    let body = "", status = 0;
    for (const t of picked) {
      const r = await runTestFile(bundle, t, filter);
      body += summarize(r.lines, t.main, total), (status = Math.max(status, r.status));
    }
    total.ms = Date.now() - t0, total.status = status;
    return new Response(body + JSON.stringify(total) + "\n", { headers: { "content-type": "application/x-ndjson" } });
  }

  return {
    async fetch(request, env) {
      const path = new URL(request.url).pathname;
      // A deployed test bundle with the secret WIKA_TOKEN answers only requests that carry it (each costs CPU time).
      if (bundle.tests?.length && env?.WIKA_TOKEN && !sameText(request.headers.get("authorization") ?? "", "Bearer " + env.WIKA_TOKEN))
        return new Response("unauthorized\n", { status: 401 });
      if (path == "/__wika/test" && bundle.tests?.length) return runTests(request);
      if (path == "/__wika/tests" && bundle.tests?.length)
        return Response.json(bundle.tests.map((t) => ({ file: t.main, tests: t.names })));
      return serve(request);
    },
  };
}

// One test file in a fresh instance: its `wika test --json` lines and exit status (2: did not compile).
export function runTestFile(bundle, t, filter) {
  return testIn(bundleCtx(bundle), compiledProgram(bundle, t), t.main, filter);
}
async function testIn(ctx, how, main, filter) {  // how: createWika's options for the compiled test file
  const out = [], errs = [], write = (fd, b) => (fd == 1 ? out.push(dec.decode(b)) : errs.push(dec.decode(b)));
  const t = { main };
  let status;
  try {
    const run = (a, f, s) => runChild(ctx, a, f, s);
    const wika = await createWika({ ...wikaOptions({ wasm: ctx.wasm, read: ctx.read, write, run, interp: ctx.interp, tryModule: ctx.tryModule }), ...how });
    status = await wika.test(t.main, true, filter || "");
  } catch (e) {
    out.push(JSON.stringify({ type: "error", file: t.main, message: "internal error: " + (e?.message ?? e), trace: "" }) + "\n"), (status = 1);
  }
  if (errs.length) out.push(JSON.stringify({ type: "stderr", file: t.main, text: errs.join("") }) + "\n");
  return { status, lines: out.join("").split("\n").filter(Boolean) };
}

// The interpreting Worker: one static bundle (wika.wasm and the try_call module, both uploaded) that compiles and runs
// whatever the request sends, interpreting the code it compiles (src/interp.cpp). POST /run with JSON
//   { files: { "path": text, ... }, tests: ["path", ...], filter }   -> each test file's `wika test --json` lines, then
//                                                                      a summary (as /__wika/test)
//   { files, main: "path", }                                         -> { code, out, err }: the program run
// Paths are relative (wika sees them below /app). With the secret WIKA_TOKEN set (wrangler secret put WIKA_TOKEN), every
// request must carry "authorization: Bearer <token>": the Worker runs any code it is sent.
export function createInterpWorker({ wasm, tryModule }) {
  return {
    async fetch(request, env) {
      const path = new URL(request.url).pathname;
      if (request.method == "GET" && env?.PAGES && !path.startsWith("/kv/")) return page(env.PAGES, path);  // public: pages others put there
      if (env?.WIKA_TOKEN && !sameText(request.headers.get("authorization") ?? "", "Bearer " + env.WIKA_TOKEN))
        return new Response("unauthorized\n", { status: 401 });
      if (path.startsWith("/kv/") && env?.PAGES) {  // GET or PUT /kv/<key>: a JSON document (a swarm's control and scenarios)
        const key = "kv:" + path.slice(4).replace(/[^\w.:-]/g, "");
        if (request.method == "PUT") {
          const text = await request.text();
          try { JSON.parse(text); } catch { return new Response("not JSON\n", { status: 400 }); }
          return await env.PAGES.put(key, text), new Response("ok\n");
        }
        const v = await env.PAGES.get(key);
        return new Response(v ?? "null", { headers: { "content-type": "application/json", "cache-control": "no-store" } });
      }
      if (request.method == "PUT" && path.startsWith("/pages/") && env?.PAGES) {  // PUT /pages/<name>: an HTML page
        const name = path.slice(7).replace(/[^\w.-]/g, "") || "index";
        await env.PAGES.put(name, await request.text(), { metadata: { at: Date.now() } });
        return new Response("ok\n");
      }
      if (request.method != "POST" || new URL(request.url).pathname != "/run")
        return new Response("POST /run {files: {path: text}, tests: [path...] | main: path, filter}\n", { status: 404 });
      const b = await request.json().catch(() => null);
      if (!b?.files || !(b.tests || b.main)) return new Response("expected {files, tests | main}\n", { status: 400 });
      const files = Object.fromEntries(Object.entries(b.files).map(([p, t]) => [ROOT + "/" + p.replace(/^\/+/, ""), t]));
      const ctx = { wasm, tryModule, interp: true, read: (p) => (p in files ? enc.encode(files[p]) : null), program: () => ({ module: (bytes) => { throw new Error("the interpreter compiled a module"); } }) };
      if (b.main) return Response.json(await runChild(ctx, [], ROOT + "/" + b.main, null));
      const t0 = Date.now(), total = { type: "summary", files: b.tests.length, passed: 0, failed: 0, errors: 0, pending: 0, ms: 0 };
      let body = "", status = 0;
      for (const f of b.tests) {
        const main = ROOT + "/" + f, r = await testIn(ctx, {}, main, b.filter);
        body += summarize(r.lines, main, total), (status = Math.max(status, r.status));
      }
      total.ms = Date.now() - t0, total.status = status;
      return new Response(body + JSON.stringify(total) + "\n", { headers: { "content-type": "application/x-ndjson" } });
    },
  };
}
// Pages: with a KV namespace bound as PAGES, GET /<name> serves the HTML stored under name ("/": index), which an
// authorized PUT /pages/<name> stores. A swarm publishes its dashboard this way (swarm.wika, SWARM_DASH_URL). GET and
// PUT /kv/<key> (authorized) read and write JSON documents: the dashboard writes a swarm's control there, the swarm reads it.
async function page(kv, path) {
  const name = path.slice(1).replace(/[^\w.-]/g, "") || "index", html = await kv.get(name);
  if (html == null) return new Response("no page " + name + "\n", { status: 404 });
  return new Response(html, { headers: { "content-type": "text/html; charset=utf-8", "cache-control": "no-store" } });
}
function sameText(a, b) {  // compares in time independent of where they differ
  let d = a.length ^ b.length;
  for (let i = 0; i < b.length; i++) d |= (a.charCodeAt(i) | 0) ^ b.charCodeAt(i);
  return d == 0;
}
function summarize(lines, main, total) {  // a file's lines, its summary given "file"; totals counted
  let body = "", summed = false, stderr = "";
  for (const line of lines) {
    let j;
    try { j = JSON.parse(line); } catch { j = { type: "output", text: line }; }
    if (j.type == "summary") {
      for (const k of ["passed", "failed", "errors", "pending"]) total[k] += j[k] ?? 0;
      if (j.untimed) total.untimed = true;
      (j.file = main), (summed = true);
    } else if (j.type == "compile_error" || j.type == "error") (total.errors++), (summed = true);  // the file's tests didn't run
    else if (j.type == "stderr") stderr += j.text;
    body += JSON.stringify(j) + "\n";
  }
  if (!summed) {  // it stopped before its summary (out of memory, say): the tests after that point never ran
    total.errors++;
    body += JSON.stringify({ type: "error", file: main, message: "stopped before its tests finished" + (stderr ? ": " + stderr.trim() : "") }) + "\n";
  }
  return body;
}

// serve()'s result -> a Response: a string is text; a map with status, headers or body is the response itself (a body
// that isn't a string goes as JSON); nil is 204; anything else is JSON.
export function toResponse(v) {
  const isMap = v && typeof v == "object" && !Array.isArray(v);
  if (v == null) return new Response(null, { status: 204 });
  if (typeof v == "string") return new Response(v, { headers: { "content-type": "text/plain; charset=utf-8" } });
  if (!isMap || !("status" in v || "body" in v || "headers" in v)) return Response.json(v);
  const headers = new Headers(v.headers ?? {});
  let body = v.body ?? null;
  if (body != null && typeof body != "string") {
    body = JSON.stringify(body);
    if (!headers.has("content-type")) headers.set("content-type", "application/json");
  }
  return new Response(body, { status: v.status ?? 200, headers });
}
