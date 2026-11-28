// Two-heap test: does a reload compile the same bytes whatever the running program did?
//   node tools/wasm-reloc/twoheap.mjs P0.fut P1.fut [P2.fut ...]   (DUMP=dir: write the differing modules there)
// A "client" compiles P0 and runs its top level (changing its heap, caches and collections), then reloads P1, P2, ...
// running each new top level. A "server" compiles the same sequence and runs nothing. At each step their compiled
// modules must be byte for byte the same: then a server can compile for a client that has no sources.
import { readFileSync, writeFileSync } from "node:fs";
import { createFut } from "../../web/fut.js";

const steps = process.argv.slice(2).map((f) => readFileSync(f, "utf8"));
const wasm = await WebAssembly.compile(readFileSync(new URL("../../build/fut.wasm", import.meta.url)));
const enc = new TextEncoder();

async function side(run) {
  const files = new Map([["/app/main.fut", steps[0]]]), mods = [[]];
  const fut = await createFut({
    wasm, noTier: true, verbose: false, heapMB: 32,
    read: (p) => (files.has(p) ? enc.encode(files.get(p)) : null),
    write: (fd, b) => fd == 2 && !run && process.stderr.write(b),
    dump: (b) => mods.at(-1).push(b),
  });
  if (!(await fut.step("/app/main.fut", run))) throw new Error("step 0 failed");
  for (let i = 1; i < steps.length; i++) {
    files.set("/app/main.fut", steps[i]), mods.push([]);
    if (!(await fut.step(null, run))) throw new Error(`step ${i} failed`);
  }
  return mods;
}

const client = await side(true), server = await side(false);
let same = true;
for (let s = 0; s < steps.length; s++) {
  const a = client[s], b = server[s];
  let ok = a.length == b.length;
  for (let i = 0; ok && i < a.length; i++) ok = a[i].length == b[i].length && a[i].every((x, j) => x == b[i][j]);
  console.log(`step ${s}: ${a.length} modules, ${a.reduce((n, m) => n + m.length, 0)} bytes: ${ok ? "same" : "DIFFERENT"}`);
  if (!ok && process.env.DUMP) a.forEach((m, i) => (writeFileSync(`${process.env.DUMP}/s${s}-client${i}.wasm`, m), b[i] && writeFileSync(`${process.env.DUMP}/s${s}-server${i}.wasm`, b[i])));
  same &&= ok;
}
console.log(same ? "SAME" : "DIFFERENT");
process.exit(same ? 0 : 1);
