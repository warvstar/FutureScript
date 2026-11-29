// A page with no compiler (fut-run.wasm) that follows a relay's patches (live-source-worker.mjs, /live/patches):
// it replays the chain, then applies each new patch as it comes, as a client of tools/wasm-reloc does.
//   followLivePatches({ url, start, onError }) -> { ready, close }
// start(previous): a fresh fut instance (createFut with fut-run.wasm, built from the publisher's sources, its heap
// size and noTier: true), for the chain's first patch; previous is the last chain's instance, to stop (null at
// first). The first patch runs the program's top level and each one after is a reload: its new and edited vars'
// initializers and reload(). A reload that fails puts the data back and keeps the code, as every page that follows
// the chain does (there is no server to revert it for one of them), so the next patch applies. A new chain (the
// publisher restarted, or its chain grew long) starts a new instance. onError(error): a patch this instance can't
// apply (another fut's: its tag says why); the page stops following until the next chain.
// ready resolves once the chain as it was on connecting has been applied (or after a second and a half).
export function followLivePatches({ url, start, onError = (e) => console.error(e) }) {
  const bytesOf = (s) => (Uint8Array.fromBase64 ? Uint8Array.fromBase64(s) : Uint8Array.from(atob(s), (c) => c.charCodeAt(0)));
  let fut = null, chain = null, seq = -1, broken = false, socket, closed = false, delay = 250, target = -1, readyNow;
  let applying = Promise.resolve();
  const ready = new Promise((r) => (readyNow = r));
  setTimeout(readyNow, 1500);
  const caughtUp = () => seq >= target && readyNow();
  function apply(c, n, b) {
    applying = applying.then(async () => {
      if (c !== chain || n <= seq || broken) return;
      if (n > seq + 1) return socket.close();  // (one went missing: reconnect, and the relay sends them all again)
      try {
        if (n === 0) fut = await start(fut);
        seq = n;
        await fut.applyPatch(b, true);
      } catch (e) { broken = true, onError(e); }
      caughtUp();
    });
  }
  function connect() {
    if (closed) return;
    const ws = (socket = new WebSocket(url));
    ws.onmessage = ({ data }) => {
      try {
        const msg = JSON.parse(data), f = msg.fut;
        if (f === undefined) return;
        if (f === null) return void ((target = -1), readyNow());  // (no chain yet)
        if (f.bytes === undefined) {  // where the chain is: its patches follow
          if (f.chain !== chain) chain = f.chain, (seq = -1), (broken = false);
          return void ((target = f.seq), caughtUp());
        }
        if (f.chain !== chain) {
          if (f.seq !== 0) return ws.close();
          chain = f.chain, (seq = -1), (broken = false);
        }
        if (f.seq <= seq) return;  // (applied before a reconnect)
        delay = 250, apply(chain, f.seq, bytesOf(f.bytes));
      } catch { ws.close(); }
    };
    ws.onclose = () => {
      if (closed) return;
      setTimeout(connect, delay);
      delay = Math.min(delay * 2, 10000);
    };
  }
  connect();
  return { ready, close: () => ((closed = true), socket?.close()), get fut() { return fut; } };
}
