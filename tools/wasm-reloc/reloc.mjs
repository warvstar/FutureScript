// Reloads compiled by a server: does a client that has no sources, applying a server's patches, end up as one that
// compiled them?
//   node tools/wasm-reloc/reloc.mjs [--root dir] [--loose] P0.wika P1.wika [P2.wika ...]   (DUMP=dir: write differing modules
//   there; WIKA_INTERP=1: every instance interprets the code, as the interpreting Worker does)
// --root dir: the program is at its path below dir (P0's), so its imports are read from there (by the client and
// server; the patched clients read nothing). --loose: any program, not one made to move: it may hold no addresses or
// slots in code, so the moved and skewed clients' modules may be the client's.
// Three wika.wasm instances go through the same steps (P0, then a reload to P1, and so on):
// - a client compiles each step and runs its top level, which changes its heap, caches and collections;
// - a server only compiles, and makes a patch of each step (wika.patch);
// - a patched client has no sources: it applies the server's patches (wika.applyPatch) and runs each top level.
// At each step the server's modules and runtime state (wika_state) must be the client's, so the code doesn't depend on
// what the program did. And the patched client's must be the client's too, and so must its output.
// - a skewed client is a patched client whose function table is not the server's: it has code of its own (slots it
//   takes before each step), so it gives the patches' functions other slots (and rewrites their modules). Its output
//   must be the client's.
// - a moved client is a patched client whose heap and arenas start elsewhere (wika_move), as another build's would:
//   the patches' addresses in code are rewritten for it, and its state (which holds addresses as where they are in
//   their area) and output must be the client's.
// - a runtime client is a patched client on build/wika-run.wasm, which has no compiler: another build, with fewer C++
//   functions, whose heap and arenas are where wika.wasm's are (src/wasm.cpp, layout): its output, state and modules
//   must be the client's. (Not under WIKA_INTERP: wika-run.wasm has no interpreter either.)
// - a big-heap client is a patched client with a 48 MB heap (the others' is 32): the image hangs from the region's top,
//   so its addresses move with it, and its output and state must be the client's. A step that
// doesn't compile fails on both clients; one whose top level fails is rolled back on both (the patched client with
// the server's revert patch).
import { existsSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { join, relative, resolve } from "node:path";
import { createWika, patchTag, sourcesFresh } from "../../web/wika.js";

const argv = process.argv.slice(2), flag = (f) => (argv.includes(f) ? (argv.splice(argv.indexOf(f), 1), true) : false);
const rootAt = argv.indexOf("--root"), root = rootAt >= 0 ? resolve(argv.splice(rootAt, 2)[1]) : null, loose = flag("--loose");
const steps = argv.map((f) => readFileSync(f, "utf8"));
const main = root ? "/" + relative(root, resolve(argv[0])) : "/app/main.wika";
const readRoot = (p) => (root && existsSync(join(root, p)) && statSync(join(root, p)).isFile() ? readFileSync(join(root, p)) : null);
const wasm = await WebAssembly.compile(readFileSync(new URL("../../build/wika.wasm", import.meta.url)));
const runWasm = await WebAssembly.compile(readFileSync(new URL("../../build/wika-run.wasm", import.meta.url)));
const enc = new TextEncoder(), dec = new TextDecoder();
const readStd = (p) => { try { return readFileSync(new URL("../../std/" + p.slice(5), import.meta.url)); } catch { return null; } };

function state(wika) {  // [the state's bytes, [[section, start, end]]]
  const ex = wika.exports, lp = ex.wika_alloc(4), p = ex.wika_state(lp), len = new Uint32Array(wika.memory.buffer, lp, 1)[0];
  const bytes = new Uint8Array(wika.memory.buffer, p, len).slice(), m = new Uint8Array(wika.memory.buffer);
  let q = ex.wika_state_sections(), t = "";
  while (m[q]) t += String.fromCharCode(m[q++]);
  const secs = t.trim().split("\n").map((l) => l.split(" ")).map(([n, a]) => [n, +a]);
  return ex.wika_free(lp), [bytes, secs.map(([n, a], i) => [n, a, i + 1 < secs.length ? secs[i + 1][1] : len])];
}

// kind: "client", "server" (given the client's steps), "patched" or "skewed" (given the server's). Each step's {ok, mods,
// state, out, err}, and the server's patch (and revert, where the client's reload failed).
async function side(kind, other) {
  const files = new Map(), result = [];
  let cur = { mods: [], out: "", err: "" };  // (startup's)
  const wika = await createWika({
    wasm: kind == "runtime" ? runWasm : wasm, noTier: true, verbose: false, heapMB: kind == "heap" ? 48 : 32, std: "/std", interp: !!process.env.WIKA_INTERP,  // (WIKA_INTERP=1: interpreting twins)
    move: kind == "moved" ? [3, 1000, 5] : undefined,
    importModule: (f) => import(new URL("../../std/" + f.slice(5), import.meta.url)),  // (std's JS modules)
    read: (p) => (kind == "patched" || kind == "skewed" || kind == "moved" || kind == "runtime" || kind == "heap" ? null : files.has(p) ? enc.encode(files.get(p)) : p.startsWith("/std/") ? readStd(p) : readRoot(p)),
    write: (fd, b) => (fd == 1 ? (cur.out += dec.decode(b)) : (cur.err += dec.decode(b))),
    dump: (b) => cur.mods.push(b),
  });
  for (let i = 0; i < steps.length; i++) {
    files.set(main, steps[i]), result.push((cur = { mods: [], out: "", err: "" }));
    const file = i == 0 ? main : null;
    if (kind == "client") cur.ok = await wika.step(file, true);
    else if (kind == "server") {
      ({ bytes: cur.patch, ok: cur.ok } = await wika.patch(file));
      if (cur.ok && !other[i].ok && i) cur.revert = wika.revertPatch();  // a reload that compiled, and failed when the client ran it (a first run that fails isn't undone)
    } else {
      if (kind == "skewed") wika.exports.wika_slots_take(i ? 3 : 70);
      try { cur.ok = await wika.applyPatch(other[i].patch, true, () => other[i].revert ?? Promise.reject(new Error("no revert patch: the client's reload didn't fail"))); }
      catch (e) { cur.ok = false, (cur.err += `${e.message}\n`), (cur.state = state(wika)); break; }
    }
    cur.state = state(wika);
  }
  return result;
}
function stateDiff([a, as], [b, bs], skip) {  // "" if the same, else the sections that differ (but skip)
  const out = [];
  for (let i = 0; i < Math.max(as.length, bs.length); i++) {
    const [n, s, e] = as[i] ?? ["?", 0, 0], [n2, s2, e2] = bs[i] ?? ["?", 0, 0];
    if (n != n2) return out.push(`sections ${n} / ${n2}`), out.join(", ");
    if (n == skip) continue;
    let j = 0;
    while (s + j < e && s2 + j < e2 && a[s + j] == b[s2 + j]) j++;
    if (s + j < e || s2 + j < e2) out.push(`${n} (${e - s} / ${e2 - s2} bytes, first difference at ${j})`);
  }
  return out.join(", ");
}
// Each patch's tag: the files it was compiled from, which are fresh at its step and not at the next one that changes
// them; and an instance started otherwise (another heap) refuses the first patch, by name.
function tagProblems(s) {
  const t = patchTag(server[s].patch), at = (i) => (p) => (p == main ? enc.encode(steps[i]) : p.startsWith("/std/") ? readStd(p) : readRoot(p));
  if (!t || t.build === undefined) return ["the patch has no tag"];
  if (!server[s].ok) return t.sources ? ["a failed compile's patch names sources"] : [];
  const out = sourcesFresh(t, at(s)) ? [] : [`its tag's sources (${t.files.join(", ")}) aren't the step's`];
  if (s + 1 < steps.length && steps[s + 1] != steps[s] && sourcesFresh(t, at(s + 1))) out.push("its tag's sources are the next step's too");
  return out;
}
const sameMods = (a, b) => a.length == b.length && a.every((m, i) => m.length == b[i].length && m.every((x, j) => x == b[i][j]));

// An extern only the clients' host has (the server binds a stand-in, and the patched client binds it by name)
const clientTriple = (x) => x * 3;
globalThis.clientTriple = clientTriple;
const client = await side("client");
delete globalThis.clientTriple;
const server = await side("server", client);
globalThis.clientTriple = clientTriple;
const patched = await side("patched", server), skewed = await side("skewed", server), moved = await side("moved", server), runtime = process.env.WIKA_INTERP ? [] : await side("runtime", server), heap = await side("heap", server);
let same = true;
for (let s = 0; s < steps.length; s++) {
  const c = client[s], problems = [];
  const none = { ok: false, mods: [], out: "", err: "", state: [new Uint8Array(), []] };
  for (const [name, o] of [["server", server[s]], ["patched", patched[s] ?? none], ["moved", moved[s] ?? none], ...(process.env.WIKA_INTERP ? [] : [["runtime", runtime[s] ?? none]]), ["heap", heap[s] ?? none]]) {
    if (name == "moved" || name == "runtime" || name == "heap") {  // (its modules hold its own addresses)
      if (o.ok != c.ok || o.out != c.out) problems.push(`the ${name} client ${o.ok ? "ran" : "failed"} and printed ${JSON.stringify(o.out.slice(0, 200))}${o.err ? ` (stderr ${JSON.stringify(o.err.slice(0, 300))})` : ""}`);
      // (the moved client's are rewritten; wika-run.wasm puts its areas where wika.wasm does, so its are wika.wasm's,
      // byte for byte, which a Cloudflare Worker, which can't compile a rewritten module, relies on)
      if (!process.env.WIKA_INTERP && !loose && o.ok && name == "moved" && s == 0 && sameMods(o.mods, c.mods)) problems.push("the moved client's modules are the client's: nothing moved");
      if (!process.env.WIKA_INTERP && o.ok && name == "runtime" && !sameMods(o.mods, c.mods)) problems.push("the runtime client's modules aren't the client's: wika-run.wasm's areas aren't where wika.wasm's are");
      const d = stateDiff(o.state, c.state, "slots");
      if (d) problems.push(`${name}'s state differs: ${d}`);
      continue;
    }
    if (name == "patched" && o.ok != c.ok) problems.push(`${name} ${o.ok ? "ran" : "failed"}, the client ${c.ok ? "ran" : "failed"}`);
    if (!sameMods(o.mods, c.mods)) problems.push(`${name}'s modules differ`);
    const d = stateDiff(o.state, c.state, name == "patched" && "slots");  // (its function table is its own)
    if (d) problems.push(`${name}'s state differs: ${d}`);
  }
  const k = skewed[s] ?? { ok: false, out: "", mods: [] };
  if (k.ok != c.ok || k.out != c.out) problems.push(`the skewed client ${k.ok ? "ran" : "failed"} and printed ${JSON.stringify(k.out.slice(0, 200))}${k.err ? ` (stderr ${JSON.stringify(k.err.slice(0, 300))})` : ""}`);
  const frames = (e) => (e ?? "").match(/^ *at .*\)$/gm)?.join("\n") ?? "";  // stack traces: its slots' line tables
  if (frames(k.err) != frames(c.err)) problems.push(`the skewed client's stack trace: ${JSON.stringify(frames(k.err))}, the client's ${JSON.stringify(frames(c.err))}`);
  if (s == 0 && !process.env.WIKA_INTERP && !loose && sameMods(k.mods, c.mods)) problems.push("the skewed client's modules are the client's: its slots are the server's");
  problems.push(...tagProblems(s));
  if (patched[s] && patched[s].out != c.out) problems.push(`the patched client printed ${JSON.stringify(patched[s].out.slice(0, 200))}, the client ${JSON.stringify(c.out.slice(0, 200))}`);
  const bytes = c.mods.reduce((n, m) => n + m.length, 0);
  console.log(`step ${s}: ${c.ok ? "ran" : "failed"}, ${c.mods.length} modules (${bytes} bytes), state ${c.state[0].length} bytes, patch ${server[s].patch.length} bytes${server[s].revert ? `, revert ${server[s].revert.length}` : ""}: ${problems.length ? "DIFFERENT" : "same"}`);
  for (const p of problems) console.log("  " + p);
  if (problems.length) for (const [n, o] of [["client", c], ["patched", patched[s] ?? patched.at(-1)]]) if (o.err.replace(/^\[wika\].*\n/gm, "")) console.log(`  ${n} stderr: ${o.err.trim().slice(0, 600)}`);
  if (problems.length && process.env.DUMP) c.mods.forEach((m, i) => (writeFileSync(`${process.env.DUMP}/s${s}-client${i}.wasm`, m), server[s].mods[i] && writeFileSync(`${process.env.DUMP}/s${s}-server${i}.wasm`, server[s].mods[i])));
  same &&= !problems.length;
}
{
  const other = await createWika({ wasm, noTier: false, verbose: false, heapMB: 32, interp: !!process.env.WIKA_INTERP, read: () => null, write: () => {} });
  const why = await other.applyPatch(server[0].patch, false).then(() => "it applied", (e) => e.message);
  if (!/noTier differ/.test(why)) console.log(`an instance with tier 2 on: ${why}`), (same = false);
}
console.log(same ? "SAME" : "DIFFERENT");
process.exit(same ? 0 : 1);
