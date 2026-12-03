// The live relay streaming patches (web/live-source-worker.mjs), in Node: its Durable Object over a stand-in for
// workerd (SQLite storage, hibernatable WebSockets), a publisher that compiles each save into a patch
// (publishLiveSources({patches: true})), and pages with no compiler (wika-run.wasm, followLivePatches): one that
// follows from the start and one that joins at the end, replaying the chain. Saves: a program, an edit, a compile
// error, a reload whose top level fails (its data goes back, its code stays), and a fix; then the publisher's chain
// starts again (chainLimit), as when it restarts. Both pages must print what a client compiling the sources prints,
// and end with the same state.
//   node tools/wasm-reloc/relay-check.mjs
import { registerHooks } from "node:module";
import { timingSafeEqual } from "node:crypto";
import { DatabaseSync } from "node:sqlite";
import { mkdtempSync, readFileSync, writeFileSync, mkdirSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

registerHooks({
  resolve: (s, c, next) => (s == "cloudflare:workers" ? { url: "data:text/javascript,export class DurableObject { constructor(ctx, env) { this.ctx = ctx; this.env = env; } }", shortCircuit: true } : next(s, c)),
});
const repo = new URL("../../", import.meta.url).pathname;
const { createWika } = await import(repo + "web/wika.js");

// workerd, as much as the relay uses
globalThis.WebSocketRequestResponsePair = class {};
crypto.subtle.timingSafeEqual ??= (a, b) => timingSafeEqual(a, b);
class FakeResponse {
  constructor(body, init = {}) { this.body = body, (this.status = init.status ?? 200), (this.webSocket = init.webSocket), (this.headers = init.headers ?? {}); }
  static json(v, init) { return new FakeResponse(JSON.stringify(v), init); }
}
globalThis.Response = FakeResponse;
let relay;
const sockets = [];  // {server, tags}
class End {  // one end of a WebSocketPair: what it sends arrives at the other end's owner, in order, a turn later
  constructor() { this.open = true; }
  send(d) { if (!this.open) throw new Error("closed"); const o = this.other; setImmediate(() => o.open && o.deliver(d)); }
  close(code = 1000) { if (!this.open) return; this.open = this.other.open = false; const o = this.other; setImmediate(() => o.closed(code)); }
}
globalThis.WebSocketPair = class {
  constructor() {
    const client = new End(), server = new End();
    client.other = server, (server.other = client);
    server.deliver = (d) => relay.webSocketMessage(server, d), (server.closed = () => relay.webSocketClose(server));
    client.deliver = (d) => client.owner?.onmessage?.({ data: d }), (client.closed = (code) => ((client.owner.readyState = 3), client.owner.onclose?.({ code })));
    return { 0: client, 1: server };
  }
};
const db = new DatabaseSync(":memory:"), kv = new Map();
const sql = { exec: (q, ...a) => { const st = db.prepare(q); if (/^\s*SELECT/i.test(q)) { const rows = st.all(...a); return { raw: () => rows.map((r) => Object.values(r)) }; } st.run(...a); return { raw: () => [] }; } };
const ctx = {
  storage: { sql, kv: { get: (k) => kv.get(k), put: (k, v) => kv.set(k, v) }, transactionSync: (f) => f() },
  blockConcurrencyWhile: (f) => f(), setWebSocketAutoResponse() {}, id: { equals: () => false },
  acceptWebSocket: (server, tags) => sockets.push({ server, tags }),
  getWebSockets: (tag) => sockets.filter((s) => s.server.open && (!tag || s.tags.includes(tag))).map((s) => s.server),
  getTags: (server) => sockets.find((s) => s.server === server)?.tags ?? [],
  abort: (why) => { throw new Error(why); },
};
const { liveSourceService } = await import(repo + "web/live-source-worker.mjs");
const service = liveSourceService({ namespace: "LIVE", name: "relay", secret: "SECRET", entry: "/app/main.wika" });
const env = { LIVE: { getByName: () => relay, idFromName: () => ({}) }, SECRET: "token" };
relay = new service.Durable(ctx, env);
await new Promise((r) => setImmediate(r));
globalThis.WebSocket = class {
  static OPEN = 1;
  constructor(url, opts = {}) {
    this.readyState = 0;
    const h = { upgrade: "websocket", ...Object.fromEntries(Object.entries(opts.headers ?? {}).map(([k, v]) => [k.toLowerCase(), v])) };
    const req = { url: String(url).replace(/^ws/, "http"), method: "GET", headers: { get: (k) => h[k.toLowerCase()] ?? null } };
    queueMicrotask(() => {
      const res = service.fetch(req, env);
      if (res?.status !== 101) return (this.readyState = 3), this.onclose?.({ code: 1006 });
      this.end = res.webSocket, (this.end.owner = this), (this.readyState = 1);
    });
  }
  send(d) { this.end.send(d); }
  close() { this.end?.close(); }
};

// The program's saves
const steps = [
  'var count = 1\nfn f(x) { return x * 2 }\nvar s0 = print("s0 {f(count)}")\n',
  'var count = 1\nfn f(x) { return x * 3 }\nvar s0 = print("s0 {f(count)}")\nvar s1 = print("s1 {f(count) + 1}")\n',
  'var count = 1\nfn f(x) { return x * 3 \nvar s0 = print("s0")\n',
  'var count = 1\nfn f(x) { return x * 3 }\nvar s0 = print("s0 {f(count)}")\nvar s1 = print("s1 {f(count) + 1}")\nvar s3 = print("s3")\nvar bad = nil.foo()\n',
  'var count = 1\nfn f(x) { return x * 3 }\nvar s0 = print("s0 {f(count)}")\nvar s1 = print("s1 {f(count) + 1}")\n' +
    'fn sq(x: num, y: num) { return x * x + y }\nfn walk(n: num) { var s = 0  for i in 0..n { s = s + sq(i, 1) }  return s }\nvar s4 = print("s4 {f(10)} {walk(2000)}")\n',
];
const root = mkdtempSync(join(tmpdir(), "wika-relay-")), main = join(root, "main.wika");
const runWasm = await WebAssembly.compile(readFileSync(repo + "build/wika-run.wasm"));
const dec = new TextDecoder();
const { followLivePatches } = await import(repo + "web/live-patch-client.mjs");
function follow(name) {
  const p = { name, out: "", err: "", starts: 0, errors: [] };
  p.handle = followLivePatches({
    url: "ws://relay/live/patches",
    start: async (_, { hot: h }) => (p.starts++, (p.out += "--start\n"), createWika({ wasm: runWasm, noTier: false, hot: (t, m) => (process.env.TRACE && console.log("HOT", p.name, t, m), h(t, m)), serve: true, heapMB: 32, std: "/std", verbose: false, read: () => null,
      write: (fd, b) => (fd == 1 ? (p.out += dec.decode(b)) : (p.err += dec.decode(b))) })),
    onError: (e) => p.errors.push(e.message),
  });
  return p;
}
const until = async (what, f, ms = 20000) => {
  for (const end = Date.now() + ms; !f(); await new Promise((r) => setTimeout(r, 20))) if (Date.now() > end) throw new Error(`timed out waiting for ${what}`);
};
const problems = [];
writeFileSync(main, steps[0]);
const { publishLiveSources } = await import(repo + "web/publish-live.mjs");
const a = follow("a");
globalThis.location = { href: "http://relay/" };  // (and a page that follows the sources, as before: /live/stream)
const sources = {}, { followLiveSources } = await import(repo + "web/live-source-client.mjs");
void followLiveSources(sources, () => {}, "/app/main.wika");
void publishLiveSources({ root, entry: "/app/main.wika", token: "token", url: "ws://relay/live/publish", patches: true, tier: true });
const marks = ["s0 2", "s1 4", null, "s3", "s4 30 2664669000"];
for (let i = 0; i < steps.length; i++) {
  if (i) writeFileSync(main, steps[i]);
  if (marks[i]) await until(`step ${i} on page a`, () => a.out.includes(marks[i]));
  else await until(`step ${i}'s patch at the relay`, () => relay.seq >= i), await new Promise((r) => setTimeout(r, 100));
}
const b = follow("b");
await until("sq's tier 2 in the chain", () => sql.exec("SELECT count(*) FROM patch WHERE tier = 1").raw()[0][0] > 0);
const tiers = sql.exec("SELECT count(*) FROM patch WHERE tier = 1").raw()[0][0];
await new Promise((r) => setTimeout(r, 200));
await b.handle.ready, await until("page b to catch up", () => b.out.includes("s4 30"));
await new Promise((r) => setTimeout(r, 200));

// What a client compiling the sources prints: the same steps, run as wika.wasm runs a file it reloads
const wasm = await WebAssembly.compile(readFileSync(repo + "build/wika.wasm"));
let refOut = "";
const files = new Map();
const ref = await createWika({ wasm, noTier: true, heapMB: 32, std: "/std", verbose: false, read: (p) => (files.has(p) ? new TextEncoder().encode(files.get(p)) : null), write: (fd, b) => fd == 1 && (refOut += dec.decode(b)) });
for (let i = 0; i < steps.length; i++) files.set("/app/main.wika", steps[i]), await ref.step(i ? null : "/app/main.wika", true);

const state = (wika) => { const ex = wika.exports, lp = ex.wika_alloc(4), p = ex.wika_state(lp), n = new Uint32Array(wika.memory.buffer, lp, 1)[0]; return new Uint8Array(wika.memory.buffer, p, n).slice(); };
const same = (x, y) => x.length == y.length && x.every((v, i) => v == y[i]);
const printed = (o) => o.replace(/^--start\n/gm, "");
if (printed(a.out) != refOut) problems.push(`page a printed ${JSON.stringify(a.out)}, a client compiling the sources ${JSON.stringify(refOut)}`);
if (b.out != a.out) problems.push(`page b (joined late) printed ${JSON.stringify(b.out)}, page a ${JSON.stringify(a.out)}`);
if (!same(state(a.handle.wika), state(b.handle.wika))) problems.push("pages a and b end with different states");
if (!/reload failed: its data is as it was/.test(a.err)) problems.push(`page a's failed reload: ${JSON.stringify(a.err)}`);
for (const p of [a, b]) if (p.errors.length || p.starts != 1) problems.push(`page ${p.name}: ${p.starts} starts, errors ${JSON.stringify(p.errors)}`);
if (sql.exec("SELECT count(*) FROM patch WHERE tier = 1").raw()[0][0] != tiers) problems.push("page b's hot functions made tier 2 patches again");
console.log(`chain of ${relay.seq + 1} patches, ${tiers} of them tier 2 (${sql.exec("SELECT sum(length(bytes)) FROM patch").raw()[0][0]} bytes in base64); pages a and b printed ${JSON.stringify(printed(a.out))}`);

if (sources["/app/main.wika"] != steps[4]) problems.push(`the page following sources has ${JSON.stringify(sources)}`);

// A new chain: the relay lost this one (as a new one when the publisher restarts, or its chain grows past
// chainLimit): the publisher starts another as it reconnects, and each page starts again, from its first patch
const was = relay.chain;
ctx.storage.transactionSync(() => (sql.exec("DELETE FROM patch"), kv.delete("chain"), kv.set("seq", -1)));
relay.chain = null, (relay.seq = -1);
for (const s of ctx.getWebSockets("publisher")) s.close(1012);
await until("a new chain", () => relay.chain && relay.chain != was);
writeFileSync(main, steps[4] + 'var s5 = print("s5 {walk(10)}")\n');
await until("a new chain", () => relay.chain != was);
await until("page a on the new chain", () => a.starts == 2 && a.out.endsWith("s5 295\n")), await until("page b on the new chain", () => b.starts == 2 && b.out.endsWith("s5 295\n"));
const fresh = a.out.slice(a.out.lastIndexOf("--start\n") + 8);
if (fresh != "s0 3\ns1 4\ns4 30 2664669000\ns5 295\n") problems.push(`page a on the new chain printed ${JSON.stringify(fresh)}`);
const kept = sql.exec("SELECT count(*), min(seq) FROM patch").raw()[0];  // (the new chain's: a compile as it began, and the save's)
if (kept[0] != relay.seq + 1 || kept[1] != 0 || relay.seq < 1) problems.push(`the relay kept ${kept[0]} patches from ${kept[1]}, at ${relay.seq}`);

for (const p of problems) console.log("  " + p);
console.log(problems.length ? "DIFFERENT" : "SAME");
process.exit(problems.length ? 1 : 0);
