import { readFileSync, statSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const repo = fileURLToPath(new URL("..", import.meta.url));
const std = join(repo, "std");

export const wasmFile = join(repo, "build", statSync(join(repo, "build", "fut-small.wasm"), { throwIfNoEntry: false }) ? "fut-small.wasm" : "fut.wasm");
const { createFut } = await import(pathToFileURL(join(repo, "web", "fut.js")).href);

const wasm = await WebAssembly.compile(readFileSync(wasmFile));
export async function sourceCompiler(here, MAIN) {
  // Where the page sees a file (/app/..., /std/...), and where it is here.
  const ROOT = "/app", STD = "/std";
  const local = (p) => p.startsWith(ROOT + "/") ? join(here, p.slice(ROOT.length + 1)) : p.startsWith(STD + "/") ? join(std, p.slice(STD.length + 1)) : null;

  let files = {}, cache = new Map();
  const modules = new Set(), err = [];
  const fut = await createFut({
    wasm, std: STD, verbose: false,
    read(p) {
      if (cache.has(p)) return cache.get(p);
      const at = local(p);
      if (!at) return null;
      let b;
      try { b = readFileSync(at); } catch { return null; }
      if (!p.endsWith(".js")) files[p] = b.toString("utf8");
      cache.set(p, b);
      return b;
    },
    importModule: (p) => (modules.add(p), import(pathToFileURL(local(p) ?? p).href)),
    write: (fd, b) => err.push(Buffer.from(b).toString()),
  });
  // Keep the compiler and its function table warm, as the browser does.
  // The watcher only compiles. It never runs the program or its reload hook.
  const ex = fut.exports;
  const entry = new TextEncoder().encode(MAIN + "\0");
  const address = ex.fut_alloc(entry.length);
  new Uint8Array(fut.memory.buffer).set(entry, address);
  let loaded = false;
  return async () => {
    files = {};
    err.length = 0;
    cache = new Map();
    try {
      if (loaded) {
        const chunk = ex.fut_compile(address, 1, 0, 0, 0);
        if (chunk > 0) {
          ex.fut_retire(chunk);
          return { files, modules, local };
        }
        // New host imports need the JavaScript module-loading path below.
        if (chunk !== -2) throw new Error(err.join(""));
      }
      if (!(await fut.compile(MAIN, false))) throw new Error(err.join(""));
      loaded = true;
      return { files, modules, local };
    } finally { cache = new Map(); }
  };
}

// A compiler that makes patches (tools/wasm-reloc): each call compiles the sources as they are now, a reload of the
// last after the first that compiled, and returns {ok, bytes: the patch, files: the sources it read, error}. Every
// call makes a patch, a failed compile's too (it changes the compiler's state, which the next patch is a delta of):
// a client applies all of them, in order. Pages apply them with fut-run.wasm built from the same sources (the
// patch's tag names its abi), with this heap size, and tier 2 off (or on, with tier: then compile.tier(t, m) makes
// a page's hot function's tier 2 patch: fut.js tierPatch).
export async function patchCompiler(here, MAIN, { heapMB = 32, tier = false } = {}) {
  const ROOT = "/app", STD = "/std";
  const local = (p) => p.startsWith(ROOT + "/") ? join(here, p.slice(ROOT.length + 1)) : p.startsWith(STD + "/") ? join(std, p.slice(STD.length + 1)) : null;
  let files = {}, cache = new Map(), loaded = false;
  const err = [];
  const fut = await createFut({
    wasm, std: STD, verbose: false, noTier: !tier, heapMB,
    read(p) {
      if (cache.has(p)) return cache.get(p);
      const at = local(p);
      if (!at) return null;
      let b;
      try { b = readFileSync(at); } catch { return null; }
      if (!p.endsWith(".js")) files[p] = b.toString("utf8");
      cache.set(p, b);
      return b;
    },
    importModule: (p) => import(pathToFileURL(local(p) ?? p).href),
    write: (fd, b) => fd == 2 && err.push(Buffer.from(b).toString()),
  });
  const compile = async () => {
    files = {}, cache = new Map(), (err.length = 0);
    const { bytes, ok } = await fut.patch(loaded ? null : MAIN);
    loaded ||= ok;
    return { ok, bytes, files, error: err.join("").replace(/^\[fut\].*\n/gm, "") };
  };
  compile.tier = (t, m) => fut.tierPatch(t, m);  // ({bytes, ok}; not while a compile is under way)
  return compile;
}
