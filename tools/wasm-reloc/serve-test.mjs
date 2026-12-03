// web/patch-serve.mjs end to end: a client with no sources (wika.js under Node, as the page runs it) connects, and the
// program's file is edited: a new function, a reload that fails after changing data (rolled back with the server's
// revert patch), a compile error (reported from the server), and its fix; and a hot function, whose tier 2 the server
// compiles when the page says (/hot), and sends as a patch.
//   node tools/wasm-reloc/serve-test.mjs     exits 0 if each edit shows as it should
import { spawn } from "node:child_process";
import { mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createWika } from "../../web/wika.js";

const dir = mkdtempSync(join(tmpdir(), "wika-patch-serve-")), app = join(dir, "app.wika");
const base = `class Box {
  var items = []
  fn add(x) { self.items.push(x) }
}
var box = Box()
box.add("a")
fn twice(x) { return x * 2 }
var v1 = print("v1 {twice(2)} {box.items}")
`;
writeFileSync(app, base);
const port = 20000 + Math.floor(Math.random() * 20000);
const server = spawn(process.execPath, [new URL("../../web/patch-serve.mjs", import.meta.url).pathname, app, String(port)], { stdio: ["ignore", "pipe", "inherit"] });
await new Promise((r) => server.stdout.once("data", r));
const at = (p) => `http://127.0.0.1:${port}${p}`;
let out = "", err = "", failed = false;
const done = (ok, why) => { if (!ok) console.log(`FAIL: ${why}\n  stdout: ${JSON.stringify(out)}\n  stderr: ${JSON.stringify(err)}`); failed ||= !ok; };
try {
  done((await fetch(at("/app/app.wika"))).status == 403, "the server gave out a source");
  const wasm = await WebAssembly.compile(Buffer.from(await (await fetch(at("/wika.wasm"))).arrayBuffer()));
  let session = null, tiers = 0;
  const wika = await createWika({
    wasm, std: "/std", serve: true, verbose: false,
    hot: (t, m) => fetch(at(`/hot?session=${session}&tier=${t}&args=${m}`), { method: "POST" }),
    read: () => null,
    write: (fd, b) => (fd == 1 ? (out += new TextDecoder().decode(b)) : (err += new TextDecoder().decode(b))),
    revertPatch: async () => new Uint8Array(await (await fetch(at(`/revert?session=${session}`), { method: "POST" })).arrayBuffer()),
  });
  const res = await fetch(at("/patches"));
  (async () => {  // server-sent events
    let buf = "", running = false;
    for await (const chunk of res.body) {
      buf += new TextDecoder().decode(chunk);
      for (let i; (i = buf.indexOf("\n\n")) >= 0; ) {
        const ev = buf.slice(0, i), data = ev.match(/^data: (.*)$/m)?.[1];
        buf = buf.slice(i + 2);
        if (/^event: session/m.test(ev)) session = data;
        else if (data) {
          const m = JSON.parse(data);
          const b = Uint8Array.from(Buffer.from(m.bytes, "base64"));
          m.tier ? (tiers++, wika.tierArrived(b)) : wika.patchArrived(b, m.error);
          if (!running) (running = true), wika.run(null, true);
        }
      }
    }
  })();
  const until = async (what, f) => {
    for (let t = 0; t < 100; t++) { if (f()) return true; await new Promise((r) => setTimeout(r, 50)); }
    return done(false, `no ${what}`), false;
  };
  await until("first run", () => out.includes('v1 4 ["a"]'));
  writeFileSync(app, base + `fn thrice(x) { return x * 3 }\nvar v2 = print("v2 {thrice(2)} {box.items}")\n`);
  await until("reload with a new function", () => out.includes('v2 6 ["a"]'));
  writeFileSync(app, base.replace("x * 2 }", "x * 20 }") + `fn bad() { box.add("doomed") throw "nope" }\nvar v3 = bad()\n`);
  await until("rollback", () => err.includes("reload rolled back"));
  writeFileSync(app, base + `fn broken( {\n`);
  await until("the server's compile error", () => /app\.wika:\d+:\d+: error/.test(err));
  writeFileSync(app, base + `var v4 = print("v4 {twice(2)} {box.items}")\n`);
  await until("reload after the rollback and the error", () => out.includes('v4 4 ["a"]'));  // the old twice, and no "doomed"
  const hot = base + `var v4 = print("v4 {twice(2)} {box.items}")\nfn sq(x: num, y: num) { return x * x + y }\nfn walk(n: num) { var s = 0  for i in 0..n { s = s + sq(i, 1) }  return s }\n`;
  writeFileSync(app, hot + `var v5 = print("v5 {walk(2000)}")\n`);
  await until("a hot function", () => out.includes("v5 2664669000"));
  await until("its tier 2, from the server", () => tiers == 1);
  writeFileSync(app, hot + `var v5 = print("v5 {walk(2000)}")\nvar v6 = print("v6 {walk(10)}")\n`);
  await until("a reload after the tier 2 patch", () => out.includes("v6 295"));
} catch (e) { done(false, e?.stack ?? e); }
server.kill();
console.log(failed ? "FAILED" : "ok");
process.exit(failed ? 1 : 0);
