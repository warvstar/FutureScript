// Two-heap test: does a reload compile the same bytes whatever the running program did?
//   node tools/wasm-reloc/twoheap.mjs P0.fut P1.fut [P2.fut ...]   (DUMP=dir: write the differing modules there)
// A "client" compiles P0 and runs its top level (changing its heap, caches and collections), then reloads P1, P2, ...
// running each new top level. A "server" compiles the same sequence and runs nothing. At each step their compiled
// modules must be byte for byte the same, and so must the runtime state the compiles wrote (fut_state): then a
// server can compile for a client that has no sources.
import { readFileSync, writeFileSync } from "node:fs";
import { createFut } from "../../web/fut.js";

const steps = process.argv.slice(2).map((f) => readFileSync(f, "utf8"));
const wasm = await WebAssembly.compile(readFileSync(new URL("../../build/fut.wasm", import.meta.url)));
const enc = new TextEncoder();

function state(fut) {  // [the state's bytes, [[section, start, end]]]
  const ex = fut.exports, lp = ex.fut_alloc(4), p = ex.fut_state(lp), len = new Uint32Array(fut.memory.buffer, lp, 1)[0];
  const bytes = new Uint8Array(fut.memory.buffer, p, len).slice(), m = new Uint8Array(fut.memory.buffer);
  let q = ex.fut_state_sections(), t = "";
  while (m[q]) t += String.fromCharCode(m[q++]);
  const secs = t.trim().split("\n").map((l) => l.split(" ")).map(([n, a]) => [n, +a]);
  return ex.fut_free(lp), [bytes, secs.map(([n, a], i) => [n, a, i + 1 < secs.length ? secs[i + 1][1] : len])];
}

async function side(run) {
  const files = new Map([["/app/main.fut", steps[0]]]), mods = [[]], states = [];
  const fut = await createFut({
    wasm, noTier: true, verbose: false, heapMB: 32,
    read: (p) => (files.has(p) ? enc.encode(files.get(p)) : null),
    write: (fd, b) => fd == 2 && !run && process.stderr.write(b),
    dump: (b) => mods.at(-1).push(b),
  });
  if (!(await fut.step("/app/main.fut", run))) throw new Error("step 0 failed");
  states.push(state(fut));
  for (let i = 1; i < steps.length; i++) {
    files.set("/app/main.fut", steps[i]), mods.push([]);
    if (!(await fut.step(null, run))) throw new Error(`step ${i} failed`);
    states.push(state(fut));
  }
  return [mods, states];
}
function stateDiff([a, as], [b, bs]) {  // "" if the same, else the sections that differ
  const out = [];
  for (let i = 0; i < Math.max(as.length, bs.length); i++) {
    const [n, s, e] = as[i] ?? ["?", 0, 0], [n2, s2, e2] = bs[i] ?? ["?", 0, 0];
    if (n != n2) return out.push(`sections ${n} / ${n2}`), out.join(", ");
    let j = 0;
    while (s + j < e && s2 + j < e2 && a[s + j] == b[s2 + j]) j++;
    if (s + j < e || s2 + j < e2) out.push(`${n} (${e - s} / ${e2 - s2} bytes, first difference at ${j})`);
  }
  return out.join(", ");
}

const [client, clientState] = await side(true), [server, serverState] = await side(false);
let same = true;
for (let s = 0; s < steps.length; s++) {
  const a = client[s], b = server[s], diff = stateDiff(clientState[s], serverState[s]);
  let ok = a.length == b.length;
  for (let i = 0; ok && i < a.length; i++) ok = a[i].length == b[i].length && a[i].every((x, j) => x == b[i][j]);
  console.log(`step ${s}: ${a.length} modules, ${a.reduce((n, m) => n + m.length, 0)} bytes: ${ok ? "same" : "DIFFERENT"}; state ${clientState[s][0].length} bytes: ${diff ? "DIFFERENT: " + diff : "same"}`);
  ok &&= !diff;
  if (!ok && process.env.DUMP) a.forEach((m, i) => (writeFileSync(`${process.env.DUMP}/s${s}-client${i}.wasm`, m), b[i] && writeFileSync(`${process.env.DUMP}/s${s}-server${i}.wasm`, b[i])));
  same &&= ok;
}
console.log(same ? "SAME" : "DIFFERENT");
process.exit(same ? 0 : 1);
