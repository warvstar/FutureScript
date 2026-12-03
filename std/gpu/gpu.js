// std/gpu in the browser: the flat API of wikagpu.cpp (the native library, over Dawn) over the browser's WebGPU, with
// the same semantics. Handles are numbers into one table, never reused, so a released or foreign handle is an error,
// not a crash. Every call that can fail returns 0 (handles) or -1 (counts) and leaves a message for fg_error().
// What WebGPU does asynchronously (the adapter and device, mapping a buffer, a shader's messages, error scopes) the
// calls await: a Promise from an extern suspends the wika code calling it (JSPI; in the threads build the page awaits
// it while the worker waits), so each is synchronous for wika. Calls that return nothing (fg_write, fg_draw, ...)
// don't wait for their error scopes: fg_error() does, so gpu.wika's check right after each still names its error.
//
// wika.pkg declares it main (`js gpu ./gpu.js main`): in the threads build it runs on the page's thread, which has the
// window's canvas. A ptr argument is an address in wika's memory (shared memory in the threads build, which the page
// sees too); wika.js and browser.js put that memory, and the page's window (screen), in `wika` below.
//
// The window: fg_open takes the page's window (screen.take: a canvas of our own in place of the pixel buffer's, input
// wired the same) and draws each frame into a texture of its own, copied to the canvas when wika's present() shows it
// (or the next fg_frame or fg_present), all in one task. Drawing straight into the canvas's texture would break when
// a frame's awaits (fg_error) let the page present it, and expire it, between two draws. The surface format is the
// browser's preferred one, a plain 8-bit (not sRGB) format as natively, so shaders' colors look the same.
export const wika = {};  // filled in by the host (wika.js / browser.js): {memory: WebAssembly.Memory, screen}

const VERTEX = 32, INDEX = 16, UNIFORM = 64, STORAGE = 128, INDIRECT = 256, COPY_SRC = 4, COPY_DST = 8, MAP_READ = 1, QUERY_RESOLVE = 512;  // GPUBufferUsage
const RENDER_ATTACHMENT = 16, TEX_COPY_SRC = 1, TEX_COPY_DST = 2, TEXTURE_BINDING = 4;  // GPUTextureUsage

// ---- errors
let err = "", notes = "";
const inflight = new Set();  // error scopes of calls that returned before they settled
const fail = (m) => ((err = m), false);
const note = (m) => (notes += (notes ? "\n" : "") + m);
const message = (e) => String(e?.message ?? e).replace(/[\n ]+$/, "");

// ---- the registry
const CTX = 1, BUFFER = 2, SHADER = 3, COMPUTE = 4, RENDER = 5, BIND = 6, LAYOUT = 7, TEXTURE = 8, SAMPLER = 9;
const kindNames = ["", "context", "buffer", "shader", "compute pipeline", "render pipeline", "bind group", "bind group layout", "texture", "sampler"];
const objs = new Map();  // handle -> {kind, g (its context's handle), p (the WebGPU object, or a context), size}
let nextId = 1, windowCtx = 0;
function add(kind, g, p, size = 0) {
  const h = nextId++;
  objs.set(h, { kind, g: kind == CTX ? h : g, p, size });
  return h;
}
function ctx(g) {
  const o = objs.get(g);
  if (!o || o.kind != CTX) return fail("not an open GPU context (released, or never opened)"), null;
  return o.p;
}
function get(g, h, k, k2 = 0) {  // h must be a live k (or k2) of context g
  const o = objs.get(h), want = kindNames[k] + (k2 ? " or " + kindNames[k2] : "");
  if (!o) return fail(`not a ${want} (${h > 0 && h < nextId ? "released" : "no such handle"})`), null;
  if (o.kind != k && o.kind != k2) return fail(`expected a ${want}, got a ${kindNames[o.kind]}`), null;
  if (o.g != g) return fail(`this ${kindNames[o.kind]} belongs to another GPU context`), null;
  return o;
}
function releaseObj(o) {
  if (o.kind == BUFFER) o.p.destroy();
  if (o.kind == TEXTURE) o.p.t.destroy();
}
// "12 0 15": handles (0: none), each a live k of context g; their objects (null for none), or null and the error
function handles(g, s, k, what) {
  const out = [];
  for (const w of (s ?? "").split(" ").filter(Boolean)) {
    const h = Number(w);
    if (!Number.isInteger(h)) return fail(`${what}: "${s}" is not a list of handles`), null;
    if (h == 0) { out.push(null); continue; }
    const o = get(g, h, k);
    if (!o) return fail(`${what}: ${out.length}: ${err}`), null;
    out.push(o.p);
  }
  return out;
}
// a pipeline's layout of its groups' layouts (handles), or "auto" (none given); null and the error if one is wrong
// The uniform buffer standing in for immediates (a pipeline's "u<bytes>"): a slot of 256 bytes for each draw of a pass,
// bound at its slot's dynamic offset
const IMM_UNIFORM = 256;
function immRing(c, slots) {
  c.immLayout ??= c.dev.createBindGroupLayout({ entries: [{ binding: 0, visibility: 1 | 2 | 4, buffer: { type: "uniform", hasDynamicOffset: true } }] });
  if (c.immSlots >= slots) return;
  c.immSlots = Math.max(slots, 2 * (c.immSlots || 32));
  c.immBuf = c.dev.createBuffer({ size: c.immSlots * IMM_UNIFORM, usage: UNIFORM | COPY_DST });
  c.immBind = c.dev.createBindGroup({ layout: c.immLayout, entries: [{ binding: 0, resource: { buffer: c.immBuf, size: IMM_UNIFORM } }] });
}
// A pipeline's layout: its groups' layouts (handles), then "i<bytes>" for immediates the device's, or "u<bytes>" for
// immediates in a uniform bound after them; "auto" if none given. o gets its immediates (imm, immUniform).
function pipelineLayout(c, g, layouts, what, o) {
  let hs = layouts ?? "", imm = 0, uniform = false;
  const at = hs.search(/[iu]/);
  if (at >= 0) {
    uniform = hs[at] == "u", (imm = parseInt(hs.slice(at + 1), 10)), (hs = hs.slice(0, at));
    const most = uniform ? IMM_UNIFORM : c.immMax;
    if (!(imm > 0 && imm % 4 == 0 && imm <= most)) return fail(`${what}: immediates of ${imm} bytes: a multiple of 4, at most ${most}`), null;
    if (uniform) immRing(c, 1);
  }
  o.imm = imm, (o.immUniform = uniform);
  const ls = handles(g, hs, LAYOUT, what);
  if (!ls) return null;
  if (!ls.length && !imm) return "auto";
  const i = ls.indexOf(null);
  if (i >= 0) return fail(`${what}: group ${i} has no layout`), null;
  o.immGroup = ls.length;
  if (uniform) ls.push(c.immLayout);
  return c.dev.createPipelineLayout(uniform || !imm ? { bindGroupLayouts: ls } : { bindGroupLayouts: ls, immediateSize: imm });
}

// ---- wika's memory: a ptr is an address in it, good for the call
function memory(what) {
  if (!wika.memory) throw new Error(`${what}: this host doesn't give JavaScript modules wika's memory`);
  return wika.memory.buffer;
}
function bytesAt(p, n, what) {  // a copy where WebGPU may not take a view of it (shared memory)
  const b = memory(what), v = new Uint8Array(b, p, n);
  return b instanceof ArrayBuffer ? v : v.slice();
}

// ---- error scopes: f's first error ("" if none), a JS exception (a malformed descriptor) included
function scope(c, f) {
  c.dev.pushErrorScope("internal"), c.dev.pushErrorScope("out-of-memory"), c.dev.pushErrorScope("validation");
  let thrown = "";
  try { f(); } catch (e) { thrown = message(e) || "GPU error"; }
  const pops = [0, 1, 2].map(() => c.dev.popErrorScope().then((e) => (e ? message(e) || "GPU error" : ""), (e) => "error scope: " + message(e)));
  return Promise.all(pops).then((ms) => thrown || ms.find((m) => m) || "");
}
async function scoped(c, f) {  // true, or false and the error
  const m = await scope(c, f);
  return m ? fail(m) : true;
}
function later(c, f, failed) {  // f, its error left for fg_error (failed(): what to undo if it made one); a Promise of it
  const p = scope(c, f).then((m) => (m && (fail(m), failed?.()), m));
  return inflight.add(p), p.finally(() => inflight.delete(p)), p;
}
// what wika --profile counts per frame (wikagpu.cpp's counters, the same names), through wika.count when the host has it
const tally = (name, n) => wika.count?.(name, n);
function submit(c, enc) { tally("gpu.submits", 1), c.queue.submit([enc.finish()]); }
// wika --profile, where the device has timestamp-query: each pass's GPU time, counted as gpu.passes and gpu.passUs in
// the frame its times come back in (a frame or two late). The browser rounds them (Chrome: to 100 us, unless its
// developer features are on), so a short pass may read 0; natively (wikagpu.cpp) they are exact and per pipeline.
const STAMPS = 256;
function stampFor(c) {  // a pass's timestampWrites, or undefined
  const s = c.stamps;
  if (!s) return undefined;
  if (s.n == STAMPS) stampsFlush(c);
  const i = s.n++;
  return { querySet: s.qs, beginningOfPassWriteIndex: 2 * i, endOfPassWriteIndex: 2 * i + 1 };
}
function stampsFlush(c) {  // the passes so far resolved, read back without waiting, then counted
  const s = c.stamps;
  if (!s?.n) return;
  // (the query set and resolve buffer are used again at once: the queue resolves these before later passes write)
  const n = s.n, read = s.free.pop() || c.dev.createBuffer({ size: STAMPS * 16, usage: MAP_READ | COPY_DST }), enc = c.dev.createCommandEncoder();
  enc.resolveQuerySet(s.qs, 0, 2 * n, s.resolve, 0), enc.copyBufferToBuffer(s.resolve, 0, read, 0, n * 16);
  c.queue.submit([enc.finish()]), (s.n = 0);
  read.mapAsync(1, 0, n * 16).then(() => {
    const t = new BigUint64Array(read.getMappedRange(0, n * 16));
    let us = 0;
    for (let i = 0; i < n; i++) if (t[2 * i + 1] >= t[2 * i]) us += Number(t[2 * i + 1] - t[2 * i]) / 1000;
    tally("gpu.passes", n), tally("gpu.passUs", Math.round(us));
    read.unmap(), s.free.push(read);
  }, () => read.destroy());
}
async function mapRead(st) {  // (a readback: the CPU waits for the GPU's work so far)
  const t0 = performance.now();
  tally("gpu.readbacks", 1);
  try { await st.mapAsync(1 /* GPUMapMode.READ */); return true; } catch (e) { return fail("mapping for reading failed: " + message(e)); }
  finally { tally("gpu.readWaitUs", Math.round((performance.now() - t0) * 1000)); }
}
const staging = (c, size) => c.dev.createBuffer({ size, usage: MAP_READ | COPY_DST });

// ---- frames
function target(c, w, h) {  // the texture frames are drawn into: headless, the picture; a window, copied to its canvas
  if (c.target && c.w == w && c.h == h) return;
  c.target?.destroy(), c.depth?.destroy();
  c.w = w, c.h = h;
  c.target = c.dev.createTexture({ size: [w, h], format: c.format, usage: RENDER_ATTACHMENT | TEX_COPY_SRC | TEX_COPY_DST | TEXTURE_BINDING });
  c.view = c.target.createView();
  c.depth = c.dev.createTexture({ size: [w, h], format: "depth24plus", usage: RENDER_ATTACHMENT });  // pipelines made with depth test it
  c.depthView = c.depth.createView();
}
// one render pass of draws ([pipeline, bind, vertices, count, its pipeline, immediates, args, argsAt]: args a buffer of
// the count, instances, first vertex and instance), submitted: into the frame, or t (fg_frameto's textures)
function pass(c, draws, load, t = null) {
  const slots = draws.filter((d) => d[4]?.immUniform).length;  // the immediates of those whose are a uniform: a slot each
  let slot = 0, ring = null;
  if (slots) {
    immRing(c, slots), (ring = new Uint8Array(slots * IMM_UNIFORM));
    for (const d of draws) if (d[4]?.immUniform) ring.set(d[5], slot++ * IMM_UNIFORM);
    c.queue.writeBuffer(c.immBuf, 0, ring), (slot = 0);
  }
  const enc = c.dev.createCommandEncoder();
  const p = enc.beginRenderPass({
    colorAttachments: (t ? t.colors : [c.view]).map((view, i) => ({ view, loadOp: load, storeOp: "store", clearValue: !t ? c.clear : t.uint[i] ? ZERO : t.clear })),
    depthStencilAttachment: { view: t ? t.depth : c.depthView, depthLoadOp: load, depthStoreOp: "store", depthClearValue: 1 },
    timestampWrites: draws.length ? stampFor(c) : undefined,
  });
  for (const [pipe, binds, vbuf, count, o, imm, args, argsAt] of draws) {
    p.setPipeline(pipe);
    binds.forEach((b, i) => b && p.setBindGroup(i, b));
    if (o?.immUniform) p.setBindGroup(o.immGroup, c.immBind, [slot++ * IMM_UNIFORM]);
    else if (o?.imm) p.setImmediates(0, imm);
    if (vbuf) p.setVertexBuffer(0, vbuf);
    if (args) p.drawIndirect(args, argsAt);
    else p.draw(count);
  }
  p.end(), submit(c, enc);
}
// A frame's draws wait in c.batch and go as one render pass (the frame's first clears it) when something that must
// follow them comes: a write, a dispatch, a read, a release, the frame's end. A pass for each draw, each with its own
// error scopes, costs a phone much of its frame.
function flush(c) {  // a Promise of the pass's error, or null if no draws were waiting
  if (!c?.batch?.length) return null;
  if (c.onTex) {  // (fg_frameto cleared them)
    const draws = c.batch, t = c.onTex;
    return (c.batch = []), later(c, () => pass(c, draws, "load", t));
  }
  const draws = c.batch, first = !c.cleared;
  c.batch = [], (c.cleared = true);
  return later(c, () => pass(c, draws, first ? "clear" : "load"), () => first && c.frame && (c.cleared = false));  // (it didn't clear)
}
function clearFrame(c) {  // the frame's waiting draws; a frame with none still clears. A Promise of the error, if it drew
  const tex = c.onTex ? flush(c) : null;  // (draws into textures waiting: the frame's went before them)
  if (!c.frame) return tex;
  if (c.batch?.length) return flush(c);
  if (c.cleared) return tex;
  const p = later(c, () => pass(c, [], "clear"));
  c.cleared = true;
  return tex ? Promise.all([tex, p]).then(([a, b]) => a || b) : p;
}
function endFrame(c) {  // a window's: the frame to its canvas, which the page shows at its next rendering
  if (!c.frame || c.headless) return;
  flush(c), (c.onTex = null);  // (draws into textures go first)
  clearFrame(c);
  later(c, () => {
    const tex = c.context.getCurrentTexture(), enc = c.dev.createCommandEncoder();
    enc.copyTextureToTexture({ texture: c.target }, { texture: tex }, [Math.min(c.w, tex.width), Math.min(c.h, tex.height)]);
    submit(c, enc);
  });
  c.frame = false;
}

// ---- opening and closing
function closeCtx(c) {
  if (c.screen) c.screen.give();
  c.target?.destroy();
  c.context?.unconfigure();
  c.closed = true, c.dev?.destroy();
}
async function openDevice(c) {
  const gpu = globalThis.navigator?.gpu;
  if (!gpu) {
    return fail("WebGPU isn't available here: " + (globalThis.document ? "this browser has no navigator.gpu (Chrome 113+ on a page from localhost or https, or a browser with WebGPU turned on)"
      : "it needs a browser (wika serve, then open the page), or the native build"));
  }
  if (!c.headless && !wika.screen) return fail("this page has no window for the GPU to draw (wika.js's screen option)");
  const adapter = await gpu.requestAdapter({ powerPreference: "high-performance" }).catch(() => null);
  if (!adapter) return fail("no GPU adapter");
  const limits = {};  // all the adapter offers (big storage buffers for compute)
  for (const k in adapter.limits) if (typeof adapter.limits[k] == "number") limits[k] = adapter.limits[k];
  const requiredFeatures = ["shader-f16", "subgroups"].filter((f) => adapter.features.has(f));  // what gpu fns may use
  if (adapter.features.has("timestamp-query") && wika.count?.("gpu.submits", 0)) requiredFeatures.push("timestamp-query");  // (wika --profile)
  let dev = await adapter.requestDevice({ requiredLimits: limits, requiredFeatures }).catch(() => null);
  if (!dev) dev = await adapter.requestDevice({ requiredFeatures }).catch(() => null);
  if (!dev) dev = await adapter.requestDevice().catch((e) => fail("could not open the GPU device: " + message(e)) && null);
  if (!dev) return false;
  c.dev = dev, c.queue = dev.queue;
  c.f16 = dev.features.has("shader-f16");
  if (dev.features.has("timestamp-query"))
    c.stamps = { qs: dev.createQuerySet({ type: "timestamp", count: 2 * STAMPS }), resolve: dev.createBuffer({ size: STAMPS * 16, usage: QUERY_RESOLVE | COPY_SRC }), n: 0, free: [] };
  if (dev.features.has("subgroups")) {
    const i = adapter.info ?? {};
    c.subgroups = [i.subgroupMinSize || 4, i.subgroupMaxSize || 128];
  }
  if (gpu.wgslLanguageFeatures?.has("immediate_address_space") && dev.limits.maxImmediateSize > 0) c.immMax = dev.limits.maxImmediateSize;
  dev.lost.then((i) => !c.closed && i.reason != "destroyed" && note("GPU device lost: " + message(i.message)));
  dev.addEventListener("uncapturederror", (e) => note(message(e.error?.message ?? e)));
  if (c.headless) return scoped(c, () => target(c, c.w, c.h));
  c.format = gpu.getPreferredCanvasFormat();  // bgra8unorm or rgba8unorm: not sRGB, as natively
  const canvas = wika.screen.take(() => { const o = objs.get(windowCtx); if (o?.p === c) endFrame(c); });  // wika's present() shows our frames
  if (!canvas) return fail("call window(w, h) before gpu.open()");
  c.screen = wika.screen;
  c.context = canvas.getContext("webgpu");
  if (!c.context) return fail("the window's canvas has no WebGPU context");
  c.canvas = canvas;
  return scoped(c, () => {
    c.context.configure({ device: dev, format: c.format, alphaMode: "opaque", usage: RENDER_ATTACHMENT | TEX_COPY_DST });
    target(c, canvas.width, canvas.height);
  });
}

// The first error since the last call. Headless, once the calls still in flight have settled (a Promise of it then);
// with a window open, at once: waiting on the GPU after each call would stall every frame, so an error a frame's
// calls make is reported by the first check after the next fg_frame, which waits for them.
export function fg_error() {
  if (inflight.size && !windowCtx) return Promise.all(inflight).then(fg_error);
  let shown = err;
  err = "";
  if (notes) shown += (shown ? "\n" : "") + notes, (notes = "");
  return shown;
}

// flags: 1 headless (a w x h picture, not the window), 2 the device's resource tables if it has them (none here)
export async function fg_open(w, h, flags) {
  const headless = flags & 1;
  if (headless && (w <= 0 || h <= 0 || w > 16384 || h > 16384)) return fail("fg_open: the size must be 1..16384 by 1..16384"), 0;
  if (!headless && windowCtx) return fail("the window already has a GPU context: release it first"), 0;
  const c = { headless: !!headless, w: 0, h: 0, format: "rgba8unorm", frame: false, cleared: false, clear: { r: 0, g: 0, b: 0, a: 1 } };
  if (headless) c.w = w, c.h = h;
  if (!(await openDevice(c))) {
    const m = err;
    return closeCtx(c), fail(m), 0;
  }
  const g = add(CTX, 0, c);
  if (!headless) windowCtx = g;
  return g;
}

export function fg_release(hd) {
  const o = objs.get(hd);
  if (!o) return void fail(hd > 0 && hd < nextId ? "already released" : "not a GPU handle");
  objs.delete(hd);
  if (o.kind != CTX) return flush(objs.get(o.g)?.p), releaseObj(o);  // (draws waiting may use it)
  for (const [h, x] of objs) if (x.g == hd) releaseObj(x), objs.delete(h);  // everything it made goes with it
  if (hd == windowCtx) windowCtx = 0;
  closeCtx(o.p);
}

export async function fg_buffer(g, data, bytes, usage) {
  const c = ctx(g);
  if (!c) return 0;
  if (bytes < 0) return fail("fg_buffer: a negative size"), 0;
  if (usage & ~15) return fail("fg_buffer: usage bits are 1 vertex, 2 index, 4 uniform, 8 storage"), 0;
  let u = COPY_DST | COPY_SRC;
  if (usage & 1) u |= VERTEX;
  if (usage & 2) u |= INDEX;
  if (usage & 4) u |= UNIFORM;
  if (usage & 8) u |= STORAGE | INDIRECT;  // (a compute fn may write a draw's)
  const align = usage & 4 ? 16 : 4, size = Math.max(align, Math.ceil(bytes / align) * align);
  let b = null;
  const ok = await scoped(c, () => {
    b = c.dev.createBuffer({ size, usage: u, mappedAtCreation: !!(data && bytes > 0) });
    if (data && bytes > 0) new Uint8Array(b.getMappedRange()).set(new Uint8Array(memory("fg_buffer"), data, bytes)), b.unmap();
  });
  if (!ok) return b?.destroy(), 0;
  tally("gpu.buffers", 1);
  if (data && bytes > 0) tally("gpu.uploads", 1), tally("gpu.uploadBytes", bytes);
  return add(BUFFER, g, b, size);
}

export function fg_site(g, buf, site) {}  // buffer flow is profiled natively only
export function fg_label(g, pipeline, name) {}  // (and pass times)
export function fg_write(g, buf, data, bytes) {
  const c = ctx(g), b = c ? get(g, buf, BUFFER) : null;
  if (!b || bytes <= 0) return;
  if (!data) return void fail("fg_write: no data");
  if (bytes > b.size) return void fail(`fg_write: ${bytes} bytes into a buffer of ${b.size}`);
  tally("gpu.uploads", 1), tally("gpu.uploadBytes", bytes);
  flush(c);  // the frame's draws so far see the buffer as it was
  later(c, () => {
    let src = bytesAt(data, bytes, "fg_write");
    if (bytes % 4) {  // writes are whole words: the last one's tail is zeroed
      const padded = new Uint8Array(Math.ceil(bytes / 4) * 4);
      padded.set(src), (src = padded);
    }
    c.queue.writeBuffer(b.p, 0, src);
  });
}

// bytes of data into a buffer from offset (a multiple of 4), the rest as it was
export function fg_writeAt(g, buf, offset, data, bytes) {
  const c = ctx(g), b = c ? get(g, buf, BUFFER) : null;
  if (!b || bytes <= 0) return;
  if (!data) return void fail("fg_writeAt: no data");
  if (offset < 0 || offset % 4) return void fail(`fg_writeAt: an offset is a multiple of 4, got ${offset}`);
  if (offset + bytes > b.size) return void fail(`fg_writeAt: ${bytes} bytes from ${offset} into a buffer of ${b.size}`);
  tally("gpu.uploads", 1), tally("gpu.uploadBytes", bytes);
  flush(c);
  later(c, () => {
    let src = bytesAt(data, bytes, "fg_writeAt");
    if (bytes % 4) {
      const padded = new Uint8Array(Math.ceil(bytes / 4) * 4);
      padded.set(src), (src = padded);
    }
    c.queue.writeBuffer(b.p, offset, src);
  });
}

export async function fg_read(g, buf, out, bytes) {
  const c = ctx(g), b = c ? get(g, buf, BUFFER) : null;
  if (!b) return -1;
  if (bytes < 0 || bytes > b.size) return fail(`fg_read: ${bytes} bytes from a buffer of ${b.size}`), -1;
  if (bytes == 0) return 0;
  if (!out) return fail("fg_read: nowhere to read into"), -1;
  tally("gpu.readBytes", bytes);
  if (!b.readBack) (b.readBack = true), tally("gpu.buffersRead", 1);
  flush(c);
  const size = Math.ceil(bytes / 4) * 4;
  let st = null;
  let ok = await scoped(c, () => {
    st = staging(c, size);
    const enc = c.dev.createCommandEncoder();
    enc.copyBufferToBuffer(b.p, 0, st, 0, size), submit(c, enc);
  });
  ok = ok && (await mapRead(st));
  if (ok) {
    try { new Uint8Array(memory("fg_read"), out, bytes).set(new Uint8Array(st.getMappedRange(0, size), 0, bytes)); }
    catch (e) { ok = fail("fg_read: " + message(e)); }
  }
  st?.destroy();
  return ok ? bytes : -1;
}

export async function fg_shader(g, wgsl) {
  const c = ctx(g);
  if (!c) return 0;
  if (wgsl == null) return fail("fg_shader: no source"), 0;
  let m = null;
  const scopeErr = await scope(c, () => void (m = c.dev.createShaderModule({ code: wgsl })));
  let msgs = "";  // the compiler's messages say where; the scope's error is the fallback
  if (m) {
    const info = await m.getCompilationInfo().catch(() => null);
    for (const e of info?.messages ?? [])
      if (e.type == "error") msgs += (msgs ? "\n" : "") + `${e.lineNum}:${e.linePos}: ${message(e.message)}`;
  }
  if (m && !msgs && !scopeErr) return add(SHADER, g, m);
  return fail(msgs || scopeErr || "fg_shader: could not compile"), 0;
}

export async function fg_compute(g, shader, entry, layouts) {
  const c = ctx(g), s = c ? get(g, shader, SHADER) : null;
  if (!s) return 0;
  let p = null, layout = null, h = 0;
  const imm = {};
  const ok = await scoped(c, () => {
    if ((layout = pipelineLayout(c, g, layouts, "fg_compute: layouts", imm))) p = c.dev.createComputePipeline({ layout, compute: { module: s.p, entryPoint: entry || undefined } });
  });
  return ok && layout ? (h = add(COMPUTE, g, p), Object.assign(objs.get(h), imm), h) : 0;
}

const SIZES = {  // vertex formats, and their sizes in bytes
  uint8: 1, uint8x2: 2, uint8x4: 4, sint8: 1, sint8x2: 2, sint8x4: 4, unorm8: 1, unorm8x2: 2, unorm8x4: 4, snorm8: 1, snorm8x2: 2, snorm8x4: 4,
  uint16: 2, uint16x2: 4, uint16x4: 8, sint16: 2, sint16x2: 4, sint16x4: 8, unorm16: 2, unorm16x2: 4, unorm16x4: 8,
  snorm16: 2, snorm16x2: 4, snorm16x4: 8, float16: 2, float16x2: 4, float16x4: 8,
  float32: 4, float32x2: 8, float32x3: 12, float32x4: 16, uint32: 4, uint32x2: 8, uint32x3: 12, uint32x4: 16,
  sint32: 4, sint32x2: 8, sint32x3: 12, sint32x4: 16, "unorm10-10-10-2": 4, "snorm10-10-10-2": 4, "unorm8x4-bgra": 4,
};
const TOPOLOGIES = ["triangle-list", "point-list", "line-list", "triangle-strip", "line-strip"];

export async function fg_render(g, shader, vs, fs, attrs, topology, layouts) {
  const c = ctx(g), s = c ? get(g, shader, SHADER) : null;
  if (!s) return 0;
  const depth = (topology & 8) != 0;  // 8: test and write the depth buffer (nearer fragments win)
  const blend = topology & 16 ? {
    color: { srcFactor: "src-alpha", dstFactor: "one-minus-src-alpha" },
    alpha: { srcFactor: "one", dstFactor: "one-minus-src-alpha" },
  } : undefined;
  topology &= ~24;
  if (!(topology >= 0 && topology <= 4)) return fail("fg_render: topology is 0 triangle-list, 1 point-list, 2 line-list, 3 triangle-strip, 4 line-strip"), 0;
  // attrs: the vertex buffer's formats, then after a '|' what it draws into: color formats and a depth one (the frame's
  // format and depth24plus if none)
  const [vertex, targets = ""] = (attrs ?? "").split("|");
  const colors = [];
  let depthFormat = "depth24plus";
  for (const f of targets.split(" ").filter(Boolean)) {
    if (f == "depth24plus" || f == "depth32float") depthFormat = f;
    else if (!Object.hasOwn(TEXELS, f)) return fail(`fg_render: unknown format "${f}" (rgba8unorm, rgba8unorm-srgb, r8unorm, rgba16float, r32float, depth32float, ...)`), 0;
    else colors.push(f == "r32uint" ? { format: f } : { format: f, blend });  // (whole numbers don't blend)
  }
  if (!colors.length) colors.push({ format: c.format, blend });
  const va = [];
  let stride = 0;
  for (const f of vertex.split(" ").filter(Boolean)) {
    if (!Object.hasOwn(SIZES, f)) return fail(`fg_render: unknown vertex format "${f}" (float32, float32x2, uint32x4, unorm8x4, ...)`), 0;
    va.push({ format: f, offset: stride, shaderLocation: va.length }), (stride += SIZES[f]);
  }
  const d = {
    layout: null,
    vertex: { module: s.p, entryPoint: vs || undefined, buffers: va.length ? [{ arrayStride: stride, stepMode: "vertex", attributes: va }] : [] },
    fragment: { module: s.p, entryPoint: fs || undefined, targets: colors },
    primitive: { topology: TOPOLOGIES[topology] },
    depthStencil: { format: depthFormat, depthWriteEnabled: depth, depthCompare: depth ? "less" : "always" },
  };
  let p = null, h = 0;
  const imm = {};
  const ok = await scoped(c, () => {
    if ((d.layout = pipelineLayout(c, g, layouts, "fg_render: layouts", imm))) p = c.dev.createRenderPipeline(d);
  });
  return ok && d.layout ? (h = add(RENDER, g, p), Object.assign(objs.get(h), imm), h) : 0;
}

// A group's layout: its resources' binding types in order, "uniform", "read-only-storage" or "storage" (read_write),
// each seen by every stage that may (a read_write one by fragment and compute: a vertex stage can't take one).
const ALL = 1 | 2 | 4, FRAGMENT_COMPUTE = 2 | 4;  // GPUShaderStage: VERTEX 1, FRAGMENT 2, COMPUTE 4
export async function fg_layout(g, types) {
  const c = ctx(g);
  if (!c) return 0;
  const entries = [];
  for (const t of (types ?? "").split(" ").filter(Boolean)) {
    const e = { binding: entries.length, visibility: t == "storage" ? FRAGMENT_COMPUTE : ALL };
    if (t == "uniform" || t == "read-only-storage" || t == "storage") e.buffer = { type: t };
    else if (t == "texture-float" || t == "texture-unfilterable" || t == "texture-uint") e.texture = { sampleType: t == "texture-float" ? "float" : t == "texture-uint" ? "uint" : "unfilterable-float" };
    else if (t == "sampler-filtering" || t == "sampler-nonfiltering") e.sampler = { type: t == "sampler-filtering" ? "filtering" : "non-filtering" };
    else return fail(`fg_layout: a binding is uniform, read-only-storage, storage, texture-float, texture-unfilterable, texture-uint, sampler-filtering or sampler-nonfiltering, not ${t}`), 0;
    entries.push(e);
  }
  let l = null;
  const ok = await scoped(c, () => void (l = c.dev.createBindGroupLayout({ entries })));
  return ok ? add(LAYOUT, g, l) : 0;
}

// A bind group of a layout: its resources (handles of buffers, textures and samplers, in binding order)
export async function fg_group(g, layout, resources) {
  const c = ctx(g), l = c ? get(g, layout, LAYOUT) : null;
  if (!l) return 0;
  const entries = [];
  for (const w of (resources ?? "").split(" ").filter(Boolean)) {
    const h = Number(w), at = `fg_group: binding ${entries.length}`;
    if (!Number.isInteger(h)) return fail(`fg_group: "${resources}" is not a list of handles`), 0;
    const o = objs.get(h);
    if (!h || !o) return fail(`${at} has no buffer, texture or sampler`), 0;
    if (o.g != g) return fail(`${at}: it belongs to another GPU context`), 0;
    const resource = o.kind == BUFFER ? { buffer: o.p } : o.kind == TEXTURE ? o.p.v : o.kind == SAMPLER ? o.p : null;
    if (!resource) return fail(`${at}: a ${kindNames[o.kind]} isn't a buffer, texture or sampler`), 0;
    entries.push({ binding: entries.length, resource });
  }
  let bg = null;
  const ok = await scoped(c, () => void (bg = c.dev.createBindGroup({ layout: l.p, entries })));
  return ok ? add(BIND, g, bg) : 0;
}

// ---- textures and samplers
const ZERO = { r: 0, g: 0, b: 0, a: 0 };
const TEXELS = { rgba8unorm: 4, "rgba8unorm-srgb": 4, bgra8unorm: 4, "bgra8unorm-srgb": 4, r8unorm: 1, rg8unorm: 2, rgba16float: 8,
  r16float: 2, rg16float: 4, r32float: 4, rg32float: 8, rgba32float: 16, r32uint: 4, depth32float: 4 };
// A 2D texture of w x h texels with levels mip levels: sampled, copied to and from, and drawn into
export async function fg_texture(g, w, h, format, levels) {
  const c = ctx(g);
  if (!c) return 0;
  if (!(w >= 1 && h >= 1 && w <= 16384 && h <= 16384)) return fail("fg_texture: the size must be 1..16384 by 1..16384"), 0;
  const most = Math.floor(Math.log2(Math.max(w, h))) + 1;
  if (!(levels >= 1 && levels <= most)) return fail(`fg_texture: a ${w}x${h} texture has 1 to ${most} levels, not ${levels}`), 0;
  if (!Object.hasOwn(TEXELS, format)) return fail(`fg_texture: unknown format "${format}" (rgba8unorm, rgba8unorm-srgb, r8unorm, rgba16float, r32float, ...)`), 0;
  let t = null, v = null, rv = null;
  const usage = TEXTURE_BINDING | TEX_COPY_SRC | RENDER_ATTACHMENT | (format == "depth32float" ? 0 : TEX_COPY_DST);  // (a depth texture is drawn, not written)
  const ok = await scoped(c, () => {
    t = c.dev.createTexture({ size: [w, h], format, mipLevelCount: levels, usage });
    (v = t.createView()), (rv = t.createView({ mipLevelCount: 1 }));
  });
  if (!ok) return t?.destroy(), 0;
  return add(TEXTURE, g, { t, v, rv, w, h, levels, format, texel: TEXELS[format] });
}
function texLevel(g, tex, lv, what) {
  const o = get(g, tex, TEXTURE);
  if (!o) return null;
  if (!(lv >= 0 && lv < o.p.levels)) return fail(`${what}: level ${lv} of a texture of ${o.p.levels}`), null;
  return { t: o.p, w: Math.max(1, o.p.w >> lv), h: Math.max(1, o.p.h >> lv) };
}
// level lv's texels, rows top first, packed tight
export function fg_texwrite(g, tex, lv, data, bytes) {
  const c = ctx(g), l = c ? texLevel(g, tex, lv, "fg_texwrite") : null;
  if (!l) return;
  const want = l.w * l.h * l.t.texel;
  if (l.t.format == "depth32float") return void fail("fg_texwrite: a depth32float texture is drawn into (as a frame's depth), not written");
  if (!data || bytes < want) return void fail(`fg_texwrite: level ${lv} is ${want} bytes, got ${bytes}`);
  flush(c);  // the frame's draws so far see the texture as it was
  tally("gpu.uploads", 1), tally("gpu.uploadBytes", want);
  later(c, () => c.queue.writeTexture({ texture: l.t.t, mipLevel: lv }, bytesAt(data, want, "fg_texwrite"), { bytesPerRow: l.w * l.t.texel, rowsPerImage: l.h }, [l.w, l.h]));
}
export async function fg_texread(g, tex, lv, out, bytes) {
  const c = ctx(g), l = c ? texLevel(g, tex, lv, "fg_texread") : null;
  if (!l) return -1;
  const row = l.w * l.t.texel, stride = Math.ceil(row / 256) * 256, size = stride * l.h;
  if (!out || bytes < row * l.h) return fail(`fg_texread: level ${lv} is ${row * l.h} bytes`), -1;
  tally("gpu.readBytes", row * l.h);
  flush(c);
  let st = null;
  let ok = await scoped(c, () => {
    st = staging(c, size);
    const enc = c.dev.createCommandEncoder();
    enc.copyTextureToBuffer({ texture: l.t.t, mipLevel: lv }, { buffer: st, bytesPerRow: stride, rowsPerImage: l.h }, [l.w, l.h]);
    submit(c, enc);
  });
  ok = ok && (await mapRead(st));
  if (ok) {
    try {
      const src = new Uint8Array(st.getMappedRange(0, size)), dst = new Uint8Array(memory("fg_texread"), out, row * l.h);
      for (let y = 0; y < l.h; y++) dst.set(src.subarray(y * stride, y * stride + row), y * row);
    } catch (e) { ok = fail("fg_texread: " + message(e)); }
  }
  st?.destroy();
  return ok ? row * l.h : -1;
}
// desc: "mag min mipmap addressU addressV lodMin lodMax": filters 0 nearest, 1 linear; addresses 0 clamp-to-edge,
// 1 repeat, 2 mirror-repeat
export async function fg_sampler(g, desc) {
  const c = ctx(g);
  if (!c) return 0;
  const n = (desc ?? "").split(" ").filter(Boolean).map(Number);
  const [mag, min, mip, u, v, lo, hi] = n, f = ["nearest", "linear"], a = ["clamp-to-edge", "repeat", "mirror-repeat"];
  if (n.length != 7 || n.some(isNaN) || !f[mag] || !f[min] || !f[mip] || !a[u] || !a[v])
    return fail(`fg_sampler: "${desc ?? ""}" is not mag min mipmap addressU addressV lodMin lodMax`), 0;
  let s = null;
  const ok = await scoped(c, () => {
    s = c.dev.createSampler({ magFilter: f[mag], minFilter: f[min], mipmapFilter: f[mip], addressModeU: a[u], addressModeV: a[v], lodMinClamp: lo, lodMaxClamp: hi });
  });
  return ok ? add(SAMPLER, g, s) : 0;
}

export async function fg_bind(g, pipeline, ...bs) {
  const c = ctx(g), p = c ? get(g, pipeline, COMPUTE, RENDER) : null;
  if (!p) return 0;
  const entries = [];
  for (let i = 0; i < 5 && bs[i]; i++) {
    const b = get(g, bs[i], BUFFER);
    if (!b) return fail(`fg_bind: binding ${i}: ${err}`), 0;
    entries.push({ binding: i, resource: { buffer: b.p } });
  }
  let bg = null;
  const ok = await scoped(c, () => void (bg = c.dev.createBindGroup({ layout: p.p.getBindGroupLayout(0), entries })));
  return ok ? add(BIND, g, bg) : 0;
}

// binds: the bind groups, "h0 h1 ...", group i the i-th (0: none)
// bytes of buffer src from srcOffset into buffer dst at dstOffset (each a multiple of 4), on the GPU, after what was
// sent before
export function fg_copy(g, src, srcOffset, dst, dstOffset, bytes) {
  const c = ctx(g), s = c ? get(g, src, BUFFER) : null, d = c ? get(g, dst, BUFFER) : null;
  if (!s || !d || bytes <= 0) return;
  if (srcOffset < 0 || dstOffset < 0 || srcOffset % 4 || dstOffset % 4 || bytes % 4) return void fail("fg_copy: offsets and sizes are multiples of 4");
  if (srcOffset + bytes > s.size || dstOffset + bytes > d.size) return void fail(`fg_copy: ${bytes} bytes from ${srcOffset} of ${s.size} into ${dstOffset} of ${d.size}`);
  flush(c);
  later(c, () => {
    const enc = c.dev.createCommandEncoder();
    enc.copyBufferToBuffer(s.p, srcOffset, d.p, dstOffset, bytes);
    submit(c, enc);
  });
}

export function fg_dispatch(g, pipeline, binds, x, y, z) {
  const c = ctx(g), p = c ? get(g, pipeline, COMPUTE) : null, bs = p ? handles(g, binds, BIND, "fg_dispatch: group") : null;
  if (!p || !bs) return;
  if (x < 0 || y < 0 || z < 0) return void fail("fg_dispatch: negative workgroup counts");
  const imm = immFor(c, p, "fg_dispatch");
  if (p.imm && !imm) return;
  tally("gpu.dispatches", 1);
  flush(c);
  later(c, () => {
    if (p.immUniform) c.queue.writeBuffer(c.immBuf, 0, imm);
    const enc = c.dev.createCommandEncoder(), pass = enc.beginComputePass({ timestampWrites: stampFor(c) });
    pass.setPipeline(p.p);
    bs.forEach((b, i) => b && pass.setBindGroup(i, b));
    if (p.immUniform) pass.setBindGroup(p.immGroup, c.immBind, [0]);
    else if (p.imm) pass.setImmediates(0, imm);
    pass.dispatchWorkgroups(x, y, z), pass.end(), submit(c, enc);
  });
}

export function fg_frame(g, rgb) {
  const c = ctx(g);
  if (!c) return 0;
  if (c.onTex) flush(c), (c.onTex = null);
  if (!c.headless && inflight.size) return Promise.all(inflight).then(() => fg_frame(g, rgb));  // (see fg_error)
  c.clear = { r: ((rgb >> 16) & 255) / 255, g: ((rgb >> 8) & 255) / 255, b: (rgb & 255) / 255, a: 1 };
  if (!c.headless) {
    endFrame(c);  // a frame left open is shown first
    try { target(c, Math.max(1, c.canvas.width), Math.max(1, c.canvas.height)); }  // the window was resized
    catch (e) { return fail("fg_frame: " + message(e)), 0; }
  }
  flush(c);  // (headless: a frame left open)
  c.frame = true, (c.cleared = false), (c.batch = []);
  return 1;
}

// binds: as fg_dispatch's
export function fg_draw(g, pipeline, binds, vbuf, count) {
  const c = ctx(g), p = c ? get(g, pipeline, RENDER) : null;
  const bs = p ? handles(g, binds, BIND, "fg_draw: group") : null, v = bs && vbuf ? get(g, vbuf, BUFFER) : null;
  if (!p || !bs || (vbuf && !v)) return;
  if (!c.frame && !c.onTex) return void fail("fg_draw: no frame (call fg_frame first)");
  if (count < 0) return void fail("fg_draw: a negative vertex count");
  const imm = immFor(c, p, "fg_draw");
  if (p.imm && !imm) return;
  tally("gpu.draws", 1);
  (c.batch ??= []).push([p.p, bs, v?.p, count, p, imm]);  // (sent by flush)
}
// as fg_draw, its vertex count, instances, first vertex and first instance (4 u32s) from args (a storage buffer) at argsAt
export function fg_drawind(g, pipeline, binds, vbuf, args, argsAt) {
  const c = ctx(g), p = c ? get(g, pipeline, RENDER) : null;
  const bs = p ? handles(g, binds, BIND, "fg_drawind: group") : null, v = bs && vbuf ? get(g, vbuf, BUFFER) : null;
  const a = bs && (!vbuf || v) ? get(g, args, BUFFER) : null;
  if (!p || !bs || (vbuf && !v) || !a) return;
  if (!c.frame && !c.onTex) return void fail("fg_drawind: no frame (call fg_frame first)");
  if (argsAt < 0 || argsAt % 4 || argsAt + 16 > a.size) return void fail(`fg_drawind: a draw's 4 words at ${argsAt} of ${a.size} bytes`);
  const imm = immFor(c, p, "fg_drawind");
  if (p.imm && !imm) return;
  tally("gpu.draws", 1);
  (c.batch ??= []).push([p.p, bs, v?.p, 0, p, imm, a.p, argsAt]);
}

// a pipeline's immediates for a draw or dispatch: a copy of its bytes of fg_immediates's, or null (and why) if too few
function immFor(c, p, what) {
  if (!p.imm) return null;
  if ((c.imm?.length ?? 0) < p.imm) return fail(`${what}: this pipeline takes ${p.imm} bytes of immediates, and fg_immediates gave ${c.imm?.length ?? 0}`), null;
  return c.imm.slice(0, p.imm);
}
// What the device has beyond WebGPU's core, as words: "immediates <the most bytes a pipeline's may be>", "f16",
// "subgroups <smallest size> <largest>", "sampled <the most textures a shader stage may bind>"
export function fg_features(g) {
  const c = ctx(g);
  const fs = [];
  if (c?.immMax) fs.push(`immediates ${c.immMax}`);
  if (c?.f16) fs.push("f16");
  if (c?.subgroups) fs.push(`subgroups ${c.subgroups[0]} ${c.subgroups[1]}`);
  if (c) fs.push(`sampled ${c.dev.limits.maxSampledTexturesPerShaderStage || 16}`);
  return fs.join(" ");
}
// A resource table: none here (WebGPU has no resource tables yet; a table of textures is a group of them)
export function fg_table(g, size, textures) { return fail("fg_table: this device has no resource tables"), 0; }
// The immediates the next draws and dispatches set (each pipeline takes as many bytes as it reads), until changed
export function fg_immediates(g, data, bytes) {
  const c = ctx(g);
  if (!c) return;
  if (bytes < 0 || bytes > IMM_UNIFORM) return void fail(`fg_immediates: at most ${IMM_UNIFORM} bytes`);
  c.imm = new Uint8Array(memory("fg_immediates"), data, bytes).slice();
}

// Draw into textures until the next fg_frame: colors (texture handles, a pass's targets in order; their level 0) and
// depth (a depth32float texture, or 0 for a depth24plus buffer of ours), all one size. rgb >= 0 clears them to it (and
// depth to 1) now; -1 keeps what they hold.
export function fg_frameto(g, colors, depth, rgb) {
  const c = ctx(g);
  if (!c) return 0;
  const ts = handles(g, colors, TEXTURE, "fg_frameto: target");
  if (!ts) return 0;
  if (ts.length < 1 || ts.length > 8) return fail(`fg_frameto: 1 to 8 color targets, not ${ts.length}`), 0;
  let d = null;
  if (depth) {
    const o = get(g, depth, TEXTURE);
    if (!o) return fail(`fg_frameto: depth: ${err}`), 0;
    if ((d = o.p).format != "depth32float") return fail("fg_frameto: depth is a depth32float texture"), 0;
  }
  const first = ts[0];
  for (let i = 0; i < ts.length; i++) {
    const t = ts[i];
    if (!t) return fail(`fg_frameto: target ${i} has no texture`), 0;
    if (t.format == "depth32float") return fail(`fg_frameto: target ${i} is a depth texture: it goes in depth`), 0;
    if (t.w != first.w || t.h != first.h) return fail(`fg_frameto: target ${i} is ${t.w}x${t.h}, and target 0 ${first.w}x${first.h}`), 0;
  }
  if (d && (d.w != first.w || d.h != first.h)) return fail(`fg_frameto: depth is ${d.w}x${d.h}, and the targets ${first.w}x${first.h}`), 0;
  flush(c);  // (the frame's draws, or other textures')
  if (!d && (!c.ownDepth || c.odw != first.w || c.odh != first.h)) {
    c.ownDepth?.destroy();
    c.ownDepth = c.dev.createTexture({ size: [first.w, first.h], format: "depth24plus", usage: RENDER_ATTACHMENT });
    (c.ownDepthView = c.ownDepth.createView()), (c.odw = first.w), (c.odh = first.h);
  }
  const clear = { r: ((rgb >> 16) & 255) / 255, g: ((rgb >> 8) & 255) / 255, b: (rgb & 255) / 255, a: 1 };
  c.onTex = { colors: ts.map((t) => t.rv), uint: ts.map((t) => t.format == "r32uint"), depth: d ? d.rv : c.ownDepthView, clear };  // (an r32uint target clears to 0)
  if (rgb >= 0) { const t = c.onTex; later(c, () => pass(c, [], "clear", t)); }
  return 1;
}

export function fg_present(g) {
  const c = ctx(g);
  if (!c) return;
  if (c.headless) clearFrame(c);
  else endFrame(c);
  stampsFlush(c);
}

export async function fg_pixels(g, out) {
  const c = ctx(g);
  if (!c) return -1;
  if (!c.headless) return fail("fg_pixels: only a headless context can be read back"), -1;
  if (!out) return fail("fg_pixels: nowhere to copy into"), -1;
  if (await clearFrame(c)) return -1;
  stampsFlush(c);  // (headless: no present(), so the passes' times are read here)
  const row = c.w * 4, stride = Math.ceil(row / 256) * 256, size = stride * c.h;  // copies take rows 256-byte aligned
  tally("gpu.readBytes", row * c.h);
  let st = null;
  let ok = await scoped(c, () => {
    st = staging(c, size);
    const enc = c.dev.createCommandEncoder();
    enc.copyTextureToBuffer({ texture: c.target }, { buffer: st, bytesPerRow: stride, rowsPerImage: c.h }, [c.w, c.h]);
    submit(c, enc);
  });
  ok = ok && (await mapRead(st));
  if (ok) {
    try {
      const src = new Uint8Array(st.getMappedRange(0, size)), dst = new Uint8Array(memory("fg_pixels"), out, row * c.h);
      for (let y = 0; y < c.h; y++) dst.set(src.subarray(y * stride, y * stride + row), y * row);
    } catch (e) { ok = fail("fg_pixels: " + message(e)); }
  }
  st?.destroy();
  return ok ? row * c.h : -1;
}
