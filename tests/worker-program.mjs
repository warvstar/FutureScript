// node --test tests/worker-program.mjs after python3 build.py wasm
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import { fileURLToPath, pathToFileURL } from "node:url";

const worker = fileURLToPath(new URL("../web/worker.mjs", import.meta.url));
// As workerd: once the bundle's modules are compiled, no code generation (a library boots from its patch)
function forbidCodegen() {
  const no = () => { throw new WebAssembly.CompileError("Wasm code generation disallowed by embedder"); };
  WebAssembly.Module = new Proxy(WebAssembly.Module, { construct: no });
  WebAssembly.compile = async () => no();
}
async function sources(dir) {  // the bundle's files that are wika sources (none: it has a patch instead)
  const { readdir } = await import("node:fs/promises");
  return (await readdir(dir, { recursive: true })).filter(f => /\.(wika|txt)$/.test(f));
}

test("compiled libraries preserve per-instance state and reject reserved reference keys", async t => {
  const dir = await mkdtemp(join(tmpdir(), "wika-library-"));
  t.after(() => rm(dir, {recursive:true, force:true}));
  const main = join(dir, "counter.wika"), out = join(dir, "bundle"), room = join(dir, "room");
  await writeFile(main, `var count=0
fn dispatch(arg) {
  if arg=="next" { count+=1 return count }
  if typeOf(arg)=="string" { return parseJson(arg) }
  return arg
}
fn nonnumericResult(x) { return [x] }`);
  execFileSync(process.execPath, [worker, "build", "--library", "dispatch", "--heap-mb", "8", main, out]);
  execFileSync(process.execPath, [worker, "build", "--durable", "Room", "--binding", "ROOMS",
    fileURLToPath(new URL("../examples/worker/room.wika", import.meta.url)), room]);
  assert.deepEqual([...await sources(out), ...await sources(room)], []);
  const base = pathToFileURL(out + "/");
  const {readProgramBundle, openWorkerProgram} = await import(new URL("runtime.js",base));
  const bundle = await readProgramBundle(base, readFile), roomBundle = await readProgramBundle(pathToFileURL(room + "/"), readFile);
  forbidCodegen();
  // a durable object: its first event calls std/cloudflare's JavaScript synchronously (its module loaded with the patch)
  const store = new Map([["messages", 4]]);
  class Host { ctx = { storage: { kv: { get: k => store.get(k), put: (k, v) => store.set(k, v) } } }; }
  const r = await openWorkerProgram(roomBundle);
  assert.deepEqual(r.applySync("durable", [{ type: "fetch", headers: {} }, new Host()]), { body: { messages: 4 } });
  assert.equal(r.applySync("route", [{ url: "https://x.example/lobby?x=1" }]), "/lobby");
  const a = await openWorkerProgram(bundle), b = await openWorkerProgram(bundle);
  assert.equal(a.applySync("dispatch", ["next"]), 1);
  assert.equal(await a.apply("dispatch", ["next"]), 2);
  assert.equal(b.applySync("dispatch", ["next"]), 1);
  assert.equal(a.applySyncNumbers("dispatch", 7), 7);
  assert.equal(a.applySyncNumbers("dispatch", -0), -0);
  assert(Number.isNaN(a.applySyncNumbers("dispatch", NaN)));
  assert.throws(() => a.applySyncNumbers("dispatch"), /exact number of parameters/);
  assert.throws(() => a.applySyncNumbers("dispatch", "7"), /at most seven numbers/);
  assert.throws(() => a.applySyncNumbers("nonnumericResult", 7), /numeric result/);
  assert.equal(a.applySyncNumbers("dispatch", 8), 8);
  const data = {self:{item:[null,0,false]}};
  assert.deepEqual(a.applySync("dispatch", [data]), data);
  const tagged = {nested:{"\0":"reserved"}};
  assert.throws(() => a.applySync("dispatch", [tagged]), /reserved NUL key/);
  assert.throws(() => a.applySync("dispatch", [JSON.stringify(tagged)]), /reserved NUL key/);
  // Short-lived request objects must be collected across calls on the same 8 MB instance.
  for (let i = 0; i < 30000; i++) {
    assert.equal(a.applySync("dispatch", [{ sequence: i, payload: data }]).sequence, i);
  }
  assert.equal(a.applySync("dispatch", ["next"]), 3);
});
