// Each publisher opens one connection and reconciles with the stream snapshot on reconnect.
// patches: also compile each save into a patch (source-compiler.mjs, patchCompiler) and send it with the save's
// edits, for pages without a compiler (web/live-patch-client.mjs, /live/patches). heapMB: theirs (32). tier: tier 2
// on (the pages' too): a function a page says is hot gets its tier 2 compiled here, once, into the chain. A chain
// starts with the publisher, and again once its patches pass chainLimit bytes (a page that joins replays them).
// server: the program's live server too (live-source-worker.mjs): on each save, build it and publish it when it
// changed (liveServerPublisher, below).
import { watch } from "node:fs";
import { execFile } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdtemp, readdir, readFile, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join, sep } from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";
import { changes, isSource } from "./source-delta.mjs";
import { patchCompiler, sourceCompiler } from "./source-compiler.mjs";
import { writeServerProgram } from "./worker-site.mjs";

export async function publishLiveSources({ root, entry, token, url, patches = false, heapMB = 32, tier = false, chainLimit = 8 << 20, server }) {
  const live = server && liveServerPublisher({ root, token, url, server });
  if (live) {
    watch(root, { recursive: true }, (_event, path) => {
      if (!path || path.endsWith(".wika") && !path.split("/").some(p => p.startsWith(".") || p === "dist" || p === "node_modules")) live.changed();
    });
    live.changed();
  }
  if (patches) return publishLivePatches({ root, entry, token, url, heapMB, tier, chainLimit });
  let socket, revision, sent, latest;
  // Bound unacknowledged saves. If the link backs up, diff the newest good
  // snapshot against the last one sent as soon as a slot opens.
  const outstanding = [];
  let reconnectDelay = 250;

  function send() {
    if (!revision || outstanding.length >= 4 || !latest || socket.readyState !== WebSocket.OPEN) return;
    const patch = changes(sent, latest);
    if (!Object.keys(patch).length) return;
    const base = revision;
    revision = crypto.randomUUID();
    outstanding.push(revision);
    sent = latest;
    socket.send(JSON.stringify({ base, patch, revision }));
  }
  function connect() {
    socket = new WebSocket(url, { headers: { Authorization: "Bearer " + token } });
    let answered = true;
    const heartbeat = setInterval(() => {
      if (!answered) return socket.close();
      if (socket.readyState === WebSocket.OPEN) { answered = false; socket.send("ping"); }
    }, 30000);
    socket.onmessage = ({ data }) => {
      answered = true;
      if (data === "pong") return;
      const msg = JSON.parse(data);
      if (msg.files) {
        sent = msg.files;
        revision = msg.revision;
        outstanding.length = 0;
      } else if (outstanding.shift() !== msg.revision) {
        return socket.close();
      }
      reconnectDelay = 250;
      send();
    };
    socket.onclose = ({ code }) => {
      if (reconnectDelay === 250) console.error("Reconnecting live publisher, socket closed", code);
      clearInterval(heartbeat);
      revision = null;
      outstanding.length = 0;
      setTimeout(connect, reconnectDelay);
      reconnectDelay = Math.min(reconnectDelay * 2, 10000);
    };
  }

  const compile = await sourceCompiler(root, entry);
  let dirty = false, compiling = false;
  async function refresh() {
    dirty = true;
    if (compiling) return;
    compiling = true;
    try {
      while (dirty) {
        dirty = false;
        const { files } = await compile();
        latest = Object.fromEntries(Object.entries(files).filter(([p]) => isSource(p)));
        if (!dirty) send();
      }
    } catch (error) {
      console.error("Waiting for a valid save:", error.message);
    } finally {
      compiling = false;
      if (dirty) void refresh();
    }
  }
  let scheduled = false;
  watch(root, { recursive: true }, (_event, path) => {
    if (path && (!path.endsWith(".wika") || path.split("/").some(p => p.startsWith(".") || p === "dist" || p === "node_modules"))) return;
    if (scheduled) return;
    scheduled = true;
    setImmediate(() => { scheduled = false; void refresh(); });
  });
  connect();
  await refresh();
}

// patches: every compile's patch goes, in order (each is a delta of the one before), with the edits of the sources it
// compiled (none for a failed compile: the relay keeps sources that compile). Unacknowledged ones are kept, and sent
// again on reconnect from where the relay's chain is; if the relay has lost the chain, a new one starts.
async function publishLivePatches({ root, entry, token, url, heapMB, tier, chainLimit }) {
  const base64 = (b) => (b.toBase64 ? b.toBase64() : Buffer.from(b).toString("base64"));
  let socket, revision, sent, chain, compile, made = -1, chainBytes = 0, reconnectDelay = 250;
  const queue = [];  // {seq, bytes, files (null: unchanged), tier, error}, from the first not acknowledged
  let inFlight = [];  // their revisions, as sent
  const hot = [], asked = new Set();  // pages' hot functions ([tier, numArgs]) to compile, and those done this chain
  async function newChain() {
    chain = crypto.randomUUID(), (made = -1), (chainBytes = 0), (queue.length = 0), (inFlight = []), (hot.length = 0), asked.clear();
    compile = await patchCompiler(root, entry, { heapMB, tier });
  }
  function send() {
    while (revision && socket?.readyState === WebSocket.OPEN && inFlight.length < 4 && inFlight.length < queue.length) {
      const e = queue[inFlight.length], base = revision, patch = e.files ? changes(sent, e.files) : {};
      revision = crypto.randomUUID(), inFlight.push(revision), e.files && (sent = e.files);
      socket.send(JSON.stringify({ base, patch, revision, wika: { chain, seq: e.seq, bytes: base64(e.bytes), ...(e.tier ? { tier: true } : {}), ...(e.error ? { error: e.error } : {}) } }));
    }
  }
  async function connect() {
    socket = new WebSocket(url, { headers: { Authorization: "Bearer " + token } });
    let answered = true;
    const heartbeat = setInterval(() => {
      if (!answered) return socket.close();
      if (socket.readyState === WebSocket.OPEN) { answered = false; socket.send("ping"); }
    }, 30000);
    socket.onmessage = async ({ data }) => {
      answered = true;
      if (data === "pong") return;
      const msg = JSON.parse(data);
      if (msg.hot) {  // a page's hot function: its tier 2, between compiles
        const key = msg.hot.join(" ");
        if (tier && msg.chain === chain && made >= 0 && !asked.has(key)) asked.add(key), hot.push(msg.hot), void refresh(false);
        return;
      }
      if (msg.files) {  // (on connect) where the relay is: send what it doesn't have
        sent = msg.files, (revision = msg.revision), (inFlight = []);
        if (msg.wika?.chain === chain) while (queue.length && queue[0].seq <= msg.wika.seq) queue.shift();
        else if (queue.length ? queue[0].seq != 0 : made >= 0) revision = null, await newChain(), (revision = msg.revision), void refresh();  // (it lost the chain)
      } else if (inFlight.shift() !== msg.revision) return socket.close();
      else queue.shift();
      reconnectDelay = 250;
      send();
    };
    socket.onclose = ({ code }) => {
      if (reconnectDelay === 250) console.error("Reconnecting live publisher, socket closed", code);
      clearInterval(heartbeat);
      revision = null, (inFlight = []);
      setTimeout(connect, reconnectDelay);
      reconnectDelay = Math.min(reconnectDelay * 2, 10000);
    };
  }
  let dirty = false, compiling = false;
  async function refresh(save = true) {  // (save false: only pages' hot functions)
    dirty ||= save;
    if (compiling) return;
    compiling = true;
    try {
      while (dirty || hot.length) {
        if (!dirty) {  // a hot function's tier 2: a patch that installs it (or nothing, if it doesn't compile)
          const { bytes } = compile.tier(...hot.shift());
          chainBytes += bytes.length, queue.push({ seq: ++made, bytes, files: null, tier: true }), send();
          continue;
        }
        dirty = false;
        if (chainBytes > chainLimit) await newChain();
        const on = chain, { ok, bytes, files, error } = await compile();
        if (on !== chain) { dirty = true; continue; }  // (a new chain began meanwhile: compile again, its first patch)
        chainBytes += bytes.length;
        queue.push({ seq: ++made, bytes, files: ok ? Object.fromEntries(Object.entries(files).filter(([p]) => isSource(p))) : null, ...(ok ? {} : { error: error.trim() }) });
        if (!ok) console.error("Waiting for a valid save:", error.trim());
        send();
      }
    } finally {
      compiling = false;
      if (dirty || hot.length) void refresh(false);
    }
  }
  await newChain();
  let scheduled = false;
  watch(root, { recursive: true }, (_event, path) => {
    if (path && (!path.endsWith(".wika") || path.split("/").some(p => p.startsWith(".") || p === "dist" || p === "node_modules"))) return;
    if (scheduled) return;
    scheduled = true;
    setImmediate(() => { scheduled = false; void refresh(); });
  });
  connect();
  await refresh();
}

// A live server's publisher. server: {main (the program's wika file, under root), args (web/worker.mjs build's, as
// for the deployed Worker: --library dispatch ...), program (the Worker's descriptor: objects, handler,
// requestActions), compatibilityDate}. Each build is a library bundle with the live server's entry (program.js); the
// files the relay lacks go up by content, then the manifest, which makes it the current version. A build that
// doesn't compile, or doesn't change, publishes nothing. changed(): build again (after this one, if one is running).
export function liveServerPublisher({ root, token, url, server, log = console.error }) {
  const base = url.replace(/^ws/, "http").replace(/\/live\/publish$/, "");
  const worker = fileURLToPath(new URL("worker.mjs", import.meta.url));
  const headers = { Authorization: "Bearer " + token };
  const uploaded = new Set();
  let last = null, running = null, again = false;
  async function build() {
    const out = await mkdtemp(join(tmpdir(), "wika-live-server-"));
    try {
      await promisify(execFile)(process.execPath, [worker, "build", ...(server.args ?? []), "--root", root, join(root, server.main), out]);
      writeServerProgram(out, server.program);
      const modules = {}, files = new Map();
      for (const f of (await readdir(out, { recursive: true })).sort()) {
        const type = f.endsWith(".js") ? "js" : f.endsWith(".wasm") ? "wasm" : f.endsWith(".bin") ? "data" : null;
        if (!type) continue;
        const bytes = await readFile(join(out, f)), hash = createHash("sha256").update(bytes).digest("hex");
        modules[f.split(sep).join("/")] = { hash, type }, files.set(hash, bytes);
      }
      return { manifest: { main: "program.js", compatibilityDate: server.compatibilityDate, modules }, files };
    } finally { await rm(out, { recursive: true, force: true }); }
  }
  async function request(path, init) {
    const r = await fetch(base + path, { ...init, headers: { ...headers, ...init?.headers } });
    if (!r.ok && !(init?.method === "HEAD" && r.status === 404)) throw new Error(`${init?.method ?? "GET"} ${path}: ${r.status} ${await r.text()}`);
    return r;
  }
  async function publish() {
    let built;
    try { built = await build(); } catch (e) {
      return log("Waiting for a valid server save: " + (e.stderr || e.message).trim());
    }
    const text = JSON.stringify(built.manifest);
    if (text === last) return;
    for (const [hash, bytes] of built.files) {
      if (uploaded.has(hash)) continue;
      if ((await request("/live/server/files/" + hash, { method: "HEAD" })).status === 404)
        await request("/live/server/files/" + hash, { method: "PUT", body: bytes });
      uploaded.add(hash);
    }
    const { version } = await (await request("/live/server", { method: "POST", body: text, headers: { "Content-Type": "application/json" } })).json();
    last = text;
    log(`${new Date().toISOString()} live server ${version}`);
    return version;
  }
  function changed() {
    if (running) return void (again = true);
    running = (async () => {
      do {
        again = false;
        try { await publish(); } catch (e) { log("Live server: " + e.message); }
      } while (again);
      running = null;
    })();
    return running;
  }
  return { changed, publish };
}
