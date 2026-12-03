# Durable Workers

Build a hibernating WebSocket service from a Wika entry file:

```sh
wika worker build --durable Room --binding ROOMS examples/worker/room.wika build/room
cd build/room
npx wrangler dev
```

The generated Worker calls `route(request)` with the URL, method and headers. Return an instance name to forward the original request to that Durable Object, or return a regular Wika HTTP response. The generated Wrangler configuration creates a SQLite-backed namespace for the exported class.

The object receives `durable(event, host)` for each event:

| event.type | Fields | Result |
| --- | --- | --- |
| `init` | none | Ignored |
| `fetch` | method, url, origin, pathname, headers, query | An HTTP response or `cf.upgrade(host,tags,attachment)` |
| `message` | socket, message (text or list of bytes) | Ignored |
| `close` | socket, code, reason, wasClean | Ignored |
| `error` | socket, message | Ignored |
| `rpc` | method, arg | A value to return to the caller |
| `alarm`, `timer` | tag for timers | Ignored |
| `result` | context, value, error | Ignored |

Import `std/cloudflare` for SQL queries, synchronous KV storage, transactions, WebSockets and named-object RPC. `cf.sql(host,query,params)` returns a list of rows. Group related reads and writes in `cf.transaction(host,fn() { ... })`; its callback runs synchronously. `cf.rpc(host,"ROOMS",roomName,method,arg)` calls the other object's RPC handler and waits for its result. Scope each socket with tags, use `cf.sockets(host,tag)` for subscribers, and store per-socket state with `cf.attach` and `cf.attachment`. Socket handles and the host are opaque. After hibernation, Cloudflare preserves socket attachments and SQLite data; globals start fresh.

## Embedding a compiled Wika library

`wika worker build --library evaluate --root . src/policy.wika build/policy` builds a module exporting `openProgram()`. The build checks that the entry file defines `evaluate`. Each call to `openProgram()` creates an initialized, independent VM. Call a named top-level function through `program.applySync("evaluate",[argument])` for a synchronous decision, or `await program.apply("evaluate",[argument])` when Wika may wait for I/O. Synchronous calls can run inside a storage transaction and must finish before yielding. Choose a heap size with `--heap-mb`.

Wasm hosts can use `program.applySyncNumbers("evaluate", x, y)` for a fixed-arity top-level function with at most seven numeric arguments and a numeric result. Numbers cross directly and preserve negative zero. The call follows the same no-suspension and transaction rules as `applySync`.

The bundle has no Wika sources. The build compiles the program once and writes `patch.bin`, the compiled program as a patch, and each `openProgram()` applies it to a fresh VM instead of compiling. The generated `worker.js` imports precompiled Wasm modules for workerd. A browser or Node host can read the same artifacts with `readProgramBundle(baseURL, readBytes)` from the generated `runtime.js`. Cache the bundle, then call `openWorkerProgram(bundle)` for each independent stateful program.


## Serving concurrent requests

Compose multiple Durable classes and a Wika HTTP route with `writeWorkerEntry(bundleDirectory, descriptor)` from `web/worker-site.mjs`. Point Wrangler's main at `entry.js` in that private directory. The descriptor names the route `handler` and lists `objects` with their exported `className` and Wika `handler`. Each object has its own VM. Durable message, timer, alarm and RPC handlers on an object run serially. Use `cf.deferRpc(host,binding,name,method,arg,context)` to issue an RPC whose target may need to call back into this object. Its result arrives as a later event. `cf.schedule(host,ms,tag)` sets a short timer while the object is resident. Use `cf.alarmAt` for durable scheduling.

Set `requestActions: true` for an HTTP handler serving concurrent asynchronous requests. Each Wika invocation runs synchronously and returns an HTTP response or an operation. Return `{await:"body",limit:256,context:tag}` to read up to 256 bytes of UTF-8 text, or `{await:"rpc",binding,name,method,arg,context:tag}` to call another object. The Worker owns the I/O and calls the handler again with the original request fields plus `type:"result"`, `context`, `value` and `error`. Return `{forward:{binding,name,url,headers}}` to forward a GET, including a WebSocket upgrade. In a serial handler, `cf.body(event,limit)` reads bounded UTF-8 text directly.

For live source distribution, an optional `live` descriptor names a relay class, namespace, secret binding, singleton name and entry file. Its public stream sends an initial snapshot and then versioned text edits. Use `publishLiveSources({root,entry,url,token})` from `web/publish-live.mjs` for the local publisher. The relay stores committed files and revision in SQLite-backed Durable Object storage. Restrict the publisher secret to machines that may change the public program.

Pages without a compiler can follow compiled patches instead. Pass `patches: true` (and `heapMB`, 32 by default) to `publishLiveSources`: it compiles each save into a patch and sends it with the save's edits. The relay keeps the chain of patches since the publisher started, and `/live/patches` sends the chain, then each new patch. In the page, `followLivePatches({url, start, onError})` from `web/live-patch-client.mjs` replays the chain into a fresh instance from `start()` (`createWika` with `wika-run.wasm`, built from the publisher's sources, the same heap size and `noTier: true`), then applies each new patch as a reload. Every page runs the same code. A reload whose top level fails puts the page's data back and keeps the new code, so the next patch applies. A new chain, when the publisher restarts or its chain passes `chainLimit` bytes (8 MB), starts each page again. With `tier: true` on the publisher, pages run with tier 2 on (`noTier: false`, and `opts.hot` set to the `hot` that `start` receives). A page tells the relay which functions run hot. The publisher compiles each one's tier 2 once and adds it to the chain, so every page runs the same code. A patch travels as base64 inside a message, under the relay's 1 MB message limit. The sources stay the truth, so pages that compile sources keep following `/live/stream` as before. `tools/wasm-reloc/relay-check.mjs` runs the relay, a publisher and two pages in Node.

A page following live sources compiles them with the compiler it was deployed with. If they don't compile there at startup, as when they use a newer language feature, it runs its deployed sources and keeps following the stream. A later edit that compiles reloads normally.

## Live server

The Worker's own Wika program can change while it runs. Add `server: {loader, compatibilityDate}` to the `live` descriptor, a `worker_loaders` binding with that name, and a `binding` for each object in the Worker descriptor. Each Durable Object then supervises a facet: a Durable Object of the live server's current version, which the Worker Loader starts with a SQLite database of its own (`ctx.facets`). The supervisor keeps what must outlast a version: the hibernatable sockets, the alarm and the bindings. The program sees them through `std/cloudflare` as before. A new version aborts the facet and starts the new code on the same storage and sockets. Connected clients stay connected, and the program's memory starts again from its `init` event, as after an eviction. The HTTP route's turns also run in the current version, with the deployed Worker doing their I/O.

Pass `server: {main, args, program, compatibilityDate}` to `publishLiveSources` to publish the server too. On each save it builds `main` as `web/worker.mjs build` does with `args`, adds the facet entry `program.js` (`writeServerProgram(dir, program)`, where `program` is the Worker descriptor), and uploads it when it changed: files by content to the relay's bucket, then the manifest, which makes it the current version. The relay tells every registered supervisor. A server that doesn't compile publishes nothing. `liveServerPublisher(...).publish()` does one publish, for a deploy script. Until a version is published, each supervisor runs the deployed program on its own storage. The first version moves that storage into the facet, once. A version whose facet fails to start leaves the object on its previous version.
