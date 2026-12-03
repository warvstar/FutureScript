// web/site.mjs --patches: a site without sources shows what the site with them shows.
//   node tools/wasm-reloc/site-check.mjs app.wika     builds both under build/, runs each page's program under Node on
//                                                    std/ui's own document, and compares the pages (exit 0: the same)
import { execFileSync } from "node:child_process";
import { readFileSync } from "node:fs";
import { basename } from "node:path";
import { fileURLToPath } from "node:url";

const repo = fileURLToPath(new URL("../..", import.meta.url)), app = process.argv[2];
async function page(patched) {
  const dir = `${repo}/build/site-check-${patched ? "patched" : "sources"}`;
  execFileSync(process.execPath, [`${repo}/web/site.mjs`, "--no-prerender", ...(patched ? ["--patches"] : []), app, dir], { stdio: "ignore" });
  const { createWika } = await import(dir + "/wika.js"), dom = await import(dir + "/std/ui/dom.js");
  dom.prerender();
  const files = patched ? null : JSON.parse(readFileSync(dir + "/files.json", "utf8")), main = "/app/" + basename(app);
  let err = "";
  const wika = await createWika({
    wasm: readFileSync(dir + "/wika.wasm"), std: "/std", noTier: patched, verbose: false,
    read: (p) => (files?.[p] == null ? null : new TextEncoder().encode(files[p])),
    importModule: (p) => import(dir + p), write: (fd, b) => (err += new TextDecoder().decode(b)),
  });
  if (patched) wika.patchArrived(new Uint8Array(readFileSync(dir + "/patch.bin")));
  const st = await wika.run(patched ? null : main, false);
  return `${st} ${err}\n` + dom.query("body").childNodes.map((n) => dom.html(n)).join("");
}
const a = await page(false), b = await page(true);  // (each run imports its own copy of dom.js: its own document)
console.log(a == b ? `the same (${b.length} bytes)` : `DIFFERENT\n  sources: ${a.slice(0, 300)}\n  patched: ${b.slice(0, 300)}`);
process.exit(a == b ? 0 : 1);
