#!/usr/bin/env node
// Hot reload for a page that has no sources: node web/patch-serve.mjs app.wika [port]  then open http://localhost:8000/
//
// The page gets wika.js and wika.wasm (build/wika-run.wasm, which has no compiler), but never a .wika file. For each page
// that connects, the server keeps an instance of wika that mirrors it: that instance compiles the program and sends the page a patch (what the compile
// changed: tools/wasm-reloc), and compiles again and sends the next patch whenever a source changes. The page
// applies each in place of a compile, and reloads as if it had compiled it. When a reload fails on the page, it asks
// for the patch that brings back the old code (/revert). Each page has an instance of its own, as each page's
// history (which reloads failed there) is its own. Tier 2 is on: a function that runs hot on the page (/hot) gets
// its tier 2 compiled here, and sent as a patch (tier: true) among the others.
//
//   GET /            the page             GET /patches      its patches (server-sent events: "session", then data)
//   GET /wika.js, /wika.wasm                POST /revert?session=n   the revert patch, after its reload failed
//                                         POST /hot?session=n&tier=t&args=m   a hot function (wika.js opts.hot)
//   GET /app/..., /std/...: files the program reads as it runs (data, std's JavaScript modules), but no source
import { createServer } from "node:http";
import { readFileSync, statSync, watch } from "node:fs";
import { dirname, extname, join, relative, resolve, sep } from "node:path";
import { fileURLToPath } from "node:url";
import { createWika } from "./wika.js";

const repo = fileURLToPath(new URL("..", import.meta.url)), std = join(repo, "std");
const [appArg, portArg] = process.argv.slice(2);
if (!appArg) process.stderr.write("usage: node web/patch-serve.mjs app.wika [port]\n"), process.exit(2);
const app = resolve(appArg), root = dirname(app), port = +(portArg ?? 8000);
const ROOT = "/app", STD = "/std", main = ROOT + "/" + relative(root, app).split(sep).join("/");
const inside = (p, dir) => !relative(dir, p).startsWith("..") && !relative(dir, p).startsWith(sep);
const local = (p) => {  // where a page path (/app/..., /std/...) is here
  const at = p.startsWith(ROOT + "/") ? join(root, p.slice(ROOT.length + 1)) : p.startsWith(STD + "/") ? join(std, p.slice(STD.length + 1)) : null;
  return at && (inside(at, root) || inside(at, std)) ? at : null;
};
const source = (p) => /(\.wika|(^|\/)wika\.pkg)$/.test(p);
// The server compiles with wika.wasm; the page, which only applies patches, gets wika-run.wasm (wika.wasm without the
// compiler: the same runtime, which is what a patch depends on: tools/wasm-reloc)
const wasm = await WebAssembly.compile(readFileSync(join(repo, "build", "wika.wasm"))), wasmFile = join(repo, "build", "wika-run.wasm");
const dec = new TextDecoder();

const sessions = new Map();
let ids = 0;
async function open(res) {
  const id = String(++ids), errors = [];
  const wika = await createWika({
    wasm, std: STD, verbose: false,
    read(p) { const at = local(p); try { return at && readFileSync(at); } catch { return null; } },
    write: (fd, b) => fd == 2 && errors.push(dec.decode(b)),
  });
  let queue = Promise.resolve(), first = true;
  const asked = new Set();
  const s = {
    // one compile at a time, in order (each patch is made from the state the one before left)
    then: (f) => (queue = queue.then(f).catch((e) => process.stderr.write(`patch-serve: ${e?.stack ?? e}\n`))),
    async send() {
      errors.length = 0;
      const { bytes, ok } = await wika.patch(first ? main : null);
      first = false;
      const error = ok ? "" : errors.join("").replace(/^\[wika\].*\n/gm, "").trim() || "the program doesn't compile";
      res.write(`data: ${JSON.stringify({ bytes: Buffer.from(bytes).toString("base64"), error })}\n\n`);
    },
    revert: () => wika.revertPatch(),
    hot(t, m) {  // (once each: its tier 2, or nothing it can compile, either way a patch)
      if (asked.has(t) || asked.size > 100000) return;
      asked.add(t);
      res.write(`data: ${JSON.stringify({ bytes: Buffer.from(wika.tierPatch(t, m).bytes).toString("base64"), tier: true })}\n\n`);
    },
  };
  sessions.set(id, s);
  res.write(`event: session\ndata: ${id}\n\n`);
  s.then(() => s.send());
  return id;
}

const settling = new Map();  // an editor's save can be several writes (truncate, then write)
for (const dir of new Set([root, std])) watch(dir, { recursive: true }, (_, f) => {
  if (!f || !source(f)) return;
  clearTimeout(settling.get(dir + f));
  settling.set(dir + f, setTimeout(() => { settling.delete(dir + f); for (const s of sessions.values()) s.then(() => s.send()); }, 60));
});

const types = { ".html": "text/html", ".js": "text/javascript", ".mjs": "text/javascript", ".wasm": "application/wasm", ".json": "application/json" };
createServer(async (req, res) => {
  const url = new URL(req.url, "http://x");
  if (url.pathname == "/patches") {
    res.writeHead(200, { "content-type": "text/event-stream", "cache-control": "no-store" });
    const id = await open(res);
    return req.on("close", () => sessions.delete(id));
  }
  if (url.pathname == "/revert" && req.method == "POST") {
    const s = sessions.get(url.searchParams.get("session"));
    if (!s) return res.writeHead(404).end();
    return s.then(async () => res.writeHead(200, { "content-type": "application/octet-stream" }).end(Buffer.from(s.revert())));
  }
  if (url.pathname == "/hot" && req.method == "POST") {
    const s = sessions.get(url.searchParams.get("session")), t = +url.searchParams.get("tier"), m = +url.searchParams.get("args");
    if (!s || !(t >>> 0 === t) || !(m >>> 0 === m)) return res.writeHead(400).end();
    return s.then(() => (s.hot(t, m), res.writeHead(204).end()));
  }
  if (url.pathname == "/") return res.writeHead(200, { "content-type": "text/html", "cache-control": "no-store" }).end(page);
  const p = decodeURIComponent(url.pathname);
  const file = p == "/wika.js" ? join(repo, "web", "wika.js") : p == "/wika.wasm" ? wasmFile : local(p);
  if (!file) return res.writeHead(404).end();
  if (source(p)) return res.writeHead(403).end("a page that applies patches gets no sources\n");
  try {
    statSync(file);
    res.writeHead(200, { "content-type": types[extname(file)] ?? "application/octet-stream", "cache-control": "no-store" }).end(readFileSync(file));
  } catch { res.writeHead(404).end(); }
}).listen(port, "127.0.0.1", () => console.log(`wika: http://localhost:${port}/ (${relative(process.cwd(), app)}, compiled here, patched there)`));

const page = `<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>${relative(root, app).replace(/[&<>"]/g, "")}</title>
<link rel="icon" href="data:,">
</head>
<body>
<div id="ui"></div>
<script type="module">
// wika: run what the server compiled (its patches), and reload as they come; this page has no sources
import { createWika } from "./wika.js";
const dec = new TextDecoder();
function read(p) {  // a file the program reads as it runs (not a source: the server has those)
  const x = new XMLHttpRequest();
  x.open("GET", p, false), x.overrideMimeType("text/plain; charset=x-user-defined");
  try { x.send(); } catch { return null; }
  if (x.status != 200) return null;
  return Uint8Array.from(x.responseText, (c) => c.charCodeAt(0) & 0xff);
}
const wasm = await WebAssembly.compileStreaming(fetch("wika.wasm"));
let session = null, running = false;
const wika = await createWika({
  wasm, std: "/std", serve: true, verbose: false, read,
  hot: (t, m) => fetch(\`/hot?session=\${session}&tier=\${t}&args=\${m}\`, { method: "POST" }),
  importModule: (p) => import(p),
  write: (fd, b) => (fd == 2 ? console.error : console.log)(dec.decode(b).replace(/\\n$/, "")),
  revertPatch: async () => new Uint8Array(await (await fetch("/revert?session=" + session, { method: "POST" })).arrayBuffer()),
});
const events = new EventSource("/patches");
// a second session: the server started again, and its instance doesn't mirror this page: start over
events.addEventListener("session", (e) => (session ? location.reload() : (session = e.data)));
events.onmessage = (e) => {
  const m = JSON.parse(e.data);
  const b = Uint8Array.from(atob(m.bytes), (c) => c.charCodeAt(0));
  m.tier ? wika.tierArrived(b) : wika.patchArrived(b, m.error);
  if (!running) (running = true), wika.run(null, true);
};
</script>
</body>
</html>
`;
