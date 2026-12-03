// Cloudflare owns the request, storage and sockets. Wika receives opaque host handles and named events.
import { DurableObject, RpcTarget, WorkerEntrypoint } from "cloudflare:workers";
import { toResponse } from "./runtime.js";

class Host {
  constructor(ctx, env, deliver) { this.ctx = ctx; this.env = env; this.deliver = deliver; }
}

function requestEvent(request) {
  const url = new URL(request.url), query = Object.create(null);
  for (const [key, value] of url.searchParams) if (!Object.hasOwn(query, key)) query[key] = value;
  return { type: "fetch", request, method: request.method, url: request.url, origin: url.origin,
    pathname: url.pathname, query, headers: Object.fromEntries(request.headers) };
}
const response = value => value instanceof Response ? value : toResponse(value);

// A route's request actions: step(event) is one synchronous Wika turn; the I/O it asks for happens here, between turns.
async function runActions(step, event, host, io) {
  let action = await step(event);
  while (action?.await) {
    let value = null, error = null;
    try {
      if (action.await === "body") value = await io.body(event, action.limit);
      else if (action.await === "rpc") value = await io.rpc(host, action.binding, action.name, action.method, action.arg);
      else throw new Error("Unknown request action: " + action.await);
    } catch (cause) { error = String(cause?.message ?? cause); }
    action = await step({ ...event, type: "result", context: action.context, value, error });
  }
  if (action?.forward) {
    const { binding, name, url, headers } = action.forward;
    return io.forward(host, binding, name, url, headers);
  }
  return response(action);
}

// An ordinary async entry serializes calls to its VM. A route that returns request actions runs
// only synchronous Wika turns. The originating fetch owns its own pending I/O and continuation.
export function workerHandler(openProgram, handler = "route", io = null) {
  let program;
  return async function fetch(request, env) {
    const wika = await (program ??= openProgram().catch(error => { program = null; throw error; }));
    const event = requestEvent(request), host = new Host(null, env, null);
    if (!io) return response(await wika.apply(handler, [event, host]));
    return runActions(e => wika.applySync(handler, [e, host]), event, host, io);
  };
}

export function durableClass(openProgram, handler = "durable") {
  return class extends DurableObject {
    #host;
    #program;
    constructor(ctx, env) {
      super(ctx, env);
      this.#host = new Host(ctx, env, event => this.#event(event));
      this.#program = openProgram().then(async program => {
        await program.apply(handler, [{ type: "init" }, this.#host]);
        return program;
      });
      ctx.blockConcurrencyWhile(() => this.#program);
    }

    async #event(event) {
      const program = await this.#program;
      return program.apply(handler, [event, this.#host]);
    }

    async fetch(request) { return response(await this.#event(requestEvent(request))); }
    invoke(method, arg) { return this.#event({ type: "rpc", method, arg }); }
    alarm() { return this.#event({ type: "alarm" }); }

    webSocketMessage(socket, message) {
      return this.#event({ type: "message", socket, message: messageOf(message) });
    }

    async webSocketClose(socket, code, reason, wasClean) {
      try { await this.#event({ type: "close", socket, code, reason, wasClean }); }
      finally { closeSocket(socket, code, reason); }
    }

    webSocketError(socket, error) {
      return this.#event({ type: "error", socket, message: String(error?.message ?? error) });
    }
  };
}
const messageOf = message => typeof message === "string" ? message : Array.from(new Uint8Array(message));
function closeSocket(socket, code, reason) {
  if (socket.readyState !== WebSocket.CLOSED) {
    if (code === 1000 || code >= 3000 && code <= 4999) socket.close(code, reason);
    else socket.close();
  }
}

// ---- A live server: the program's code changes while the Worker runs (live-source-worker.mjs) ----
// The deployed Worker's Durable Object is a supervisor. It runs the program as a facet: a Durable Object of the live
// server's current version, which the Worker Loader starts (ctx.facets), with a SQLite database of its own. The
// supervisor keeps what has to outlast a version: the sockets (hibernatable; each attachment holds the socket's id),
// the alarm and the bindings. A new version aborts the facet and starts the new code on the same storage and
// sockets; the program's memory starts again from its init event, as after an eviction. Until the first version
// (when none has been published) the supervisor runs the deployed program itself, on its own storage, which the
// first facet takes over, once.
const ID = "\0id";  // a socket attachment's id (no wika value has the key)
const RESTART = "wika: start the facet again";
const restartable = error => String(error?.message ?? error).includes(RESTART);

class Link extends RpcTarget {  // what a facet calls on its supervisor
  #apply; #env;
  constructor(apply, env) { super(); this.#apply = apply; this.#env = env; }
  batch(ops) { this.#apply(ops); }
  rpc(binding, name, method, arg) { return this.#env[binding].getByName(name).invoke(method, arg); }
}

// live: liveSourceService(...).server. binding: this class's Durable Object namespace in the Worker's env (the relay
// tells each supervisor about a new version through it). className: the facet's class in the live server's code.
export function liveDurableClass(openProgram, handler, { live, binding, className }) {
  return class extends DurableObject {
    #version = null;   // the live server's version this object runs (null: the deployed program)
    #starting = null;  // the facet, once started
    #local = null;     // the deployed program ({host, program}), before the first version
    #ids = new Map();  // socket id -> socket
    #clients = new Map();  // socket id -> the client end of a socket the facet accepted, until fetch returns it
    constructor(ctx, env) {
      super(ctx, env);
      ctx.blockConcurrencyWhile(async () => {
        this.#version = ctx.storage.kv.get("wika:server") ?? null;
        const known = this.#version;
        if (!known) this.#version = await live.version(env).catch(() => null);
        if (binding && !ctx.storage.kv.get("wika:registered")) {
          try { await live.register(env, binding, ctx.id.toString()), ctx.storage.kv.put("wika:registered", true); }
          catch (e) { console.error("wika: registering with the live relay: " + (e?.message ?? e)); }
        }
        if (this.#version) await this.#start().catch(e => this.#fallBack(e));
        else this.#runLocal();
        // A version published while this object was away
        if (known) ctx.waitUntil(live.version(env).then(v => this.liveServer(v)).catch(() => {}));
      });
    }

    // The relay: the live server has a new version
    async liveServer(version) {
      if (!version || version === this.#version || version === this.ctx.storage.kv.get("wika:failed")) return;
      const previous = this.#version;
      await this.ctx.blockConcurrencyWhile(async () => {
        this.#stopFacet(), (this.#version = version);
        try { await this.#start(); } catch (e) {
          console.error(`wika: live server ${version} did not start: ${e?.stack ?? e}`);
          this.ctx.storage.kv.put("wika:failed", version);
          this.#stopFacet(), (this.#version = previous);
          if (previous) await this.#start().catch(e => this.#fallBack(e));
        }
      });
    }

    #fallBack(error) {  // no version starts: the deployed program, if the storage is still its own
      console.error(`wika: live server ${this.#version} did not start: ${error?.stack ?? error}`);
      this.#stopFacet();
      if (!this.ctx.storage.kv.get("wika:moved")) (this.#version = null), this.#runLocal();
    }

    #stopFacet() {
      if (this.#starting) this.ctx.facets.abort("program", new Error(RESTART));
      this.#starting = null;
    }

    #runLocal() {
      const host = new Host(this.ctx, this.env, event => this.#local?.host === host ? this.#localEvent(event) : undefined);
      const program = openProgram().then(async p => (await p.apply(handler, [{ type: "init" }, host]), p));
      this.#local = { host, program };
      return program;
    }
    async #localEvent(event) {
      const { host, program } = this.#local;
      return (await program).apply(handler, [event, host]);
    }

    #start() {
      return this.#starting ??= (async () => {
        const version = this.#version;
        const facet = this.ctx.facets.get("program", () => ({ class: live.worker(this.env, version).getDurableObjectClass(className) }));
        this.#local = null;  // (the deployed program's own events, its timers', go nowhere now)
        if (!this.ctx.storage.kv.get("wika:moved")) await this.#move(facet);
        await facet.start(new Link(ops => this.#apply(ops), this.env), this.#socketList());
        this.ctx.storage.kv.put("wika:server", version);
        return facet;
      })().catch(e => { this.#starting = null; throw e; });
    }

    // The deployed program's storage, into the first facet's (once)
    async #move(facet) {
      const sql = this.ctx.storage.sql;
      const schema = sql.exec("SELECT type, name, tbl_name, sql FROM sqlite_master WHERE sql IS NOT NULL").toArray()
        .filter(r => !/^(_cf_|sqlite_)/i.test(r.tbl_name));
      for (const t of schema.filter(r => r.type === "table")) {
        await facet.importState({ create: t.sql });
        const rows = [...sql.exec(`SELECT * FROM "${t.name.replaceAll('"', '""')}"`).raw()];
        for (let i = 0; i < rows.length; i += 500) await facet.importState({ table: t.name, rows: rows.slice(i, i + 500) });
      }
      for (const t of schema.filter(r => r.type === "index")) await facet.importState({ index: t.sql });
      const kv = [...await this.ctx.storage.list()].filter(([k]) => !k.startsWith("wika:"));
      for (let i = 0; i < kv.length; i += 500) await facet.importState({ kv: kv.slice(i, i + 500) });
      this.ctx.storage.kv.put("wika:moved", true);
    }

    // The sockets as the facet sees them: each one's id, tags and attachment
    #socketList() {
      return this.ctx.getWebSockets().filter(ws => ws.readyState === WebSocket.OPEN)
        .map(ws => ({ id: this.#idOf(ws), tags: this.ctx.getTags(ws), attachment: ws.deserializeAttachment()?.value ?? null }));
    }
    #idOf(ws) {
      let a = ws.deserializeAttachment();
      if (!(a && typeof a === "object" && ID in a)) ws.serializeAttachment(a = { [ID]: crypto.randomUUID(), value: a ?? null });
      this.#ids.set(a[ID], ws);
      return a[ID];
    }
    #socket(id) {
      let ws = this.#ids.get(id);
      if (!ws) for (const w of this.ctx.getWebSockets()) if (w.deserializeAttachment()?.[ID] === id) this.#ids.set(id, ws = w);
      return ws;
    }

    // What the facet did to the sockets and the alarm, in order
    #apply(ops) {
      for (const op of ops) {
        try {
          const [kind, id, a, b] = op;
          if (kind === "accept") {
            const [client, server] = Object.values(new WebSocketPair());
            this.ctx.acceptWebSocket(server, a);
            server.serializeAttachment({ [ID]: id, value: b ?? null });
            this.#ids.set(id, server), this.#clients.set(id, { client, at: Date.now() });
          } else if (kind === "autoReply") this.ctx.setWebSocketAutoResponse(new WebSocketRequestResponsePair(id, a));
          else if (kind === "alarm") this.ctx.storage.setAlarm(id);
          else {
            const ws = this.#socket(id);
            if (!ws) continue;
            if (kind === "send") ws.send(a);
            else if (kind === "attach") ws.serializeAttachment({ [ID]: id, value: a ?? null });
            else if (kind === "close" && ws.readyState < WebSocket.CLOSING) ws.close(a, b);
          }
        } catch (e) { console.error(`wika: a facet's ${op[0]}: ${e?.message ?? e}`); }
      }
    }

    // An event: the deployed program's, or the facet's (started again once if its version changed meanwhile)
    async #event(local, remote) {
      for (let tries = 0; ; tries++) {
        if (this.#local) return local(this.#local.host);
        try { return await remote(await this.#start()); }
        catch (e) {
          if (tries > 1 || !restartable(e)) throw e;
          this.#starting = null;
        }
      }
    }

    async fetch(request) {
      const result = await this.#event(
        async host => (await this.#local.program).apply(handler, [requestEvent(request), host]),
        facet => facet.handle(request.clone()));
      for (const [id, { client, at }] of this.#clients) if (Date.now() - at > 60000) this.#clients.delete(id), client.close();
      if (result?.upgrade) {
        const accepted = this.#clients.get(result.upgrade);
        this.#clients.delete(result.upgrade);
        return accepted ? new Response(null, { status: 101, webSocket: accepted.client }) : new Response(null, { status: 500 });
      }
      return response(result);
    }
    invoke(method, arg) {
      return this.#event(async host => (await this.#local.program).apply(handler, [{ type: "rpc", method, arg }, host]),
        facet => facet.invoke(method, arg));
    }
    alarm() {
      return this.#event(async host => (await this.#local.program).apply(handler, [{ type: "alarm" }, host]),
        facet => facet.alarm());
    }
    webSocketMessage(socket, message) {
      message = messageOf(message);
      return this.#event(async host => (await this.#local.program).apply(handler, [{ type: "message", socket, message }, host]),
        facet => facet.message(this.#idOf(socket), message));
    }
    async webSocketClose(socket, code, reason, wasClean) {
      const id = this.#local ? null : this.#idOf(socket);
      try {
        await this.#event(async host => (await this.#local.program).apply(handler, [{ type: "close", socket, code, reason, wasClean }, host]),
          facet => facet.closed(id ?? this.#idOf(socket), code, reason, wasClean));
      } finally { closeSocket(socket, code, reason), id && this.#ids.delete(id); }
    }
    webSocketError(socket, error) {
      const message = String(error?.message ?? error);
      return this.#event(async host => (await this.#local.program).apply(handler, [{ type: "error", socket, message }, host]),
        facet => facet.failed(this.#idOf(socket), message));
    }
  };
}

// The live route: the deployed Worker does the route's I/O, and each turn runs in the live server's code
export function liveWorkerHandler(openProgram, handler, io, live) {
  const local = workerHandler(openProgram, handler, io);
  return async function fetch(request, env) {
    const version = await live.current(env).catch(() => null);
    if (!version) return local(request, env);
    const route = live.worker(env, version).getEntrypoint("Route");
    // (an event crosses to the live code without its request, and with a plain query: RPC copies only plain objects)
    return runActions(e => route.step({ ...e, request: undefined, query: { ...e.query } }), requestEvent(request), new Host(null, env, null), io);
  };
}

// ---- In the live server's code (program.js, worker-site.mjs writeServerProgram) ----

class Outbox {  // what the program does to its supervisor's sockets, sent in order: a batch each turn
  ops = []; link = null; sent = Promise.resolve(); #queued = false;
  push(op) {
    this.ops.push(op);
    if (!this.#queued) (this.#queued = true), queueMicrotask(() => { this.#queued = false; this.flush(); });
  }
  flush() {  // (resolves once the supervisor has done all of it)
    if (this.ops.length && this.link) {
      const ops = this.ops;
      this.ops = [];
      this.sent = this.link.batch(ops).catch(e => console.error("wika: sending to the supervisor: " + (e?.message ?? e)));
    }
    return this.sent;
  }
}

class FacetSocket {  // a supervisor's socket, as std/cloudflare's bindings use it
  constructor(out, id, tags, attachment) { this.out = out, (this.id = id), (this.tags = tags), (this.attachment = attachment), (this.readyState = WebSocket.OPEN); }
  send(data) {
    if (this.readyState !== WebSocket.OPEN) throw new Error("WebSocket is not open");
    this.out.push(["send", this.id, data]);
  }
  close(code, reason) {
    if (this.readyState >= WebSocket.CLOSING) return;
    this.readyState = WebSocket.CLOSING;
    this.out.push(["close", this.id, code, reason]);
  }
  serializeAttachment(value) { this.attachment = value, this.out.push(["attach", this.id, value]); }
  deserializeAttachment() { return this.attachment; }
}

export function facetClass(openProgram, handler) {
  return class extends DurableObject {
    #out = new Outbox();
    #sockets = new Map();
    #host = null;
    #program = null;

    // The supervisor starts each facet (link: its Link; sockets: [{id, tags, attachment}])
    async start(link, sockets) {
      const out = this.#out;
      out.link = link.dup?.() ?? link;
      for (const s of sockets) this.#sockets.set(s.id, new FacetSocket(out, s.id, s.tags, s.attachment));
      const env = new Proxy({}, { get: (_, binding) => typeof binding !== "string" ? undefined : {
        getByName: name => ({ invoke: (method, arg) => out.link.rpc(binding, name, method, arg) }),
      } });
      const host = new Host(this.ctx, env, event => this.#event(event)
        .catch(e => console.error("wika: " + (e?.stack ?? e))).finally(() => out.flush()));
      host.supervisor = {
        upgrade: (tags, attachment) => {
          const id = crypto.randomUUID();
          this.#sockets.set(id, new FacetSocket(out, id, tags, attachment));
          out.push(["accept", id, tags, attachment]);
          return new Response(null, { status: 204, headers: { "x-wika-socket": id } });
        },
        sockets: tag => [...this.#sockets.values()].filter(s => s.readyState === WebSocket.OPEN && (tag == null || s.tags.includes(tag))),
        autoReply: (request, reply) => out.push(["autoReply", request, reply]),
        alarmAt: at => out.push(["alarm", at]),
      };
      this.#host = host;
      this.#program = openProgram();
      await this.#event({ type: "init" });
      await out.flush();
    }

    async #event(event) {
      if (!this.#program) throw new Error(RESTART + " (it has not started)");
      return (await this.#program).apply(handler, [event, this.#host]);
    }
    async #settle(value) { await this.#out.flush(); return value; }
    #socket(id) {
      let s = this.#sockets.get(id);
      if (!s) this.#sockets.set(id, s = new FacetSocket(this.#out, id, [], null));
      return s;
    }

    async handle(request) {
      const res = response(await this.#event(requestEvent(request)));
      await this.#out.flush();
      const id = res.headers.get("x-wika-socket");
      return id ? { upgrade: id } : res;
    }
    async invoke(method, arg) { return this.#settle(await this.#event({ type: "rpc", method, arg })); }
    async alarm() { await this.#event({ type: "alarm" }); return this.#settle(); }
    async message(id, message) { await this.#event({ type: "message", socket: this.#socket(id), message }); return this.#settle(); }
    async closed(id, code, reason, wasClean) {
      const socket = this.#socket(id);
      socket.readyState = WebSocket.CLOSED;
      try { await this.#event({ type: "close", socket, code, reason, wasClean }); }
      finally { this.#sockets.delete(id); await this.#settle(); }
    }
    async failed(id, message) {
      const socket = this.#socket(id);
      socket.readyState = WebSocket.CLOSED;
      try { await this.#event({ type: "error", socket, message }); }
      finally { this.#sockets.delete(id); await this.#settle(); }
    }

    // The deployed program's storage (liveDurableClass #move), before the first start
    importState({ create, index, table, rows, kv }) {
      const sql = this.ctx.storage.sql;
      this.ctx.storage.transactionSync(() => {
        if (create) sql.exec(create.replace(/^CREATE TABLE (IF NOT EXISTS )?/i, "CREATE TABLE IF NOT EXISTS "));
        if (index) sql.exec(index.replace(/^CREATE (UNIQUE )?INDEX (IF NOT EXISTS )?/i, (_, u) => `CREATE ${u ?? ""}INDEX IF NOT EXISTS `));
        const q = `"${(table ?? "").replaceAll('"', '""')}"`;
        for (const row of rows ?? []) sql.exec(`INSERT OR REPLACE INTO ${q} VALUES (${row.map(() => "?").join(",")})`, ...row);
        for (const [k, v] of kv ?? []) this.ctx.storage.kv.put(k, v);
      });
    }
  };
}

// The live route's turns, in the live server's code
export function routeEntrypoint(openProgram, handler) {
  let program;
  return class extends WorkerEntrypoint {
    async step(event) {
      const wika = await (program ??= openProgram().catch(error => { program = null; throw error; }));
      return wika.applySync(handler, [{ ...event, query: Object.assign(Object.create(null), event.query) }, new Host(null, null, null)]);
    }
  };
}
