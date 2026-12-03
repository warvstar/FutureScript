// A page with no compiler (wika-run.wasm) that follows a relay's patches (live-source-worker.mjs, /live/patches):
// it replays the chain, then applies each new patch as it comes, as a client of tools/wasm-reloc does.
//   followLivePatches({ url, start, onError }) -> { ready, close, wika }
// start(previous, { hot }): a fresh wika instance for the chain's first patch: createWika with wika-run.wasm (built
// from the publisher's sources), its heap size, serve: true (the page stays, and keeps reloading), noTier as the
// publisher (tier: false, true), and opts.hot = hot (which tells the relay a function is hot: its tier 2 comes
// back as a patch, for every page). previous: the last chain's instance, to stop (null at first). It runs the
// first patch's top level; each one after is a reload, at a safepoint (wika.js patchArrived): its new and edited
// vars' initializers and reload(). A reload that fails puts the data back and keeps the code, as every page that
// follows the chain does (there is no server to revert it for one of them), so the next patch applies. A new chain
// (the publisher restarted, or its chain grew long) starts a new instance. onError(error): what this instance can't
// apply (another wika's patch: its tag says why), or its program's exit; the page stops following until the next
// chain. ready resolves once the chain as it was on connecting has come (or after a second and a half).
export function followLivePatches({ url, start, onError = (e) => console.error(e) }) {
  const bytesOf = (s) => (Uint8Array.fromBase64 ? Uint8Array.fromBase64(s) : Uint8Array.from(atob(s), (c) => c.charCodeAt(0)));
  let wika = null, chain = null, seq = -1, broken = false, socket, closed = false, delay = 250, target = -1, readyNow;
  let applying = Promise.resolve();
  const ready = new Promise((r) => (readyNow = r));
  setTimeout(readyNow, 1500);
  const hot = (c) => (t, m) => c === chain && socket?.readyState === 1 && socket.send(JSON.stringify({ hot: [t, m], chain: c }));
  function arrived(c, f) {
    applying = applying.then(async () => {
      if (c !== chain || broken) return;
      try {
        const b = bytesOf(f.bytes);
        if (f.seq === 0) wika = await start(wika, { hot: hot(c) });
        f.tier ? wika.tierArrived(b) : wika.patchArrived(b, f.error ?? (f.seq ? "" : "the program doesn't compile"));
        if (f.seq === 0) wika.run(null, true).then((st) => c === chain && onError(new Error(`the program exited (${st})`)), (e) => c === chain && ((broken = true), onError(e)));
      } catch (e) { broken = true, onError(e); }
    });
  }
  function connect() {
    if (closed) return;
    const ws = (socket = new WebSocket(url));
    ws.onmessage = ({ data }) => {
      try {
        const msg = JSON.parse(data), f = msg.wika;
        if (f === undefined) return;
        if (f === null) return void ((target = -1), readyNow());  // (no chain yet)
        if (f.bytes === undefined) {  // where the chain is: its patches follow
          if (f.chain !== chain) chain = f.chain, (seq = -1), (broken = false);
          target = f.seq;
          return void (seq >= target && readyNow());
        }
        if (f.chain !== chain) {
          if (f.seq !== 0) return ws.close();
          chain = f.chain, (seq = -1), (broken = false);
        }
        if (f.seq <= seq) return;  // (it came before a reconnect)
        if (f.seq > seq + 1) return ws.close();  // (one went missing: reconnect, and the relay sends them all again)
        (seq = f.seq), (delay = 250), arrived(chain, f);
        if (seq >= target) readyNow();
      } catch { ws.close(); }
    };
    ws.onclose = () => {
      if (closed) return;
      setTimeout(connect, delay);
      delay = Math.min(delay * 2, 10000);
    };
  }
  connect();
  return { ready, close: () => ((closed = true), socket?.close()), get wika() { return wika; } };
}
