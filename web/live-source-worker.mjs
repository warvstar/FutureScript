import { DurableObject } from "cloudflare:workers";
import { apply } from "./source-delta.mjs";
// Shared hot-reload service. The application chooses its binding names, entry point and placement.
// Sources are the truth: /live/stream sends a snapshot of them and then each save's edits, which a page compiles.
// A publisher that compiles (publishLiveSources({patches: true})) sends each save's patch too: a chain of them,
// numbered from 0, each a delta of the one before (tools/wasm-reloc), which the relay keeps, and /live/patches sends:
// where the chain is ({chain, seq}), then every patch in it, then each new one. A page that has no compiler
// (fut-run.wasm, web/live-patch-client.mjs) applies them all, in order. A publisher starts a new chain (seq 0) when
// it starts, or when the chain has grown long; the relay then drops the old one. With tier 2 on, a page says which
// functions run hot ({hot: [tier, numArgs]}, once each: the relay passes each on once a chain); the publisher
// compiles each one's tier 2 into the chain's next patch (tier: true), so every page runs the same code.
export function liveSourceService(config) {
  const subscriberTag = config.subscriberTag ?? "subscriber";
  const publicRelay = env => env[config.namespace].getByName(config.name, config.locationHint ? { locationHint: config.locationHint } : {});
  class LiveSource extends DurableObject {
    constructor(ctx, env) {
      super(ctx, env);
      ctx.setWebSocketAutoResponse(new WebSocketRequestResponsePair("ping", "pong"));
      this.previous = config.previous && ctx.id.equals(env[config.namespace].idFromName(config.previous));
      this.sql = ctx.storage.sql;
      this.sql.exec("CREATE TABLE IF NOT EXISTS source(path TEXT PRIMARY KEY, text TEXT NOT NULL)");
      this.sql.exec("CREATE TABLE IF NOT EXISTS patch(seq INTEGER PRIMARY KEY, bytes TEXT NOT NULL)");  // (base64)
      for (const c of ["tier INTEGER NOT NULL DEFAULT 0", "error TEXT NOT NULL DEFAULT ''"]) try { this.sql.exec("ALTER TABLE patch ADD COLUMN " + c); } catch {}  // (a relay made before them)
      this.hot = new Set();  // the hot functions passed on to the publisher, this chain
      this.chain = ctx.storage.kv.get("chain") ?? null, this.seq = ctx.storage.kv.get("seq") ?? -1;
      ctx.blockConcurrencyWhile(async () => {
        this.revision = ctx.storage.kv.get("revision");
        if (this.revision) {
          this.files = Object.fromEntries(this.sql.exec("SELECT path,text FROM source").raw());
        } else {
          if (this.previous || !config.previous) {
            const prior = config.seedBucket && await env[config.seedBucket].get(config.seedKey);
            this.files = prior ? await prior.json() : {};
          } else {
            // Seed once from the last committed public revision, then keep every
            // reconnect on the new relay. The old R2 seed can be much older.
            this.files = await env[config.namespace].getByName(config.previous).handoff();
          }
          ctx.storage.transactionSync(() => this.persist(this.files, this.files, crypto.randomUUID()));
        }
      });
    }

    persist(files, edits, revision) {
      for (const path of Object.keys(edits)) {
        if (path in files) this.sql.exec("INSERT OR REPLACE INTO source VALUES (?, ?)", path, files[path]);
        else this.sql.exec("DELETE FROM source WHERE path = ?", path);
      }
      this.ctx.storage.kv.put("revision", revision);
      this.revision = revision;
    }

    // A patch of the chain (fut: {chain, seq, bytes}), in the transaction that commits its save
    persistPatch({ chain, seq, bytes, tier, error }) {
      if (chain !== this.chain) this.sql.exec("DELETE FROM patch"), this.ctx.storage.kv.put("chain", chain), this.hot.clear();
      this.sql.exec("INSERT OR REPLACE INTO patch (seq, bytes, tier, error) VALUES (?, ?, ?, ?)", seq, bytes, tier ? 1 : 0, typeof error === "string" ? error.slice(0, 4000) : "");
      this.ctx.storage.kv.put("seq", seq);
      this.chain = chain, this.seq = seq;
    }

    handoff() {
      for (const ws of this.ctx.getWebSockets()) ws.close(1012, "Relay moved");
      return this.files;
    }

    fetch(request) {
      if (this.previous) return publicRelay(this.env).fetch(request);
      const path = new URL(request.url).pathname;
      if (path === "/live/sources.json") {
        const headers = { ETag: '"' + this.revision + '"', "Cache-Control": "no-store" };
        if (request.headers.get("If-None-Match") === headers.ETag) return new Response(null, { status: 304, headers });
        if (!this.files[config.entry]) return new Response(null, { status: 404 });
        return Response.json(this.files, { headers });
      }
      if (request.headers.get("Upgrade")?.toLowerCase() !== "websocket") return new Response(null, { status: 426 });
      const [client, server] = Object.values(new WebSocketPair());
      const where = this.chain ? { chain: this.chain, seq: this.seq } : null;
      if (path === "/live/patches") {
        this.ctx.acceptWebSocket(server, ["patches"]);
        server.send(JSON.stringify({ revision: this.revision, fut: where }));
        for (const [seq, bytes, tier, error] of this.sql.exec("SELECT seq,bytes,tier,error FROM patch ORDER BY seq").raw())
          server.send(JSON.stringify({ fut: { chain: this.chain, seq, bytes, ...(tier ? { tier: true } : {}), ...(error ? { error } : {}) } }));
        return new Response(null, { status: 101, webSocket: client });
      }
      this.ctx.acceptWebSocket(server, [path === "/live/publish" ? "publisher" : subscriberTag]);
      server.send(JSON.stringify({ files: this.files, revision: this.revision, ...(path === "/live/publish" ? { fut: where } : {}) }));
      return new Response(null, { status: 101, webSocket: client });
    }

    webSocketMessage(ws, message) {
      if (this.previous) return ws.close(1012, "Relay moved");
      if (this.ctx.getTags(ws).includes("patches") && typeof message === "string" && message.length < 200) {  // a page's hot function
        const { hot, chain } = JSON.parse(message);
        if (!Array.isArray(hot) || hot.length !== 2 || !hot.every((n) => Number.isInteger(n) && n >= 0 && n < 2 ** 32)) return ws.close(1008, "Invalid hot function");
        const key = hot.join(" ");
        if (chain !== this.chain || this.hot.has(key) || this.hot.size >= 100000) return;
        this.hot.add(key);
        for (const p of this.ctx.getWebSockets("publisher")) try { p.send(JSON.stringify({ hot, chain })); } catch {}
        return;
      }
      if (!this.ctx.getTags(ws).includes("publisher")) return ws.close(1008, "Read only");
      if (typeof message !== "string" || message.length > 1_000_000) return ws.close(1009, "Invalid update");
      const { base, patch, revision = crypto.randomUUID(), fut } = JSON.parse(message);
      if (typeof revision !== "string" || revision === base || !/^[0-9a-f-]{36}$/.test(revision)) return ws.close(1008, "Invalid revision");
      if (base !== this.revision) return ws.close(1008, "Reconnect for current revision");
      // The chain's next patch, or the first of a new chain
      if (fut !== undefined && (typeof fut?.chain !== "string" || !/^[0-9a-f-]{36}$/.test(fut.chain) || typeof fut.bytes !== "string" ||
          fut.seq !== (fut.chain === this.chain ? this.seq + 1 : 0))) return ws.close(1008, "Invalid patch: reconnect for the chain's place");
      const next = { ...this.files };
      apply(next, patch);
      if (!next[config.entry]) return ws.close(1008, "Missing entry point");
      // Forward the checked code immediately. Acknowledge the publisher only
      // after storage commits. A storage failure disconnects all sockets, forcing
      // both ends to resume from the last durable snapshot.
      const update = JSON.stringify({ base, patch, revision });
      for (const subscriber of this.ctx.getWebSockets(subscriberTag)) {
        try { subscriber.send(update); } catch { subscriber.close(); }
      }
      if (fut) {
        const compiled = JSON.stringify({ revision, fut });
        for (const subscriber of this.ctx.getWebSockets("patches")) {
          try { subscriber.send(compiled); } catch { subscriber.close(); }
        }
      }
      try {
        this.ctx.storage.transactionSync(() => (this.persist(next, patch, revision), fut && this.persistPatch(fut)));
        this.files = next;
      } catch {
        this.ctx.abort("Live source commit failed");
      }
      ws.send(JSON.stringify({ revision }));
    }

    webSocketClose(ws) { ws.close(); }
  }

  function fetch(request, env) {
    const url = new URL(request.url);
    const path = url.pathname;
    if (!["/live/sources.json", "/live/stream", "/live/patches", "/live/publish"].includes(path)) return null;
    if (request.method !== "GET") return new Response(null, { status: 405, headers: { Allow: "GET" } });
    if (path === "/live/publish") {
      const auth = request.headers.get("Authorization") || "";
      const enc = new TextEncoder();
      const expected = enc.encode("Bearer " + env[config.secret]);
      const got = enc.encode(auth);
      if (!env[config.secret] || got.length !== expected.length || !crypto.subtle.timingSafeEqual(got, expected)) {
        return new Response(null, { status: 403 });
      }
    }
    return publicRelay(env).fetch(request);
  }
  return { Durable: LiveSource, fetch };
}
