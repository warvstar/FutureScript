#!/usr/bin/env node
// wika on Cloudflare Workers: build bundles that run wika programs and test files with no code generation at run time
// (see web/worker-runtime.js), and run them under Node the way a Worker would.
//
//   node web/worker.mjs build --durable Room --binding ROOMS prog.wika outdir    one object per route with fn durable(event,host)
//   node web/worker.mjs build --library dispatch [--root dir] prog.wika outdir  import openProgram() from the generated worker.js
//   node web/worker.mjs build prog.wika outdir         a Worker whose requests go to prog.wika's fn serve(req)
//   node web/worker.mjs build --tests [--shards N | --max-kb K] [--root dir] [--name w] [--heap-mb M] outdir files...
//                                                     test files, in shards: outdir/shard-<i>/ each, and
//                                                     outdir/manifest.json (which tests are in which shard);
//                                                     Workers named w-0, w-1, ... (the same for every version);
//                                                     a wasm heap of M MB (32; a Worker has 128 MB in all)
//   node web/worker.mjs build --interp [--pages kv-id] outdir   one static Worker that compiles and runs whatever it is sent,
//                                                     interpreting the code (POST /run: see createInterpWorker)
//   node web/worker.mjs send bundle|url [--root dir] (--main file | files...) [--filter text]
//                                                     send sources (every .wika, .api and wika.pkg below root) to an
//                                                     interpreting Worker: its tests, or the program's output
//   node web/worker.mjs run bundle [path] [--method M] [--body text]
//                                                     one request to a bundle, under Node, as in a Worker
//   node web/worker.mjs test outdir|bundle [--filter text] [--json]
//                                                     every shard's tests, under Node, as in Workers
// Each bundle is a directory `npx wrangler dev` (or `deploy`) runs: worker.js, wika.wasm, the modules its programs
// compile to (m/*.wasm), the programs compiled, as patches (patch.bin, or p/*.bin for test files and the programs
// they run), no sources (only the files tests read as they ran at build time: app/, each as <file>.txt),
// wrangler.toml, and bundle.json (what worker.js imports, for Node).
import { copyFileSync, existsSync, mkdirSync, readFileSync, readdirSync, rmSync, statSync, writeFileSync } from "node:fs";
import { basename, dirname, join, relative, resolve, sep } from "node:path";
import { pathToFileURL } from "node:url";
import { gzipSync } from "node:zlib";
import { createWika, tryCallBytes } from "./wika.js";
import { ROOT, compiledProgram, createInterpWorker, createWorker, wikaOptions, moduleKey, runChild, setHeapMB } from "./worker-runtime.js";

const here = dirname(new URL(import.meta.url).pathname), repo = resolve(here, "..");
const COMPAT_DATE = "2025-09-01";
const usage = readFileSync(new URL(import.meta.url), "utf8").split("\n").slice(3, 20).map((l) => l.slice(3)).join("\n") + "\n";
const die = (m, code = 2) => (process.stderr.write(m.endsWith("\n") ? m : m + "\n"), process.exit(code));

// ---- compiling ahead of time: each program in a fresh instance, as the Worker will ----
const wikaWasm = readFileSync(join(repo, "build", "wika.wasm"));
let wikaModule, HEAP_MB = 32;  // the wasm heap the bundle's code is compiled for (--heap-mb)
// The modules wika-run.wasm (what a bundle runs) installs as it starts: its own, as their code calls its C++
// functions, whose table indices are its build's. A Worker can't compile them either.
let runStartup;
const startupModules = () => (runStartup ??= (async () => {
  const modules = new Map(), module = (b) => (modules.set(moduleKey(b), b.slice()), new WebAssembly.Module(b));
  const wasm = await WebAssembly.compile(readFileSync(join(repo, "build", "wika-run.wasm")));
  await createWika({ ...wikaOptions({ wasm, read: () => null, module, write: () => {} }), std: "/std" });
  return modules;
})());
// A test file boots from a patch too (tools/wasm-reloc): a fresh instance compiles it as `wika test` does
// (wika.testPatch) and checks its interfaces, and the Worker's instance applies the patch and replays what that printed
// (worker-runtime.js, compiledProgram). Its bundle has the patch and the modules, but no sources. A file whose tests
// start programs (run()) runs them here, as the Worker will, to compile those, and to keep the files they read.
async function compileProgram(root, file) {
  wikaModule ??= await WebAssembly.compile(wikaWasm);
  const main = ROOT + "/" + relative(root, file).split(sep).join("/"), modules = new Map(), files = new Map(), patches = new Map(), sources = [];
  const local = (p) => {
    const base = p.startsWith(ROOT + "/") ? root : null;
    if (!base) return null;
    const path = resolve(base, p.slice(5));
    return path.startsWith(base + sep) ? path : null;
  };
  const read = (p) => { const path = local(p); try { return path && readFileSync(path); } catch { return null; } };
  const fileOf = (p) => {  // a path a compile reads, on disk: the program's, or std's
    if (!p.startsWith("/std/")) return local(p);
    const path = resolve(repo, "std", p.slice(5));
    return path.startsWith(join(repo, "std") + sep) ? path : null;
  };
  const source = (p) => { const path = fileOf(p); try { return path && readFileSync(path); } catch { return null; } };  // (not in the bundle)
  const data = (p) => {  // a file the program reads as it runs: in the bundle
    const b = read(p);
    if (!b) return null;
    const text = b.toString("utf8");
    if (!Buffer.from(text, "utf8").equals(b)) throw new Error(`${p}: not UTF-8 text (a Worker bundle carries only text files)`);
    return files.set(p, text), b;
  };
  for (const [k, b] of await startupModules()) modules.set(k, b);
  const prog = { main, modules, files, patches, jsFiles: new Map(), children: new Map(), source, fileOf };
  const c = await compileOne(prog, main, true, true, (p) => { const b = source(p); if (b) sources.push(b.toString("utf8")); return b; });
  if (!c.ok) throw new Error(`${relative(process.cwd(), file)} did not compile:\n${c.out}${c.err}`);
  prog.test = c, (prog.names = c.names), delete c.names;
  if (sources.some((t) => /\brun\s*\(/.test(t))) await findChildren(prog, source, data);
  return delete prog.source, delete prog.fileOf, prog;
}
// Compile one program (or a test file, test) in a fresh instance, as a patch that names its modules: compiled (see
// worker-runtime.js), with the patch's key (its bytes in prog.patches, its modules in prog.modules).
async function compileOne(prog, path, test, json, read) {
  let out = [], err = [];
  const write = (fd, b) => (fd == 2 ? err : out).push(Buffer.from(b).toString());
  const module = (b) => (prog.modules.set(moduleKey(b), b.slice()), new WebAssembly.Module(b));
  // (externs bind for real, so one the host lacks is a compile error, as when a test file compiled in the Worker)
  const wika = await createWika({ ...wikaOptions({ wasm: wikaModule, read, module, write }), std: "/std", standIns: false, importModule: jsImporter(prog) });
  const r = test ? await wika.testPatch(path, json, false) : await wika.patch(path, false), key = moduleKey(r.bytes);
  prog.patches.set(key, r.bytes);
  const c = { patch: key, ok: test ? r.status > 0 : r.ok, out: out.join(""), err: err.join("") };
  if (test && c.ok) {
    (out = []), (err = []);
    const n = wika.apiCheck(json);
    (c.api = { n, out: out.join(""), err: err.join("") }), (c.names = wika.tests());
  }
  return c;
}
// A library boots from a patch (tools/wasm-reloc): what its compile changed, which a fresh instance with the same
// wika.wasm and options applies in place of compiling. Its bundle has the patch and the modules it installs (a
// Worker can't compile them), but no sources.
async function patchProgram(root, file, library) {
  wikaModule ??= await WebAssembly.compile(wikaWasm);
  const main = ROOT + "/" + relative(root, file).split(sep).join("/"), keys = [], modules = new Map(), err = [];
  const local = (p) => {
    const base = p.startsWith(ROOT + "/") ? root : p.startsWith("/std/") ? join(repo, "std") : null, path = base && resolve(base, p.slice(5));
    return path?.startsWith(base + sep) ? path : null;
  };
  const read = (p) => { const path = local(p); try { return path && readFileSync(path); } catch { return null; } };
  const module = (b) => { const k = moduleKey(b); return keys.push(k), modules.set(k, b.slice()), new WebAssembly.Module(b); };
  for (const [k, b] of await startupModules()) modules.set(k, b);
  const wika = await createWika({ ...wikaOptions({ wasm: wikaModule, read, module, write: (fd, b) => err.push(Buffer.from(b).toString()) }), std: "/std" });
  const { bytes, ok } = await wika.patch(main, false);  // (the modules go in the bundle, by key)
  if (!ok) throw new Error(`${relative(process.cwd(), file)} did not compile:\n${err.join("")}`);
  if (!wika.has(library)) throw new Error(`${relative(process.cwd(), file)} defines no fn ${library}`);
  const jsFiles = new Map();
  for (const lib of wika.externModules()) {
    const f = lib.slice(lib.indexOf(":") + 1), source = local(f);
    if (!lib.startsWith("js") || !source) throw new Error(`${f}: a Worker bundle carries only JavaScript modules, from the program's root or std`);
    jsFiles.set(f, source);
  }
  return { main, keys, modules, files: new Map(), patches: new Map(), jsFiles, children: new Map(), patch: bytes };
}
// The JavaScript modules a program's externs come from (std/ui's dom.js, say), from the program's root or std: loaded
// here as the compile binds them, and in the bundle, for the Worker's instance (bundle.jsModules).
const jsImporter = (prog) => async (f) => {
  const file = prog.fileOf(f);
  if (!file || !existsSync(file)) throw new Error(`${f}: a Worker bundle carries only JavaScript modules from the program's root or std`);
  return prog.jsFiles.set(f, file), import(pathToFileURL(file));
};
// The programs a test file's tests start with run(): run its tests (here, under Node) from its patch, as the Worker
// will (runChild), compiling each child as it starts.
async function findChildren(prog, source, data) {
  const jsModules = {};  // (each module the compiles loaded, for the runs: as the Worker has them)
  for (const [f, file] of prog.jsFiles) jsModules[f] = await import(pathToFileURL(file));
  const compiled = {}, bundle = () => {  // (the modules so far, compiled once each)
    for (const [k, b] of prog.modules) compiled[k] ??= new WebAssembly.Module(b);
    return { modules: compiled, patches: Object.fromEntries(prog.patches), jsModules };
  };
  const ctx = {
    wasm: wikaModule, read: data,
    async program(id, { path, source: text, test, json }) {
      if (!prog.children.has(id)) {
        const read = (p) => (text != null && p == path ? Buffer.from(text) : source(p));
        prog.children.set(id, await compileOne(prog, path, test, json, read));
      }
      return compiledProgram(bundle(), prog.children.get(id));
    },
  };
  const wika = await createWika({ ...wikaOptions({ wasm: wikaModule, read: data, write: () => {}, run: (a, f, s) => runChild(ctx, a, f, s) }), ...compiledProgram(bundle(), prog.test) });
  await wika.test(prog.main, true, "");
}

// ---- writing a bundle ----
function writeBundle(dir, name, progs, serve, library) {
  rmSync(dir, { recursive: true, force: true }), mkdirSync(join(dir, "m"), { recursive: true });
  const modules = new Map(), files = new Map(), patches = new Map(), jsFiles = new Map(), children = {};
  for (const p of progs) {
    for (const [id, c] of p.children) children[id] = c;
    for (const [k, b] of p.modules) modules.set(k, b);
    for (const [f, t] of p.files) files.set(f, t);
    for (const [k, b] of p.patches) patches.set(k, b);
    for (const [f, file] of p.jsFiles) jsFiles.set(f, file);
  }
  // wika-run.wasm, as wika.wasm: the bundle applies patches and never compiles or interprets (683 KB, not 1.86 MB; its heap and arenas
  // are where wika.wasm's are, so the modules compiled here are its own: tools/wasm-reloc)
  copyFileSync(join(repo, "build", "wika-run.wasm"), join(dir, "wika.wasm"));
  copyFileSync(join(here, "wika.js"), join(dir, "wika.js")), copyFileSync(join(here, "worker-runtime.js"), join(dir, "runtime.js"));
  for (const [k, b] of modules) writeFileSync(join(dir, "m", k + ".wasm"), b);
  writeFileSync(join(dir, "try.wasm"), tryCallBytes());  // what catches an isolate's error (spawn)
  const patch = serve && progs[0].patch;
  if (patch) writeFileSync(join(dir, "patch.bin"), patch);
  if (patches.size) mkdirSync(join(dir, "p"));
  for (const [k, b] of patches) writeFileSync(join(dir, "p", k + ".bin"), b);
  for (const [f, t] of files) mkdirSync(dirname(join(dir, f)), { recursive: true }), writeFileSync(join(dir, f + ".txt"), t);
  const keys = [...modules.keys()], paths = [...files.keys()];
  const entry = (p) => ({ main: p.main, ...(p.test ? { names: p.names, ...p.test } : {}) });
  const pkeys = [...patches.keys()];
  for (const [file, source] of jsFiles) {
    const dest = join(dir, file);
    mkdirSync(dirname(dest), { recursive: true });
    copyFileSync(source, dest);
  }
  const bundle = { ...(library ? { library } : {}), jsFiles: [...jsFiles.keys()], serve: serve ? entry(progs[0]) : null, tests: serve ? [] : progs.map(entry), children, modules: keys, patches: pkeys, files: paths, heapMB: HEAP_MB };
  writeFileSync(join(dir, "bundle.json"), JSON.stringify(bundle, null, 1));
  const js = [
    "// Generated by web/worker.mjs: the wika programs of this bundle, compiled ahead of time (see runtime.js).",
    'import { createWorker, openWorkerProgram } from "./runtime.js";', 'import wasm from "./wika.wasm";', 'import tryModule from "./try.wasm";',
    ...keys.map((k, i) => `import m${i} from "./m/${k}.wasm";`),
    ...paths.map((f, i) => `import f${i} from ".${f}.txt";`),
    ...(patch ? ['import patch from "./patch.bin";'] : []),
    ...pkeys.map((k, i) => `import p${i} from "./p/${k}.bin";`),
    ...[...jsFiles.keys()].map((f, i) => `import * as j${i} from ${JSON.stringify("." + f)};`),
    `const bundle = ${JSON.stringify({ serve: bundle.serve, tests: bundle.tests, children, heapMB: HEAP_MB, library })};`,
    `bundle.jsModules = { ${[...jsFiles.keys()].map((f, i) => `${JSON.stringify(f)}: j${i}`).join(", ")} };`,
    `bundle.wasm = wasm, bundle.tryModule = tryModule;`,
    `bundle.modules = { ${keys.map((k, i) => `"${k}": m${i}`).join(", ")} };`,
    patch ? "bundle.patch = new Uint8Array(patch);" : `bundle.files = { ${paths.map((f, i) => `${JSON.stringify(f)}: f${i}`).join(", ")} };`,
    `bundle.patches = { ${pkeys.map((k, i) => `"${k}": new Uint8Array(p${i})`).join(", ")} };`,
    ...(library ? ["export const openProgram = () => openWorkerProgram(bundle);"] : ["export default createWorker(bundle);"]), "",
  ];
  writeFileSync(join(dir, "worker.js"), js.join("\n"));
  writeFileSync(join(dir, "wrangler.toml"), [
    "# wika.wasm and m/*.wasm import as compiled modules, p/*.bin (patches) as data, app/**/*.txt (files the tests read) as text: wrangler's default rules",
    `name = "${name}"`, 'main = "worker.js"', `compatibility_date = "${COMPAT_DATE}"`,
    ...(serve ? [] : ["[limits]", "cpu_ms = 300000  # a request runs whole test files: the Paid plan's most"]), "",
  ].join("\n"));
  return sizeOf(dir);
}
function sizeOf(dir) {  // bytes, and gzipped as an upload is (each file on its own, roughly as wrangler does)
  let raw = 0, gz = 0;
  const walk = (d) => {
    for (const e of readdirSync(d, { withFileTypes: true })) {
      const p = join(d, e.name);
      if (e.isDirectory()) walk(p);
      else if (e.name != "bundle.json" && e.name != "wrangler.toml") {
        const b = readFileSync(p);
        (raw += b.length), (gz += gzipSync(b, { level: 9 }).length);
      }
    }
  };
  return walk(dir), { bytes: raw, gzip: gz };
}
const workerName = (s) => ("wika-" + s.toLowerCase().replace(/[^a-z0-9-]+/g, "-")).replace(/-+/g, "-").replace(/^-|-$/g, "").slice(0, 60);

async function buildServe(file, out, root, library, durable) {
  file = resolve(file);
  root = resolve(root ?? dirname(file));
  if (!file.startsWith(root + sep)) throw new Error("the program must be inside --root");
  const p = await patchProgram(root, file, library ?? "serve"), size = writeBundle(resolve(out), workerName(basename(file, ".wika")), [p], true, library);
  console.log(`${out}: ${p.keys.length} modules, ${(size.bytes / 1024).toFixed(0)} KB (${(size.gzip / 1024).toFixed(0)} KB gzipped)`);
  if (durable) {
    copyFileSync(join(here, "durable-runtime.js"), join(out, "durable-runtime.js"));
    const { name, binding } = durable;
    writeFileSync(join(out, "entry.js"), [
      'import { openProgram } from "./worker.js";',
      'import { durableClass } from "./durable-runtime.js";',
      'import { toResponse } from "./runtime.js";',
      `export class ${name} extends durableClass(openProgram) {}`,
      'let router;',
      'export default { async fetch(request, env) {',
      '  const wika = await (router ??= openProgram());',
      '  const route = wika.applySync("route", [{ method: request.method, url: request.url, headers: Object.fromEntries(request.headers) }]);',
      `  return typeof route === "string" ? env.${binding}.getByName(route).fetch(request) : toResponse(route);`,
      '} };', '',
    ].join("\n"));
    const config = join(out, "wrangler.toml");
    const wrangler = readFileSync(config, "utf8").replace('main = "worker.js"', 'main = "entry.js"');
    writeFileSync(config, wrangler + ['[durable_objects]', `bindings = [{ name = "${binding}", class_name = "${name}" }]`,
      '[[migrations]]', 'tag = "v1"', `new_sqlite_classes = ["${name}"]`, ''].join("\n"));
  }
  if (!library || durable) console.log(`run it: cd ${out} && npx wrangler dev     (deploy: npx wrangler deploy, logged in to Cloudflare)`);
}

const commonDir = (paths) => paths.map(dirname).reduce((a, b) => { while (!(b + sep).startsWith(a + sep) && a != dirname(a)) a = dirname(a); return a; });
// The specs only the native build runs (tools/run-tests.wika's NATIVE_SPECS, by file name): a bundle runs the wasm build, where
// they fail by design (ui_native checks that DOM calls fail natively), so a glob like tests/specs/*.wika leaves them out.
const nativeSpecs = new Set(readFileSync(join(repo, "tools", "run-tests.wika"), "utf8").match(/^var NATIVE_SPECS = \[([^\]]*)\]/m)?.[1].match(/[\w.-]+\.wika/g) ?? []);
async function buildTests(files, out, { shards, maxKb, root, name }) {
  const native = files.filter((f) => nativeSpecs.has(basename(f)));
  if (native.length) console.log(`left out, native only (tools/run-tests.wika's NATIVE_SPECS): ${native.map((f) => basename(f)).join(", ")}`);
  files = files.filter((f) => !nativeSpecs.has(basename(f))).map((f) => resolve(f));
  root = resolve(root ?? commonDir(files));
  const progs = [];
  let failed = 0;
  for (const f of files) {
    try { progs.push(await compileProgram(root, f)); } catch (e) { failed++, process.stderr.write(e.message + "\n"); }
  }
  if (!progs.length) die("nothing to bundle");
  // Each program's own cost: its modules no other program shares (wika_init's are in every one), and its sources.
  const uses = new Map();
  for (const p of progs) for (const k of p.modules.keys()) uses.set(k, (uses.get(k) ?? 0) + 1);
  const shared = [...uses].filter(([, n]) => n == progs.length && progs.length > 1).map(([k]) => k);
  const cost = (p) => [...p.modules].reduce((n, [k, b]) => n + (shared.includes(k) ? 0 : b.length), 0) + [...p.files.values()].reduce((n, t) => n + t.length, 0) +
    [...p.patches.values()].reduce((n, b) => n + b.length, 0);
  let bins;
  if (shards) {  // N shards, balanced by cost (largest first, into the lightest)
    bins = Array.from({ length: Math.min(shards, progs.length) }, () => ({ progs: [], cost: 0 }));
    for (const p of [...progs].sort((a, b) => cost(b) - cost(a))) {
      const b = bins.reduce((x, y) => (y.cost < x.cost ? y : x));
      b.progs.push(p), (b.cost += cost(p));
    }
    for (const b of bins) b.progs.sort((x, y) => progs.indexOf(x) - progs.indexOf(y));
  } else {  // as few shards as fit maxKb (uncompressed, beyond what every shard carries), in the given order
    const budget = (maxKb ?? 8192) * 1024;
    bins = [{ progs: [], cost: 0 }];
    for (const p of progs) {
      let b = bins.at(-1);
      if (b.progs.length && b.cost + cost(p) > budget) bins.push((b = { progs: [], cost: 0 }));
      b.progs.push(p), (b.cost += cost(p));
    }
  }
  out = resolve(out), rmSync(out, { recursive: true, force: true }), mkdirSync(out, { recursive: true });
  const manifest = { root, built: new Date().toISOString(), shards: [] };
  for (const [i, b] of bins.entries()) {
    const dir = join(out, `shard-${i}`), size = writeBundle(dir, name ? `${name}-${i}` : workerName(`${basename(root)}-tests-${i}`), b.progs, false);
    const tests = b.progs.reduce((n, p) => n + p.names.length, 0);
    manifest.shards.push({ dir: `shard-${i}`, ...size, modules: new Set(b.progs.flatMap((p) => [...p.modules.keys()])).size, tests,
      files: b.progs.map((p) => ({ file: p.main, source: relative(root, join(root, p.main.slice(ROOT.length + 1))), tests: p.names, bytes: cost(p) })) });
    console.log(`shard-${i}: ${b.progs.length} files, ${tests} tests, ${(size.bytes / 1024).toFixed(0)} KB (${(size.gzip / 1024).toFixed(0)} KB gzipped)`);
  }
  writeFileSync(join(out, "manifest.json"), JSON.stringify(manifest, null, 1));
  console.log(`${out}/manifest.json: ${progs.length} files in ${bins.length} shard${bins.length == 1 ? "" : "s"}`);
  if (failed) die(`${failed} file${failed == 1 ? "" : "s"} did not compile (left out)`, 1);
}

function buildInterp(out, pagesKv) {  // pagesKv: a KV namespace id, bound as PAGES (GET /<name> serves pages)
  out = resolve(out), rmSync(out, { recursive: true, force: true }), mkdirSync(out, { recursive: true });
  copyFileSync(join(repo, "build", "wika.wasm"), join(out, "wika.wasm"));
  copyFileSync(join(here, "wika.js"), join(out, "wika.js")), copyFileSync(join(here, "worker-runtime.js"), join(out, "runtime.js"));
  writeFileSync(join(out, "try.wasm"), tryCallBytes());
  writeFileSync(join(out, "worker.js"), [
    "// Generated by web/worker.mjs: wika, compiling and interpreting whatever POST /run sends (see runtime.js).",
    'import { createInterpWorker } from "./runtime.js";', 'import wasm from "./wika.wasm";', 'import tryModule from "./try.wasm";',
    "export default createInterpWorker({ wasm, tryModule });", ""].join("\n"));
  writeFileSync(join(out, "bundle.json"), JSON.stringify({ interp: true }));
  writeFileSync(join(out, "wrangler.toml"), [`name = "wika-interp"`, 'main = "worker.js"', `compatibility_date = "${COMPAT_DATE}"`,
    "[limits]", "cpu_ms = 300000  # a request runs whole test files, interpreted: the Paid plan's most", "",
    ...(pagesKv ? ["[[kv_namespaces]]", 'binding = "PAGES"', `id = "${pagesKv}"`, ""] : [])].join("\n"));
  const size = sizeOf(out);
  console.log(`${out}: ${(size.bytes / 1024).toFixed(0)} KB (${(size.gzip / 1024).toFixed(0)} KB gzipped)`);
}
function collect(root) {  // the sources a program may read: .wika, .api and wika.pkg files below root, by relative path
  const files = {};
  const walk = (d) => {
    for (const e of readdirSync(d, { withFileTypes: true })) {
      const p = join(d, e.name);
      if (e.isDirectory()) walk(p);
      else if (/\.(wika|api)$|^wika\.pkg$/.test(e.name)) files[relative(root, p).split(sep).join("/")] = readFileSync(p, "utf8");
    }
  };
  return walk(root), files;
}
async function send(target, { root, main, tests, filter }) {
  root = resolve(root ?? (main ? dirname(main) : commonDir(tests.map((f) => resolve(f)))));
  const rel = (f) => relative(root, resolve(f)).split(sep).join("/");
  const body = JSON.stringify({ files: collect(root), ...(main ? { main: rel(main) } : { tests: tests.map(rel), filter }) });
  let fetchIt;
  if (/^https?:/.test(target)) fetchIt = (r) => fetch(r);
  else {
    const w = await interpWorkerOf(target);
    fetchIt = (r) => w.fetch(r);
  }
  const headers = process.env.WIKA_WORKER_TOKEN ? { authorization: "Bearer " + process.env.WIKA_WORKER_TOKEN } : {};  // the Worker's WIKA_TOKEN
  const t0 = performance.now(), r = await fetchIt(new Request(new URL("/run", /^https?:/.test(target) ? target : "http://localhost"), { method: "POST", body, headers }));
  const text = await r.text();
  process.stdout.write(text.endsWith("\n") ? text : text + "\n");
  process.stderr.write(`${r.status} in ${(performance.now() - t0).toFixed(0)} ms (${(body.length / 1024).toFixed(0)} KB sent)\n`);
  return r.status == 200 ? 0 : 1;
}
async function interpWorkerOf(dir) {
  const wasm = await WebAssembly.compile(readFileSync(join(dir, "wika.wasm"))), tryModule = new WebAssembly.Module(readFileSync(join(dir, "try.wasm")));
  return forbidCodegen(), createInterpWorker({ wasm, tryModule });
}

// ---- running a bundle under Node, as a Worker would: no code generation once the bundle's modules are loaded ----
async function loadBundle(dir) {
  const b = JSON.parse(readFileSync(join(dir, "bundle.json"), "utf8"));
  b.wasm = await WebAssembly.compile(readFileSync(join(dir, "wika.wasm")));
  b.modules = Object.fromEntries(b.modules.map((k) => [k, new WebAssembly.Module(readFileSync(join(dir, "m", k + ".wasm")))]));
  b.files = Object.fromEntries(b.files.map((f) => [f, readFileSync(join(dir, f + ".txt"), "utf8")]));
  b.patches = Object.fromEntries((b.patches ?? []).map((k) => [k, new Uint8Array(readFileSync(join(dir, "p", k + ".bin")))]));
  if (existsSync(join(dir, "patch.bin"))) b.patch = new Uint8Array(readFileSync(join(dir, "patch.bin")));
  b.jsModules = {};
  for (const f of b.jsFiles ?? []) b.jsModules[f] = await import(pathToFileURL(join(dir, f)));
  if (existsSync(join(dir, "try.wasm"))) b.tryModule = new WebAssembly.Module(readFileSync(join(dir, "try.wasm")));
  return b;
}
function forbidCodegen() {  // as workerd does: "Wasm code generation disallowed by embedder"
  const W = WebAssembly, no = () => { throw new W.CompileError("Wasm code generation disallowed by embedder"); };
  const inst = W.instantiate.bind(W);
  W.Module = new Proxy(W.Module, { construct: no });
  W.compile = async () => no();
  W.instantiate = async (m, imports) => (m instanceof W.Module ? inst(m, imports) : no());
}
async function workerOf(dir) {
  const b = await loadBundle(dir);
  return forbidCodegen(), createWorker(b);
}
async function run(dir, path = "/", method = "GET", body) {
  const w = await workerOf(dir), url = new URL(path, "http://localhost");
  const r = await w.fetch(new Request(url, { method, body: method == "GET" || method == "HEAD" ? undefined : body ?? "" }));
  console.log(r.status, r.headers.get("content-type") ?? ""), process.stdout.write(await r.text() + "\n");
  return r.status < 400 ? 0 : 1;
}
async function test(out, filter, json) {
  const dirs = existsSync(join(out, "manifest.json")) ? JSON.parse(readFileSync(join(out, "manifest.json"), "utf8")).shards.map((s) => join(out, s.dir)) : [out];
  const bundles = [];
  for (const d of dirs) bundles.push(await loadBundle(d));
  forbidCodegen();
  let status = 0, passed = 0, failedN = 0, errors = 0, pending = 0;
  const t0 = performance.now();
  for (const b of bundles) {
    const r = await createWorker(b).fetch(new Request("http://localhost/__wika/test" + (filter ? "?filter=" + encodeURIComponent(filter) : "")));
    for (const line of (await r.text()).split("\n").filter(Boolean)) {
      const j = JSON.parse(line);
      if (j.type == "summary" && j.files != null) {
        status = Math.max(status, j.status), (passed += j.passed), (failedN += j.failed), (errors += j.errors), (pending += j.pending);
        continue;
      }
      if (json) console.log(line);
      else if (j.type == "test" && j.status != "pass") console.log(`${j.status.toUpperCase().padEnd(7)} ${j.name} (${j.file}:${j.line})${j.message ? ": " + j.message : ""}`);
      else if (j.type == "compile_error" || j.type == "error") console.log(`${j.type} ${j.file ?? ""}: ${j.message}`);
      else if (j.type == "stderr" && !json) process.stderr.write(j.text);
    }
  }
  const ms = performance.now() - t0, sum = { type: "summary", shards: bundles.length, passed, failed: failedN, errors, pending, ms: +ms.toFixed(1) };
  console.log(json ? JSON.stringify(sum) : `${bundles.length} shard${bundles.length == 1 ? "" : "s"}: ${passed} passed, ${failedN} failed, ${errors} errors, ${pending} pending (${ms.toFixed(0)} ms)`);
  return status;
}

// ---- the command line ----
const [cmd, ...args] = process.argv.slice(2);
const flag = (name, hasValue) => {
  const i = args.indexOf(name);
  if (i < 0) return undefined;
  return hasValue ? args.splice(i, 2)[1] : (args.splice(i, 1), true);
};
if (cmd == "build") {
  const tests = flag("--tests"), shards = flag("--shards", true), maxKb = flag("--max-kb", true), root = flag("--root", true);
  const pages = flag("--pages", true), name = flag("--name", true), heap = flag("--heap-mb", true), library = flag("--library", true);
  const durableName = flag("--durable", true), binding = flag("--binding", true);
  if ((binding || durableName) && (!/^[A-Za-z_$][A-Za-z0-9_$]*$/.test(durableName ?? "") ||
      !/^[A-Za-z_][A-Za-z0-9_]*$/.test(binding ?? "") || tests || library)) die("give --durable ClassName --binding NAME");
  if (heap) setHeapMB((HEAP_MB = +heap));
  if (flag("--interp")) {
    if (args.length != 1) die(usage);
    buildInterp(args[0], pages);
  } else if (tests) {
    if (args.length < 2) die(usage);
    await buildTests(args.slice(1), args[0], { shards: shards && +shards, maxKb: maxKb && +maxKb, root, name }).catch((e) => die(e.message));
  } else {
    if (args.length != 2) die(usage);
    await buildServe(args[0], args[1], root, durableName ? "durable" : library, durableName && { name: durableName, binding }).catch((e) => die(e.message));
  }
} else if (cmd == "run") {
  const method = flag("--method", true), body = flag("--body", true);
  if (!args.length) die(usage);
  process.exit(await run(resolve(args[0]), args[1], method, body));
} else if (cmd == "send") {
  const root = flag("--root", true), main = flag("--main", true), filter = flag("--filter", true);
  if (!args.length || (!main && args.length < 2)) die(usage);
  process.exit(await send(args[0], { root, main, tests: args.slice(1), filter }));
} else if (cmd == "test") {
  const filter = flag("--filter", true), json = flag("--json");
  if (args.length != 1) die(usage);
  process.exit(await test(resolve(args[0]), filter, json));
} else die(usage);
