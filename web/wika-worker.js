// A thread of wika-mt.wasm (the threads build) in a browser, on a worker the page started (web/browser.js): the
// root (the program: run, REPL lines, events) or one of the threads it asks for (a pool's, the ticker). Every
// thread is a worker, the root too: the page's own thread can't wait (Atomics.wait), and wika's threads do. What only
// the page has goes there as messages (output, the canvas, starting threads), or as calls it runs while this thread
// waits (opts.main: the JavaScript wika.pkg declares main, as std/ui's DOM functions are; see wika.js).
import { channel, createWika, runInInstance } from "./wika.js";

const ch = channel();
const presents = new Map(), stamps = new Map();
let wika = null, rids = 0, ready, pending = null;
const started = new Promise((r) => (ready = r));
postMessage({ hello: { ctl: ch.ctl, data: ch.data } });

function read(p) {  // wika reads files synchronously
  const x = new XMLHttpRequest();
  x.open("GET", p.replace(/^\/+/, "/"), false), x.overrideMimeType("text/plain; charset=x-user-defined");  // ("//x": another host)
  try { x.send(); } catch { return null; }
  if (x.status != 200) return null;
  const b = new Uint8Array(x.responseText.length);
  for (let i = 0; i < b.length; i++) b[i] = x.responseText.charCodeAt(i) & 0xff;
  return b;
}
let oneThread = null;  // wika.wasm, for run()'s children (each one instance on this thread)
const childWasm = () => (oneThread ??= fetch("/build/wika.wasm").then((r) => r.arrayBuffer()));
function options(cfg, pending) {
  const importModule = (p, stamp) => import(p + "?v=" + stamp);
  return {
    std: cfg.std, verbose: cfg.verbose, serve: cfg.serve, poolSize: cfg.poolSize, proxy: cfg.proxy, seed: cfg.seed,
    cores: navigator.hardwareConcurrency,
    read,
    write: (fd, b) => postMessage({ write: [fd, b.slice()] }),
    problem: (text) => postMessage({ problem: text ?? "" }),
    files: (f) => postMessage({ files: f }),
    importModule,
    run: runInInstance({ wasm: childWasm, read, importModule, std: cfg.std }),  // run(): wika in another instance
    stamp: (p) => stamps.get(p) ?? 0,
    window: (w, h) => (postMessage({ window: [w, h] }), true),
    present: (rgba, w, h) => new Promise((res) => {
      const rid = ++rids;
      presents.set(rid, res), postMessage({ present: [rgba, w, h], rid }, [rgba.buffer]);
    }),
    exit: (code) => postMessage({ exit: code }),
    threads: { start: (thread) => postMessage({ spawn: thread }) },  // the page starts it: this thread may be waiting
    main: { ...ch, bell: () => postMessage({ bell: 1 }), post: (m) => postMessage(m) },
    pending,
  };
}
const reply = (rid, p) => Promise.resolve().then(() => p).then((value) => postMessage({ done: rid, value }), (e) => postMessage({ done: rid, err: String(e?.message ?? e) }));

const failed = (e) => postMessage({ write: [2, new TextEncoder().encode(`[wika] ${e?.stack ?? e}\n`)] });
addEventListener("unhandledrejection", (e) => failed(e.reason));
onmessage = (e) => handle(e.data).catch(failed);
async function handle(m) {
  if (m.counted) Atomics.sub(pending, 0, 1);  // (a message the page counted: see opts.pending)
  if (m.init) {
    const { cfg, thread } = m.init;
    if (thread) return void (await createWika({ ...options(cfg, null), wasm: thread.module, thread }));
    pending = m.init.pending;
    wika = await createWika({ ...options(cfg, pending), wasm: m.init.wasm, freshBase: m.init.freshBase });
    return postMessage({ ready: { memory: wika.memory, pollAt: wika.exports.wika_poll() } }), ready();
  }
  if (m.presented) return presents.get(m.presented)?.(true), presents.delete(m.presented);
  await started;
  if (m.run) reply(m.rid, wika.run(...m.run));
  else if (m.test) reply(m.rid, wika.test(m.test, false, ""));
  else if (m.line != null) reply(m.rid, wika.line(m.line));
  else if (m.type != null) wika.type(m.type);
  else if (m.changed) stamps.set(m.changed, (stamps.get(m.changed) ?? 0) + 1), wika.changed();
  else if (m.key) wika.exports.wika_key(...m.key);
  else if (m.mouse) wika.exports.wika_mouse(...m.mouse);
  else if (m.touch) wika.exports.wika_touch(...m.touch);
  else if (m.screen) wika.exports.wika_screen(...m.screen);
  else if (m.call) reply(m.rid, wika.callRaw(m.call.id, m.call.json));
  else if (m.unpin != null) wika.unpin(m.unpin);
}
