// wikagpu: a flat C API over Dawn (WebGPU) for std/gpu, loaded by wika with dlopen (`c gpu libwikagpu.dylib`).
// Built by `python3 build.py gpu`. Handles are int64 ids into one registry: never reused, so a released or foreign
// handle is an error, not a crash. Every call that can fail returns 0 (handles) or -1 (counts) and leaves a message
// for fg_error(). Each call that makes or submits something runs inside its own error scopes, so a validation error
// is reported by the call that caused it. Calls are serialized by one lock (isolates may call from their threads).
// Window mode reaches AppKit through the Objective-C runtime, as src/gfx.cpp does, and does not link against wika:
// wika_on_present is looked up with dlsym, as are wika_profile_counter and wika_profile_add (what a profile counts).
#include <webgpu/webgpu.h>
#include <chrono>
#include <dlfcn.h>
#include <pthread.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define API extern "C" __attribute__((visibility("default")))

// ---- errors
static thread_local std::string err;  // this thread's last error, until fg_error reads it
static std::mutex pendMu;
static std::string pending;  // uncaptured errors and device loss, from callbacks that may run on any thread

static std::string str(WGPUStringView s) {
  if (!s.data) return "";
  std::string r(s.data, s.length == WGPU_STRLEN ? strlen(s.data) : s.length);
  while (!r.empty() && (r.back() == '\n' || r.back() == ' ')) r.pop_back();
  return r;
}
static WGPUStringView sv(const char* s) { return {s && *s ? s : nullptr, WGPU_STRLEN}; }  // "" = undefined (a default entry point)
static bool fail(std::string m) { return err = std::move(m), false; }
static void note(std::string m) {
  std::lock_guard l(pendMu);
  pending += (pending.empty() ? "" : "\n") + m;
}

// ---- the Objective-C runtime (window mode)
using id = void*;
extern "C" id objc_msgSend(), objc_getClass(const char*), sel_registerName(const char*);
extern "C" void* objc_autoreleasePoolPush();
extern "C" void objc_autoreleasePoolPop(void*);
template <class R = id, class... A> static R msg(id o, const char* sel, A... a) {
  return ((R(*)(id, void*, A...))(void*)objc_msgSend)(o, sel_registerName(sel), a...);
}
struct Rect { double x, y, w, h; };
struct Pool {
  void* p = objc_autoreleasePoolPush();
  ~Pool() { objc_autoreleasePoolPop(p); }
};

// ---- the registry
enum Kind { CTX = 1, BUF, SHADER, COMPUTE, RENDER, BIND, LAYOUT, TEX, SAMPLER, TABLE };
struct Ctx {
  WGPUInstance inst = nullptr;
  WGPUAdapter adapter = nullptr;
  WGPUDevice dev = nullptr;
  WGPUQueue queue = nullptr;
  WGPUTextureFormat format = WGPUTextureFormat_RGBA8Unorm;
  bool headless = true;
  uint32_t w = 0, h = 0;
  WGPUTexture target = nullptr;  // headless: the offscreen target
  WGPUTextureView targetView = nullptr;
  WGPUSurface surface = nullptr;  // window
  id win = nullptr, view = nullptr, layer = nullptr, oldLayer = nullptr;
  double scale = 0;
  bool frame = false, cleared = false;  // a frame is open; its texture was cleared (by its first pass)
  WGPUColor clear{0, 0, 0, 1};
  WGPUTexture tex = nullptr;  // the frame's texture (window: the surface's, owned until present)
  WGPUTextureView texView = nullptr;
  WGPUTexture depth = nullptr;  // every pass's depth buffer, the frame's size (pipelines made with depth test it)
  WGPUTextureView depthView = nullptr;
  uint32_t dw = 0, dh = 0;
  // drawing into textures (fg_frameto) instead of the frame: their views, and a depth texture of theirs or one of ours
  bool onTex = false, texCleared = false;
  WGPUColor texClear{0, 0, 0, 1};
  std::vector<WGPUTextureView> texColors;
  std::vector<bool> texUint;  // which of them are r32uint (cleared to 0)
  WGPUTextureView texDepth = nullptr;
  WGPUTexture ownDepth = nullptr;  // the depth24plus buffer of texture passes given no depth texture, their size
  WGPUTextureView ownDepthView = nullptr;
  uint32_t odw = 0, odh = 0;
  // immediates: the most a pipeline may take (0: the device has none), and the bytes the next draw or dispatch sets;
  // a pipeline whose immediates are a uniform instead reads them from immBuf, bound after its groups (immBind)
  uint32_t immMax = 0;
  bool wantTables = false, tables = false;  // fg_open asked for resource tables (Dawn's, experimental); the device has them
  bool f16 = false;                         // the device has shader-f16 (WGSL's enable f16)
  uint32_t subMin = 0, subMax = 0;          // it has subgroups (enable subgroups): their sizes, from subMin to subMax
  uint32_t sampled = 16;                    // the most textures a shader stage may bind
  std::vector<uint8_t> imm;
  WGPUBindGroupLayout immLayout = nullptr;
  WGPUBuffer immBuf = nullptr;
  WGPUBindGroup immBind = nullptr;
  // wika --profile, where the device has timestamp-query: each pass's GPU time. Passes take slots of the current set;
  // a full set, or a frame's end, resolves it into a buffer mapped without waiting (the set after it goes on), and
  // its times are added up when the map is done (stampsTake)
  static constexpr uint32_t STAMPS = 256, SETS = 4;
  struct Stamps {
    WGPUQuerySet qs = nullptr;
    WGPUBuffer resolve = nullptr, read = nullptr;
    uint32_t n = 0;
    int name[STAMPS];        // each pass's pipeline's name (stampNames), -1 a clearing pass
    uint64_t frame[STAMPS];  // and the frame it was in
    WGPUFuture mapped{};
    bool pending = false;
    std::atomic<bool> ready{false};
  };
  bool stamps = false;
  Stamps* sets = nullptr;
  uint32_t cur = 0;
};
struct Obj {
  Kind kind;
  int64_t g;  // the context it belongs to (itself for a context)
  void* p;
  uint64_t size = 0;  // buffers
  bool readBack = false;  // buffers: the CPU has read it (fg_read)
  bool made = false;      // buffers: made with data (the CPU's first write)
  // when wika is profiling, a buffer's flow (fg_site gave it its site): what the CPU wrote and read, the dispatches and
  // draws that bound it; a bind group's buffers
  struct Flow { std::string site; uint64_t cpuWrites = 0, cpuWriteBytes = 0, cpuReads = 0, dispatches = 0, draws = 0, frames = 0, lastFrame = 0; };
  std::shared_ptr<Flow> flow;
  std::vector<int64_t> bufs;
  uint32_t imm = 0;   // pipelines: the bytes of immediates each draw or dispatch sets
  bool immUniform = false;  // and whether they are a uniform (bound after its groups, as group immGroup) rather than the device's
  uint32_t immGroup = 0;
  int stampName = -1;  // pipelines: their name's index (stampNames), for timestamps
};
struct Tex {  // a texture, the view a group binds, the view a pass draws into (level 0), and a resource table's (made when one wants it)
  WGPUTexture t = nullptr;
  WGPUTextureView v = nullptr, rv = nullptr, tv = nullptr;
  WGPUTextureFormat format;
  uint32_t w, h, levels, texel;
};
static std::recursive_mutex mu;  // recursive: wika's present() calls back into us on the thread that may hold it
static std::unordered_map<int64_t, Obj> objs;
static int64_t nextId = 1;
#define LOCK std::lock_guard<std::recursive_mutex> lock_(mu)

static int64_t add(Kind k, int64_t g, void* p, uint64_t size = 0) {
  int64_t h = nextId++;
  objs[h] = {k, k == CTX ? h : g, p, size};
  return h;
}
static Ctx* ctx(int64_t g) {
  auto it = objs.find(g);
  if (it == objs.end() || it->second.kind != CTX) return fail("not an open GPU context (released, or never opened)"), nullptr;
  return (Ctx*)it->second.p;
}
static const char* kindName(Kind k) {
  static const char* names[] = {"", "context", "buffer", "shader", "compute pipeline", "render pipeline", "bind group", "bind group layout", "texture", "sampler", "resource table"};
  return names[k];
}
static Obj* get(int64_t g, int64_t h, Kind k, Kind k2 = (Kind)0) {  // h must be a live k (or k2) of context g
  auto it = objs.find(h);
  std::string want = std::string(kindName(k)) + (k2 ? std::string(" or ") + kindName(k2) : "");
  if (it == objs.end()) return fail("not a " + want + " (" + (h > 0 && h < nextId ? "released" : "no such handle") + ")"), nullptr;
  if (it->second.kind != k && it->second.kind != k2) return fail(std::string("expected a ") + want + ", got a " + kindName(it->second.kind)), nullptr;
  if (it->second.g != g) return fail(std::string("this ") + kindName(it->second.kind) + " belongs to another GPU context"), nullptr;
  return &it->second;
}
static void releaseObj(const Obj& o) {
  switch (o.kind) {
    case BUF: wgpuBufferRelease((WGPUBuffer)o.p); break;
    case SHADER: wgpuShaderModuleRelease((WGPUShaderModule)o.p); break;
    case COMPUTE: wgpuComputePipelineRelease((WGPUComputePipeline)o.p); break;
    case RENDER: wgpuRenderPipelineRelease((WGPURenderPipeline)o.p); break;
    case BIND: wgpuBindGroupRelease((WGPUBindGroup)o.p); break;
    case LAYOUT: wgpuBindGroupLayoutRelease((WGPUBindGroupLayout)o.p); break;
    case TEX: {
      Tex* t = (Tex*)o.p;
      wgpuTextureViewRelease(t->v), wgpuTextureViewRelease(t->rv), wgpuTextureRelease(t->t);
      if (t->tv) wgpuTextureViewRelease(t->tv);
      delete t;
      break;
    }
    case SAMPLER: wgpuSamplerRelease((WGPUSampler)o.p); break;
    case TABLE: wgpuResourceTableDestroy((WGPUResourceTable)o.p), wgpuResourceTableRelease((WGPUResourceTable)o.p); break;
    case CTX: break;
  }
}

// ---- what a profile counts (wika --profile: each frame's, and in all), when wika is profiling: else nothing
enum { C_UPLOADS, C_UPLOAD_BYTES, C_READBACKS, C_READ_BYTES, C_READ_WAIT_US, C_DISPATCHES, C_DRAWS, C_SUBMITS, C_BUFFERS, C_BUFFERS_READ, C_PIPELINES, C_PIPELINE_US, C_PASSES, C_PASS_US, C_N };
static const char* counterNames[C_N] = {"gpu.uploads", "gpu.uploadBytes", "gpu.readbacks", "gpu.readBytes", "gpu.readWaitUs",
                                        "gpu.dispatches", "gpu.draws", "gpu.submits", "gpu.buffers", "gpu.buffersRead",
                                        "gpu.pipelines", "gpu.pipelineUs", "gpu.passes", "gpu.passUs"};
static int counters[C_N];
static void (*profileAdd)(int, int64_t);
static void count(int k, int64_t n) {
  static bool looked;
  if (!looked) {
    looked = true;
    auto counter = (int (*)(const char*))dlsym(RTLD_DEFAULT, "wika_profile_counter");
    auto add = (void (*)(int, int64_t))dlsym(RTLD_DEFAULT, "wika_profile_add");
    if (counter && add && counter(counterNames[0]) >= 0) {
      for (int i = 0; i < C_N; i++) counters[i] = counter(counterNames[i]);
      profileAdd = add;
    }
  }
  if (profileAdd) profileAdd(counters[k], n);
}
// a buffer's flow, as a profile record: {"type":"buffer","site":"file:line","bytes",...}
static void (*profileRecordFn)(const char*);
static uint64_t submitted;  // fg_frame's: the frames begun
struct SiteFlow {  // the buffers one site made, summed (held: those never freed, still held as the program exits)
  uint64_t buffers = 0, bytes = 0, cpuWrites = 0, cpuWriteBytes = 0, cpuReads = 0, dispatches = 0, draws = 0, framesMax = 0, held = 0, heldBytes = 0;
};
static std::map<std::string, SiteFlow>* siteFlows;
static void flowRecord(const Obj& o, bool held = false) {  // a buffer done with (or held at exit): into its site's sums
  if (o.kind != BUF || !o.flow || !profileRecordFn) return;
  const Obj::Flow& f = *o.flow;
  if (!siteFlows) siteFlows = new std::map<std::string, SiteFlow>;
  SiteFlow& s = (*siteFlows)[f.site];
  s.buffers++, s.bytes += o.size, s.cpuWrites += f.cpuWrites, s.cpuWriteBytes += f.cpuWriteBytes, s.cpuReads += f.cpuReads;
  s.dispatches += f.dispatches, s.draws += f.draws, s.framesMax = std::max(s.framesMax, f.frames);
  if (held) s.held++, s.heldBytes += o.size;
}
static void flowUse(Obj& o, bool dispatch) {  // a buffer bound by a dispatch or a draw
  if (!o.flow) return;
  (dispatch ? o.flow->dispatches : o.flow->draws)++;
  if (o.flow->lastFrame != submitted + 1) o.flow->lastFrame = submitted + 1, o.flow->frames++;
}
static void flowBinds(const char* binds, bool dispatch) {  // the buffers of these bind groups ("h0 h1 ...") bound
  if (!profileRecordFn || !binds) return;
  for (const char* p = binds; *p;) {
    char* end;
    long long h = strtoll(p, &end, 10);
    if (end == p) break;
    p = end;
    auto it = objs.find(h);
    if (it == objs.end()) continue;
    for (int64_t b : it->second.bufs)
      if (auto bi = objs.find(b); bi != objs.end()) flowUse(bi->second, dispatch);
  }
}
static void flowExit() {  // as the program exits: the buffers still held
  std::lock_guard<std::recursive_mutex> lock_(mu);
  for (auto& [h, o] : objs) flowRecord(o, true);
  if (!siteFlows) return;
  for (auto& [site, f] : *siteFlows) {  // {"type":"buffer","site":"file:line",...}: what the buffers made there did
    char b[600];
    snprintf(b, sizeof b, "{\"type\":\"buffer\",\"site\":\"%s\",\"buffers\":%llu,\"bytes\":%llu,\"cpuWrites\":%llu,\"cpuWriteBytes\":%llu,\"cpuReads\":%llu,\"dispatches\":%llu,\"draws\":%llu,\"frames\":%llu,\"held\":%llu,\"heldBytes\":%llu}",
             site.c_str(), (unsigned long long)f.buffers, (unsigned long long)f.bytes, (unsigned long long)f.cpuWrites, (unsigned long long)f.cpuWriteBytes,
             (unsigned long long)f.cpuReads, (unsigned long long)f.dispatches, (unsigned long long)f.draws, (unsigned long long)f.framesMax,
             (unsigned long long)f.held, (unsigned long long)f.heldBytes);
    profileRecordFn(b);
  }
}
// a buffer's site (std/gpu's, from profileSite(): the code that made it), when wika is profiling
API void fg_site(int64_t g, int64_t buf, const char* site) {
  LOCK;
  Obj* b = ctx(g) ? get(g, buf, BUF) : nullptr;
  if (!b || !site || !*site) return;
  if (!profileRecordFn) {
    if (!(profileRecordFn = (void (*)(const char*))dlsym(RTLD_DEFAULT, "wika_profile_record"))) return;
    atexit(flowExit);
  }
  b->flow = std::make_shared<Obj::Flow>();
  b->flow->site = site;
  if (b->made) b->flow->cpuWrites = 1, b->flow->cpuWriteBytes = b->size;
}
static int64_t nowUs() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// a shader's or pipeline's compile, for the profile: an event of the frame it's in (a slow frame's record lists it)
static void compiled(const char* name, int64_t t0) {
  int64_t us = nowUs() - t0;
  count(C_PIPELINES, 1), count(C_PIPELINE_US, us);
  static auto event = (void (*)(const char*, const char*, double))dlsym(RTLD_DEFAULT, "wika_profile_event");
  if (event) event("pipeline", name, (double)us);
}

// ---- each pass's GPU time (wika --profile, where the device has timestamp-query): {"type":"gpuPass"} per pipeline
struct PassSum { uint64_t n = 0; double us = 0, maxUs = 0; };
static std::vector<std::string> stampNames;  // pipelines' names, by index
static std::vector<PassSum> passSums;        // and their passes' times
static std::vector<double> frameGpuUs;       // each frame's passes, summed (by frame number)
static int stampName(const std::string& name) {  // (made with the pipeline, not per pass)
  for (size_t i = 0; i < stampNames.size(); i++) if (stampNames[i] == name) return (int)i;
  stampNames.push_back(name), passSums.emplace_back();
  return (int)stampNames.size() - 1;
}
static bool profiling() {  // wika is profiling (count's lookup)
  count(C_SUBMITS, 0);
  return profileAdd != nullptr;
}
static void stampsTake(Ctx::Stamps& s) {  // a set's map is done: its times into the sums
  auto* t = (const uint64_t*)wgpuBufferGetConstMappedRange(s.read, 0, (size_t)s.n * 16);
  double all = 0;
  for (uint32_t i = 0; t && i < s.n; i++) {
    if (t[2 * i + 1] < t[2 * i]) continue;  // (a GPU's clock may reset: dropped)
    double us = (t[2 * i + 1] - t[2 * i]) / 1000.0;
    all += us;
    if (s.name[i] >= 0) {
      PassSum& p = passSums[s.name[i]];
      p.n++, p.us += us, p.maxUs = std::max(p.maxUs, us);
    }
    if (s.frame[i] >= frameGpuUs.size()) frameGpuUs.resize(s.frame[i] + 1);
    frameGpuUs[s.frame[i]] += us;
  }
  wgpuBufferUnmap(s.read);
  count(C_PASSES, s.n), count(C_PASS_US, (int64_t)all);  // (in the frame they come back in, as gpu.js's)
  s.n = 0, s.pending = false, s.ready = false;
}
static void stampsPoll(Ctx* c, bool all) {  // the sets whose maps are done (all: waiting for each)
  if (!c->stamps) return;
  wgpuInstanceProcessEvents(c->inst);
  for (uint32_t i = 0; i < Ctx::SETS; i++) {
    Ctx::Stamps& s = c->sets[i];
    if (s.pending && !s.ready && all) {
      WGPUFutureWaitInfo w{s.mapped, false};
      wgpuInstanceWaitAny(c->inst, 1, &w, UINT64_MAX);
    }
    if (s.pending && s.ready) stampsTake(s);
  }
}
static void stampsFlush(Ctx* c) {  // the current set resolved and mapped; the next one becomes current
  if (!c->stamps) return;
  Ctx::Stamps& s = c->sets[c->cur];
  if (!s.n || s.pending) return;
  WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c->dev, nullptr);
  wgpuCommandEncoderResolveQuerySet(enc, s.qs, 0, s.n * 2, s.resolve, 0);
  wgpuCommandEncoderCopyBufferToBuffer(enc, s.resolve, 0, s.read, 0, (uint64_t)s.n * 16);
  WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
  wgpuQueueSubmit(c->queue, 1, &cmd);
  wgpuCommandBufferRelease(cmd), wgpuCommandEncoderRelease(enc);
  WGPUBufferMapCallbackInfo cb{nullptr, WGPUCallbackMode_AllowProcessEvents,
                               [](WGPUMapAsyncStatus, WGPUStringView, void* u, void*) { ((Ctx::Stamps*)u)->ready = true; }, &s, nullptr};
  s.mapped = wgpuBufferMapAsync(s.read, WGPUMapMode_Read, 0, (size_t)s.n * 16, cb), s.pending = true;
  c->cur = (c->cur + 1) % Ctx::SETS;
  if (c->sets[c->cur].pending) {  // (every set still mapping: wait for the oldest)
    WGPUFutureWaitInfo w{c->sets[c->cur].mapped, false};
    wgpuInstanceWaitAny(c->inst, 1, &w, UINT64_MAX);
    wgpuInstanceProcessEvents(c->inst);
    if (c->sets[c->cur].ready) stampsTake(c->sets[c->cur]);
  }
}
// the next pass's timestamp writes (into w), or nullptr when not timing
static const WGPUPassTimestampWrites* stampFor(Ctx* c, int name, WGPUPassTimestampWrites& w) {
  if (!c->stamps) return nullptr;
  if (c->sets[c->cur].n == Ctx::STAMPS || c->sets[c->cur].pending) stampsFlush(c);
  Ctx::Stamps& s = c->sets[c->cur];
  if (s.pending) return nullptr;  // (it couldn't be freed: this pass untimed)
  uint32_t i = s.n++;
  static auto wikaFrame = (uint32_t (*)())dlsym(RTLD_DEFAULT, "wika_profile_frame");
  s.name[i] = name, s.frame[i] = wikaFrame ? wikaFrame() : submitted;
  w = WGPU_PASS_TIMESTAMP_WRITES_INIT;
  w.querySet = s.qs, w.beginningOfPassWriteIndex = 2 * i, w.endOfPassWriteIndex = 2 * i + 1;
  return &w;
}
static void stampsOpen(Ctx* c) {  // (the device has timestamp-query, and wika is profiling)
  c->sets = new Ctx::Stamps[Ctx::SETS];
  for (uint32_t i = 0; i < Ctx::SETS; i++) {
    WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
    qd.type = WGPUQueryType_Timestamp, qd.count = Ctx::STAMPS * 2;
    c->sets[i].qs = wgpuDeviceCreateQuerySet(c->dev, &qd);
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.size = Ctx::STAMPS * 16, bd.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
    c->sets[i].resolve = wgpuDeviceCreateBuffer(c->dev, &bd);
    bd.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    c->sets[i].read = wgpuDeviceCreateBuffer(c->dev, &bd);
  }
  c->stamps = true;
}
static void stampsClose(Ctx* c) {
  if (!c->sets) return;
  stampsFlush(c), stampsPoll(c, true);
  for (uint32_t i = 0; i < Ctx::SETS; i++) {
    Ctx::Stamps& s = c->sets[i];
    if (s.qs) wgpuQuerySetRelease(s.qs);
    if (s.resolve) wgpuBufferRelease(s.resolve);
    if (s.read) wgpuBufferRelease(s.read);
  }
  delete[] c->sets, c->sets = nullptr, c->stamps = false;
}
static std::string gpuDeviceInfo;  // {"type":"gpuDevice"}: what it can time (stampsReport)
// Dawn's Metal device's counter sets (Apple's GPUs: timestamp only) and where it may sample them: Dawn's timestamp
// queries are those counters at pass boundaries; finer ones (per stage, per draw) would need our own Metal encoding
namespace dawn::native::metal { __attribute__((weak_import)) void* GetMTLDevice(WGPUDevice); }
static std::string deviceInfo(Ctx* c) {
  std::string name, sets, at;
  WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
  if (wgpuAdapterGetInfo(c->adapter, &info) == WGPUStatus_Success) name = str(info.device);
  wgpuAdapterInfoFreeMembers(info);
  if (&dawn::native::metal::GetMTLDevice) {
    Pool pool;
    if (id dev = dawn::native::metal::GetMTLDevice(c->dev)) {
      id arr = msg(dev, "counterSets");
      unsigned long n = arr ? msg<unsigned long>(arr, "count") : 0;
      for (unsigned long i = 0; i < n; i++) {
        id nm = msg(msg(arr, "objectAtIndex:", i), "name");
        sets += std::string(sets.empty() ? "" : ",") + "\"" + msg<const char*>(nm, "UTF8String") + "\"";
      }
      const char* points[] = {"stage", "draw", "blit", "dispatch", "tileDispatch"};  // MTLCounterSamplingPoint
      for (unsigned long i = 0; i < 5; i++)
        if (msg<bool>(dev, "supportsCounterSampling:", i)) at += std::string(at.empty() ? "" : ",") + "\"" + points[i] + "\"";
    }
  }
  std::string clean;
  for (char ch : name) if (ch != '"' && ch != '\\') clean += ch;
  return "{\"type\":\"gpuDevice\",\"name\":\"" + clean + "\",\"timestamps\":\"per pass\",\"quantized\":false,\"metalCounterSets\":[" + sets +
         "],\"metalSampleAt\":[" + at + "]}";
}
static void stampsReport();
static void stampsExit() {  // the contexts still open: their last times, then the records
  std::lock_guard<std::recursive_mutex> lock_(mu);
  for (auto& [h, o] : objs)
    if (o.kind == CTX) {
      Ctx* c = (Ctx*)o.p;
      stampsFlush(c), stampsPoll(c, true);
    }
  stampsReport();
}
static void stampsReport() {  // as the program exits: each pipeline's passes, and frames' GPU time
  static auto record = (void (*)(const char*))dlsym(RTLD_DEFAULT, "wika_profile_record");
  if (!record) return;
  if (!gpuDeviceInfo.empty()) record(gpuDeviceInfo.c_str());
  for (size_t i = 0; i < passSums.size(); i++) {
    const PassSum& p = passSums[i];
    if (!p.n) continue;
    char b[400];
    snprintf(b, sizeof b, "{\"type\":\"gpuPass\",\"name\":\"%s\",\"passes\":%llu,\"ms\":%.4f,\"meanUs\":%.2f,\"maxUs\":%.2f}", stampNames[i].c_str(),
             (unsigned long long)p.n, p.us / 1000, p.us / p.n, p.maxUs);
    record(b);
  }
  std::vector<double> fs;
  for (double us : frameGpuUs) if (us > 0) fs.push_back(us);
  if (fs.empty()) return;
  std::sort(fs.begin(), fs.end());
  char b[300];
  snprintf(b, sizeof b, "{\"type\":\"gpuFrames\",\"n\":%zu,\"us\":{\"p50\":%.1f,\"p95\":%.1f,\"max\":%.1f}}", fs.size(), fs[fs.size() / 2],
           fs[std::min(fs.size() - 1, fs.size() * 95 / 100)], fs.back());
  record(b);
}

// a pipeline's name in the profile's pass times: its gpu fn's (else its entry point's)
API void fg_label(int64_t g, int64_t pipeline, const char* name) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* p = c ? get(g, pipeline, COMPUTE, RENDER) : nullptr;
  if (p && c->stamps && name && *name) p->stampName = stampName(name);
}
// WIKA_GPU_ABLATE (wika --gpu-ablate's runs): 1 fragment (render pipelines shade nothing), 2 quarter (the frame's draws
// cover a quarter of its pixels), else 0
static int gpuAblate() {
  static int a = [] {
    const char* e = getenv("WIKA_GPU_ABLATE");
    return !e ? 0 : !strcmp(e, "fragment") ? 1 : !strcmp(e, "quarter") ? 2 : 0;
  }();
  return a;
}

// ---- waiting and error scopes
static bool wait(Ctx* c, WGPUFuture f) {
  WGPUFutureWaitInfo w{f, false};
  WGPUWaitStatus s = wgpuInstanceWaitAny(c->inst, 1, &w, UINT64_MAX);
  return s == WGPUWaitStatus_Success && w.completed ? true : fail("waiting on the GPU failed");
}
static void push(Ctx* c) {
  wgpuDevicePushErrorScope(c->dev, WGPUErrorFilter_Internal);
  wgpuDevicePushErrorScope(c->dev, WGPUErrorFilter_OutOfMemory);
  wgpuDevicePushErrorScope(c->dev, WGPUErrorFilter_Validation);
}
static std::string pop(Ctx* c) {  // the first error of the three scopes, "" if none
  std::string first;
  for (int i = 0; i < 3; i++) {
    std::string m;
    WGPUPopErrorScopeCallbackInfo cb{nullptr, WGPUCallbackMode_WaitAnyOnly,
                                     [](WGPUPopErrorScopeStatus s, WGPUErrorType t, WGPUStringView msg, void* u, void*) {
                                       if (s != WGPUPopErrorScopeStatus_Success) *(std::string*)u = "error scope: " + str(msg);
                                       else if (t != WGPUErrorType_NoError) *(std::string*)u = str(msg);
                                       if (s == WGPUPopErrorScopeStatus_Success && t != WGPUErrorType_NoError && ((std::string*)u)->empty())
                                         *(std::string*)u = "GPU error";
                                     },
                                     &m, nullptr};
    if (!wait(c, wgpuDevicePopErrorScope(c->dev, cb)) && m.empty()) m = err;
    if (first.empty()) first = m;
  }
  return first;
}
template <class F> static bool scoped(Ctx* c, F f) {  // run f inside error scopes; false (and the error) if it made one
  push(c);
  bool ok = f();
  std::string m = pop(c);
  return !m.empty() ? fail(m) : ok;
}
static bool submit(Ctx* c, WGPUCommandEncoder enc) {
  count(C_SUBMITS, 1);
  WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
  wgpuQueueSubmit(c->queue, 1, &cmd);
  wgpuCommandBufferRelease(cmd), wgpuCommandEncoderRelease(enc);
  return true;
}
static bool mapRead(Ctx* c, WGPUBuffer b, uint64_t size) {  // (a readback: the CPU waits for the GPU's work so far)
  count(C_READBACKS, 1);
  struct Waited { int64_t t0; ~Waited() { if (profileAdd) count(C_READ_WAIT_US, nowUs() - t0); } } waited{profileAdd ? nowUs() : 0};
  std::string m;
  bool ok = false;
  WGPUBufferMapCallbackInfo cb{nullptr, WGPUCallbackMode_WaitAnyOnly,
                               [](WGPUMapAsyncStatus s, WGPUStringView msg, void* u1, void* u2) {
                                 *(bool*)u1 = s == WGPUMapAsyncStatus_Success;
                                 if (s != WGPUMapAsyncStatus_Success) *(std::string*)u2 = str(msg);
                               },
                               &ok, &m};
  if (!wait(c, wgpuBufferMapAsync(b, WGPUMapMode_Read, 0, size, cb))) return false;
  return ok ? true : fail("mapping for reading failed: " + m);
}
static WGPUBuffer staging(Ctx* c, uint64_t size) {
  WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
  d.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst, d.size = size;
  return wgpuDeviceCreateBuffer(c->dev, &d);
}

// "12 0 15": handles (0: none), each a live k of context g, into out
static bool handles(int64_t g, const char* s, Kind k, std::vector<void*>& out, const char* what) {
  for (const char* p = s ? s : ""; *p;) {
    while (*p == ' ') p++;
    if (!*p) break;
    char* end;
    long long h = strtoll(p, &end, 10);
    if (end == p) return fail(std::string(what) + ": \"" + s + "\" is not a list of handles");
    p = end;
    if (h == 0) { out.push_back(nullptr); continue; }
    Obj* o = get(g, h, k);
    if (!o) return fail(std::string(what) + ": " + std::to_string(out.size()) + ": " + err);
    out.push_back(o->p);
  }
  return true;
}
// a pipeline's layout of its groups' layouts (handles), or null for "auto" (none given)
// The uniform buffer standing in for immediates (a pipeline's "u<bytes>"): 256 bytes, bound at a dynamic offset
static const uint32_t IMM_UNIFORM = 256;
static bool immUniform(Ctx* c) {
  if (c->immBind) return true;
  return scoped(c, [&] {
    WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    e.binding = 0, e.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
    e.buffer.type = WGPUBufferBindingType_Uniform, e.buffer.hasDynamicOffset = true;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 1, ld.entries = &e;
    c->immLayout = wgpuDeviceCreateBindGroupLayout(c->dev, &ld);
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst, bd.size = IMM_UNIFORM;
    c->immBuf = wgpuDeviceCreateBuffer(c->dev, &bd);
    WGPUBindGroupEntry be = WGPU_BIND_GROUP_ENTRY_INIT;
    be.binding = 0, be.buffer = c->immBuf, be.offset = 0, be.size = IMM_UNIFORM;
    WGPUBindGroupDescriptor gd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    gd.layout = c->immLayout, gd.entryCount = 1, gd.entries = &be;
    c->immBind = wgpuDeviceCreateBindGroup(c->dev, &gd);
    return c->immBind != nullptr;
  });
}
// A pipeline's layout: its groups' layouts (handles), then "r" if it reads the device's resource table, and "i<bytes>"
// for immediates the device's, or "u<bytes>" for immediates in a uniform bound after them; null for "auto" (none given)
static bool pipelineLayout(Ctx* c, int64_t g, const char* layouts, WGPUPipelineLayout& pl, const char* what, uint32_t& imm, bool& uniform, uint32_t& group) {
  std::vector<void*> ls;
  pl = nullptr, imm = 0, uniform = false;
  std::string hs;
  bool table = false;
  for (const char* p = layouts ? layouts : ""; *p;) {
    while (*p == ' ') p++;
    const char* q = p;
    while (*q && *q != ' ') q++;
    std::string t(p, q);
    p = q;
    if (t.empty()) break;
    if (t == "r") {
      if (!c->tables) return fail(std::string(what) + ": this device has no resource tables (gpu.open's bindless)");
      table = true;
    } else if (t[0] == 'i' || t[0] == 'u') {
      uniform = t[0] == 'u';
      long n = strtol(t.c_str() + 1, nullptr, 10);
      if (n <= 0 || n % 4 || n > (uniform ? (long)IMM_UNIFORM : (long)c->immMax))
        return fail(std::string(what) + ": immediates of " + std::to_string(n) + " bytes: a multiple of 4, at most " +
                    std::to_string(uniform ? IMM_UNIFORM : c->immMax));
      imm = (uint32_t)n;
      if (uniform && !immUniform(c)) return false;
    } else hs += t + " ";
  }
  if (!handles(g, hs.c_str(), LAYOUT, ls, what)) return false;
  if (ls.empty() && !imm && !table) return true;
  for (size_t i = 0; i < ls.size(); i++)
    if (!ls[i]) return fail(std::string(what) + ": group " + std::to_string(i) + " has no layout");
  group = (uint32_t)ls.size();
  if (uniform) ls.push_back(c->immLayout);
  WGPUPipelineLayoutDescriptor d = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  d.bindGroupLayoutCount = ls.size(), d.bindGroupLayouts = (const WGPUBindGroupLayout*)ls.data();
  if (!uniform) d.immediateSize = imm;
  WGPUPipelineLayoutResourceTable rt = WGPU_PIPELINE_LAYOUT_RESOURCE_TABLE_INIT;
  rt.usesResourceTable = table;
  if (table) d.nextInChain = &rt.chain;
  bool ok = scoped(c, [&] { return (pl = wgpuDeviceCreatePipelineLayout(c->dev, &d)) != nullptr; });
  if (!ok && pl) wgpuPipelineLayoutRelease(pl), pl = nullptr;
  return ok;
}

// ---- frames
static bool viewSize(Ctx* c, uint32_t& w, uint32_t& h) {  // the content view's size in pixels; updates the layer's scale
  Rect b = msg<Rect>(c->view, "bounds");
  double s = msg<double>(c->win, "backingScaleFactor");
  if (s <= 0) s = 1;
  if (s != c->scale) c->scale = s, msg<void>(c->layer, "setContentsScale:", s);
  w = (uint32_t)std::max(1l, lround(b.w * s)), h = (uint32_t)std::max(1l, lround(b.h * s));
  return true;
}
static void configure(Ctx* c, uint32_t w, uint32_t h) {
  WGPUSurfaceConfiguration cfg = WGPU_SURFACE_CONFIGURATION_INIT;
  cfg.device = c->dev, cfg.format = c->format, cfg.usage = WGPUTextureUsage_RenderAttachment;
  cfg.width = w, cfg.height = h, cfg.presentMode = WGPUPresentMode_Fifo, cfg.alphaMode = WGPUCompositeAlphaMode_Auto;
  wgpuSurfaceConfigure(c->surface, &cfg);
  c->w = w, c->h = h;
}
static void ensureDepth(Ctx* c) {  // a depth buffer the size of the frame
  if (c->depth && c->dw == c->w && c->dh == c->h) return;
  if (c->depthView) wgpuTextureViewRelease(c->depthView);
  if (c->depth) wgpuTextureRelease(c->depth);
  WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
  td.size = {c->w, c->h, 1}, td.format = WGPUTextureFormat_Depth24Plus, td.usage = WGPUTextureUsage_RenderAttachment;
  c->depth = wgpuDeviceCreateTexture(c->dev, &td);
  c->depthView = wgpuTextureCreateView(c->depth, nullptr);
  c->dw = c->w, c->dh = c->h;
}
// a pipeline's immediates for the draw or dispatch about to be encoded: false (and why) if fg_immediates gave too few
static bool immFor(Ctx* c, const Obj* p, const char* what) {
  if (!p->imm) return true;
  if (c->imm.size() < p->imm) return fail(std::string(what) + ": this pipeline takes " + std::to_string(p->imm) + " bytes of immediates, and fg_immediates gave " + std::to_string(c->imm.size()));
  if (p->immUniform) wgpuQueueWriteBuffer(c->queue, c->immBuf, 0, c->imm.data(), p->imm);  // (before the pass it goes with)
  return true;
}
// one render pass, submitted: into the frame, or the textures fg_frameto chose (the first pass of either clears them)
static bool pass(Ctx* c, WGPURenderPipeline pipe, const std::vector<WGPUBindGroup>& binds, WGPUBuffer vbuf, uint32_t count, const Obj* po = nullptr, WGPUResourceTable table = nullptr, WGPUBuffer args = nullptr, uint64_t argsAt = 0) {
  bool cleared = c->onTex ? c->texCleared : c->cleared;
  std::vector<WGPURenderPassColorAttachment> as;
  std::vector<WGPUTextureView> views = c->onTex ? c->texColors : std::vector<WGPUTextureView>{c->texView};
  for (size_t i = 0; i < views.size(); i++) {
    WGPURenderPassColorAttachment a = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    bool uint = c->onTex && i < c->texUint.size() && c->texUint[i];  // (an r32uint target clears to 0)
    a.view = views[i], a.loadOp = cleared ? WGPULoadOp_Load : WGPULoadOp_Clear, a.storeOp = WGPUStoreOp_Store;
    a.clearValue = !c->onTex ? c->clear : uint ? WGPUColor{0, 0, 0, 0} : c->texClear;
    as.push_back(a);
  }
  if (!c->onTex) ensureDepth(c);
  WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c->dev, nullptr);
  WGPURenderPassDepthStencilAttachment da = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
  da.view = c->onTex ? c->texDepth : c->depthView, da.depthLoadOp = cleared ? WGPULoadOp_Load : WGPULoadOp_Clear, da.depthStoreOp = WGPUStoreOp_Store;
  da.depthClearValue = 1;
  WGPURenderPassDescriptor rp = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  rp.colorAttachmentCount = as.size(), rp.colorAttachments = as.data(), rp.depthStencilAttachment = &da;
  WGPUPassTimestampWrites tw;
  if (po) rp.timestampWrites = stampFor(c, po->stampName, tw);
  WGPURenderPassEncoder p = wgpuCommandEncoderBeginRenderPass(enc, &rp);
  if (pipe && gpuAblate() == 2 && !c->onTex)  // WIKA_GPU_ABLATE=quarter: the frame's draws shade its top-left quarter
    wgpuRenderPassEncoderSetViewport(p, 0, 0, c->w / 2.f, c->h / 2.f, 0, 1);
  if (pipe) {
    wgpuRenderPassEncoderSetPipeline(p, pipe);
    for (size_t i = 0; i < binds.size(); i++)
      if (binds[i]) wgpuRenderPassEncoderSetBindGroup(p, (uint32_t)i, binds[i], 0, nullptr);
    if (table) wgpuRenderPassEncoderSetResourceTable(p, table);
    if (po && po->imm) {
      uint32_t zero = 0;
      if (po->immUniform) wgpuRenderPassEncoderSetBindGroup(p, po->immGroup, c->immBind, 1, &zero);
      else wgpuRenderPassEncoderSetImmediates(p, 0, c->imm.data(), po->imm);
    }
    if (vbuf) wgpuRenderPassEncoderSetVertexBuffer(p, 0, vbuf, 0, WGPU_WHOLE_SIZE);
    if (args) wgpuRenderPassEncoderDrawIndirect(p, args, argsAt);  // (its count, instances, first vertex and instance)
    else wgpuRenderPassEncoderDraw(p, count, 1, 0, 0);
  }
  wgpuRenderPassEncoderEnd(p), wgpuRenderPassEncoderRelease(p);
  return submit(c, enc);
}
static bool clearFrame(Ctx* c) {  // a frame with no draws still clears
  if (!c->frame || c->cleared) return true;
  bool on = c->onTex;  // (the frame's, while drawing into textures)
  c->onTex = false;
  bool ok = scoped(c, [&] { return pass(c, nullptr, {}, nullptr, 0); });
  c->onTex = on;
  return c->cleared = ok, ok;
}
static void stampsFlush(Ctx* c);
static void stampsPoll(Ctx* c, bool all);
static void endFrame(Ctx* c) {  // window: present and give the texture back
  if (!c->frame || c->headless) return;
  clearFrame(c);
  {
    Pool pool;
    wgpuSurfacePresent(c->surface);
  }
  stampsFlush(c), stampsPoll(c, false);
  wgpuTextureViewRelease(c->texView), wgpuTextureRelease(c->tex);
  c->texView = nullptr, c->tex = nullptr, c->frame = false;
}
static int64_t windowCtx;  // the context drawing to wika's window (one at a time)
using OnPresent = void (*)(void (*)(void*), void*);
static OnPresent wikaOnPresent() { return (OnPresent)dlsym(RTLD_DEFAULT, "wika_on_present"); }  // wika's, when it has it
static void onPresent(void* arg) {  // registered with wika's present(): each frame it shows is ours
  LOCK;
  auto it = objs.find((int64_t)(intptr_t)arg);
  if (it != objs.end() && it->second.kind == CTX) endFrame((Ctx*)it->second.p);
}

// ---- opening and closing
static void stampsClose(Ctx* c);
static void closeCtx(Ctx* c) {
  stampsClose(c);
  if (c->frame && !c->headless) wgpuTextureViewRelease(c->texView), wgpuTextureRelease(c->tex);
  if (c->targetView) wgpuTextureViewRelease(c->targetView);
  if (c->target) wgpuTextureRelease(c->target);
  if (c->depthView) wgpuTextureViewRelease(c->depthView);
  if (c->depth) wgpuTextureRelease(c->depth);
  if (c->ownDepthView) wgpuTextureViewRelease(c->ownDepthView);
  if (c->ownDepth) wgpuTextureRelease(c->ownDepth);
  if (c->immBind) wgpuBindGroupRelease(c->immBind);
  if (c->immBuf) wgpuBufferRelease(c->immBuf);
  if (c->immLayout) wgpuBindGroupLayoutRelease(c->immLayout);
  if (c->surface) {
    if (c->w) wgpuSurfaceUnconfigure(c->surface);
    wgpuSurfaceRelease(c->surface);
  }
  if (c->view) {  // give the view its own layer back (wika's pixel buffer draws into it)
    Pool pool;
    msg<void>(c->view, "setLayer:", c->oldLayer), msg<void>(c->view, "setWantsLayer:", true);
    if (c->oldLayer) msg<void>(c->oldLayer, "release");
    msg<void>(c->layer, "release");
  }
  if (c->queue) wgpuQueueRelease(c->queue);
  if (c->dev) wgpuDeviceDestroy(c->dev), wgpuDeviceRelease(c->dev);
  if (c->adapter) wgpuAdapterRelease(c->adapter);
  if (c->inst) wgpuInstanceProcessEvents(c->inst), wgpuInstanceRelease(c->inst);
  delete c;
}
static bool openWindow(Ctx* c) {  // a CAMetalLayer in wika's window (src/gfx.cpp), and a surface on it
  Pool pool;
  id app = objc_getClass("NSApplication") ? msg(objc_getClass("NSApplication"), "sharedApplication") : nullptr;
  id wins = app ? msg(app, "windows") : nullptr;
  if (!wins || !msg<unsigned long>(wins, "count")) return fail("call window(w, h) before gpu.open()");
  id metal = objc_getClass("CAMetalLayer");
  if (!metal) return fail("CAMetalLayer is not available");
  c->win = msg(wins, "objectAtIndex:", 0ul), c->view = msg(c->win, "contentView");
  c->oldLayer = msg(c->view, "layer");
  if (c->oldLayer) msg(c->oldLayer, "retain");  // wika may still hold it (and gets it back when the context is released)
  c->layer = msg(msg(metal, "alloc"), "init");
  msg<void>(c->view, "setLayer:", c->layer), msg<void>(c->view, "setWantsLayer:", true);  // layer-hosting
  WGPUSurfaceSourceMetalLayer src = WGPU_SURFACE_SOURCE_METAL_LAYER_INIT;
  src.layer = c->layer;
  WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
  sd.nextInChain = &src.chain;
  c->surface = wgpuInstanceCreateSurface(c->inst, &sd);
  return c->surface ? true : fail("could not make a surface for the window");
}
static bool chooseFormat(Ctx* c) {  // the surface's preferred format, a plain (not sRGB) 8-bit one if it offers it
  WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
  if (wgpuSurfaceGetCapabilities(c->surface, c->adapter, &caps) != WGPUStatus_Success || !caps.formatCount)
    return fail("the window's surface reports no formats");
  c->format = caps.formats[0];
  for (size_t i = 0; i < caps.formatCount; i++)
    if (caps.formats[i] == WGPUTextureFormat_BGRA8Unorm || caps.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
      c->format = caps.formats[i];
      break;
    }
  wgpuSurfaceCapabilitiesFreeMembers(caps);
  return true;
}
static bool openDevice(Ctx* c) {
  WGPUInstanceFeatureName feature = WGPUInstanceFeatureName_TimedWaitAny;
  WGPUInstanceDescriptor id_ = WGPU_INSTANCE_DESCRIPTOR_INIT;
  id_.requiredFeatureCount = 1, id_.requiredFeatures = &feature;
  if (!(c->inst = wgpuCreateInstance(&id_))) return fail("could not create a WebGPU instance");
  if (!c->headless && !openWindow(c)) return false;

  WGPURequestAdapterOptions ao = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
  ao.powerPreference = WGPUPowerPreference_HighPerformance, ao.compatibleSurface = c->surface;
  std::string m;
  WGPURequestAdapterCallbackInfo acb{nullptr, WGPUCallbackMode_WaitAnyOnly,
                                     [](WGPURequestAdapterStatus s, WGPUAdapter a, WGPUStringView msg, void* u1, void* u2) {
                                       if (s == WGPURequestAdapterStatus_Success) *(WGPUAdapter*)u1 = a;
                                       else *(std::string*)u2 = str(msg);
                                     },
                                     &c->adapter, &m};
  if (!wait(c, wgpuInstanceRequestAdapter(c->inst, &ao, acb))) return false;
  if (!c->adapter) return fail("no GPU adapter" + (m.empty() ? "" : ": " + m));

  WGPULimits limits = WGPU_LIMITS_INIT;  // all the adapter offers (big storage buffers for compute)
  bool haveLimits = wgpuAdapterGetLimits(c->adapter, &limits) == WGPUStatus_Success;
  WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
  dd.requiredLimits = haveLimits ? &limits : nullptr;
  dd.deviceLostCallbackInfo = {nullptr, WGPUCallbackMode_AllowSpontaneous,
                               [](WGPUDevice const*, WGPUDeviceLostReason r, WGPUStringView msg, void*, void*) {
                                 if (r != WGPUDeviceLostReason_Destroyed && r != WGPUDeviceLostReason_CallbackCancelled)
                                   note("GPU device lost: " + str(msg));
                               },
                               nullptr, nullptr};
  dd.uncapturedErrorCallbackInfo = {nullptr, [](WGPUDevice const*, WGPUErrorType, WGPUStringView msg, void*, void*) { note(str(msg)); },
                                    nullptr, nullptr};
  m.clear();
  WGPUFeatureName tableFeature = WGPUFeatureName_ChromiumExperimentalSamplingResourceTable;
  const char* unsafe[] = {"allow_unsafe_apis"};
  WGPUDawnTogglesDescriptor toggles = WGPU_DAWN_TOGGLES_DESCRIPTOR_INIT;
  toggles.enabledToggleCount = 1, toggles.enabledToggles = unsafe;
  std::vector<WGPUFeatureName> features;  // what the adapter has of those gpu fns may use (f16, subgroups)
  for (WGPUFeatureName f : {WGPUFeatureName_ShaderF16, WGPUFeatureName_Subgroups})
    if (wgpuAdapterHasFeature(c->adapter, f)) features.push_back(f);
  // wika --profile: each pass timed, where the adapter can, to the GPU's own resolution (Dawn rounds to 100 us unless told not to)
  const char* exact[] = {"timestamp_quantization"};
  if (profiling() && wgpuAdapterHasFeature(c->adapter, WGPUFeatureName_TimestampQuery)) {
    features.push_back(WGPUFeatureName_TimestampQuery);
    toggles.disabledToggleCount = 1, toggles.disabledToggles = exact, dd.nextInChain = &toggles.chain;
  }
  size_t plain = features.size();
  if (c->wantTables) features.push_back(tableFeature), dd.nextInChain = &toggles.chain;
  else toggles.enabledToggleCount = 0;
  dd.requiredFeatureCount = features.size(), dd.requiredFeatures = features.data();
  WGPURequestDeviceCallbackInfo dcb{nullptr, WGPUCallbackMode_WaitAnyOnly,
                                    [](WGPURequestDeviceStatus s, WGPUDevice d, WGPUStringView msg, void* u1, void* u2) {
                                      if (s == WGPURequestDeviceStatus_Success) *(WGPUDevice*)u1 = d;
                                      else *(std::string*)u2 = str(msg);
                                    },
                                    &c->dev, &m};
  if (!wait(c, wgpuAdapterRequestDevice(c->adapter, &dd, dcb))) return false;
  if (!c->dev && c->wantTables) {  // no resource tables here: the device without them
    dd.requiredFeatureCount = plain, toggles.enabledToggleCount = 0, m.clear();
    if (!toggles.disabledToggleCount) dd.nextInChain = nullptr;
    if (!wait(c, wgpuAdapterRequestDevice(c->adapter, &dd, dcb))) return false;
  }
  if (!c->dev) return fail("could not open the GPU device" + (m.empty() ? "" : ": " + m));
  c->queue = wgpuDeviceGetQueue(c->dev);
  c->tables = wgpuDeviceHasFeature(c->dev, tableFeature);
  if (wgpuDeviceHasFeature(c->dev, WGPUFeatureName_TimestampQuery)) {
    stampsOpen(c);
    static bool reported;
    if (!reported) reported = true, gpuDeviceInfo = deviceInfo(c), atexit(stampsExit);
  }
  c->f16 = wgpuDeviceHasFeature(c->dev, WGPUFeatureName_ShaderF16);
  if (wgpuDeviceHasFeature(c->dev, WGPUFeatureName_Subgroups)) {
    WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(c->adapter, &info) == WGPUStatus_Success) c->subMin = info.subgroupMinSize, c->subMax = info.subgroupMaxSize;
    wgpuAdapterInfoFreeMembers(info);
    if (!c->subMin) c->subMin = 4, c->subMax = 128;  // (sizes unknown: WebGPU's bounds)
  }
  {
    WGPULimits l = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(c->dev, &l) == WGPUStatus_Success && l.maxSampledTexturesPerShaderStage != WGPU_LIMIT_U32_UNDEFINED) c->sampled = l.maxSampledTexturesPerShaderStage;
  }
  if (wgpuInstanceHasWGSLLanguageFeature(c->inst, WGPUWGSLLanguageFeatureName_ImmediateAddressSpace)) {
    WGPULimits l = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(c->dev, &l) == WGPUStatus_Success && l.maxImmediateSize != WGPU_LIMIT_U32_UNDEFINED) c->immMax = l.maxImmediateSize;
  }

  if (c->headless) {
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst | WGPUTextureUsage_TextureBinding;
    td.size = {c->w, c->h, 1}, td.format = WGPUTextureFormat_RGBA8Unorm;
    return scoped(c, [&] {
      c->target = wgpuDeviceCreateTexture(c->dev, &td);
      c->targetView = wgpuTextureCreateView(c->target, nullptr);
      return true;
    });
  }
  if (!chooseFormat(c)) return false;
  Pool pool;
  uint32_t w, h;
  viewSize(c, w, h);
  return scoped(c, [&] { return configure(c, w, h), true; });
}

API const char* fg_error(void) {
  static thread_local std::string shown;
  shown = std::move(err), err.clear();
  std::lock_guard l(pendMu);
  if (!pending.empty()) shown += (shown.empty() ? "" : "\n") + pending, pending.clear();
  return shown.c_str();
}

// flags: 1 headless (a w x h picture, not the window), 2 the device's resource tables if it has them (Dawn's,
// experimental: the device allows unsafe APIs)
API int64_t fg_open(int w, int h, int flags) {
  LOCK;
  int headless = flags & 1;
  if (headless && (w <= 0 || h <= 0 || w > 16384 || h > 16384)) return fail("fg_open: the size must be 1..16384 by 1..16384"), 0;
  if (!headless && !pthread_main_np()) return fail("gpu.open() on the window must run on the main thread (the main isolate)"), 0;
  if (!headless && windowCtx) return fail("the window already has a GPU context: release it first"), 0;
  Ctx* c = new Ctx;
  c->headless = headless != 0, c->w = headless ? w : 0, c->h = headless ? h : 0, c->wantTables = (flags & 2) != 0;
  if (!openDevice(c)) {
    std::string m = err;
    closeCtx(c);
    return fail(m), 0;
  }
  int64_t g = add(CTX, 0, c);
  if (!c->headless) {
    windowCtx = g;
    if (auto f = wikaOnPresent()) f(onPresent, (void*)(intptr_t)g);  // wika's present() shows our frames from now on
  }
  return g;
}

API void fg_release(int64_t hd) {
  LOCK;
  auto it = objs.find(hd);
  if (it == objs.end()) return (void)fail(hd > 0 && hd < nextId ? "already released" : "not a GPU handle");
  Obj o = it->second;
  objs.erase(it);
  if (o.kind != CTX) return flowRecord(o), releaseObj(o);
  for (auto i = objs.begin(); i != objs.end();)  // everything it made goes with it
    if (i->second.g == hd) flowRecord(i->second), releaseObj(i->second), i = objs.erase(i);
    else ++i;
  if (hd == windowCtx) {
    windowCtx = 0;
    if (auto f = wikaOnPresent()) f(nullptr, nullptr);  // and present() shows wika's pixel buffer again
  }
  closeCtx((Ctx*)o.p);
}

API int64_t fg_buffer(int64_t g, const void* data, int64_t bytes, int usage) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  if (bytes < 0) return fail("fg_buffer: a negative size"), 0;
  if (usage & ~15) return fail("fg_buffer: usage bits are 1 vertex, 2 index, 4 uniform, 8 storage"), 0;
  WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
  d.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
  if (usage & 1) d.usage |= WGPUBufferUsage_Vertex;
  if (usage & 2) d.usage |= WGPUBufferUsage_Index;
  if (usage & 4) d.usage |= WGPUBufferUsage_Uniform;
  if (usage & 8) d.usage |= WGPUBufferUsage_Storage | WGPUBufferUsage_Indirect;  // (a compute fn may write a draw's)
  uint64_t align = usage & 4 ? 16 : 4;
  d.size = std::max<uint64_t>(align, ((uint64_t)bytes + align - 1) / align * align);
  d.mappedAtCreation = data && bytes > 0;
  WGPUBuffer b = nullptr;
  bool ok = scoped(c, [&] {
    if (!(b = wgpuDeviceCreateBuffer(c->dev, &d))) return fail("fg_buffer: out of memory");
    if (d.mappedAtCreation) {
      if (void* p = wgpuBufferGetMappedRange(b, 0, d.size)) memcpy(p, data, bytes);
      wgpuBufferUnmap(b);
    }
    return true;
  });
  if (!ok) return b ? wgpuBufferRelease(b) : void(), 0;
  count(C_BUFFERS, 1);
  if (d.mappedAtCreation) count(C_UPLOADS, 1), count(C_UPLOAD_BYTES, bytes);
  int64_t h = add(BUF, g, b, d.size);
  objs[h].made = d.mappedAtCreation;
  return h;
}

API void fg_write(int64_t g, int64_t buf, const void* data, int64_t bytes) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* b = c ? get(g, buf, BUF) : nullptr;
  if (!b || bytes <= 0) return;
  if (!data) return (void)fail("fg_write: no data");
  if ((uint64_t)bytes > b->size) return (void)fail("fg_write: " + std::to_string(bytes) + " bytes into a buffer of " + std::to_string(b->size));
  count(C_UPLOADS, 1), count(C_UPLOAD_BYTES, bytes);
  if (b->flow) b->flow->cpuWrites++, b->flow->cpuWriteBytes += bytes;
  scoped(c, [&] {
    if (bytes % 4 == 0) return wgpuQueueWriteBuffer(c->queue, (WGPUBuffer)b->p, 0, data, bytes), true;
    std::vector<uint8_t> padded((bytes + 3) / 4 * 4);  // writes are whole words: the last one's tail is zeroed
    memcpy(padded.data(), data, bytes);
    return wgpuQueueWriteBuffer(c->queue, (WGPUBuffer)b->p, 0, padded.data(), padded.size()), true;
  });
}

// bytes of data into a buffer from offset (a multiple of 4), the rest as it was
API void fg_writeAt(int64_t g, int64_t buf, int64_t offset, const void* data, int64_t bytes) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* b = c ? get(g, buf, BUF) : nullptr;
  if (!b || bytes <= 0) return;
  if (!data) return (void)fail("fg_writeAt: no data");
  if (offset < 0 || offset % 4) return (void)fail("fg_writeAt: an offset is a multiple of 4, got " + std::to_string(offset));
  if ((uint64_t)(offset + bytes) > b->size) return (void)fail("fg_writeAt: " + std::to_string(bytes) + " bytes from " + std::to_string(offset) + " into a buffer of " + std::to_string(b->size));
  count(C_UPLOADS, 1), count(C_UPLOAD_BYTES, bytes);
  if (b->flow) b->flow->cpuWrites++, b->flow->cpuWriteBytes += bytes;
  scoped(c, [&] {
    if (bytes % 4 == 0) return wgpuQueueWriteBuffer(c->queue, (WGPUBuffer)b->p, offset, data, bytes), true;
    std::vector<uint8_t> padded((bytes + 3) / 4 * 4);
    memcpy(padded.data(), data, bytes);
    return wgpuQueueWriteBuffer(c->queue, (WGPUBuffer)b->p, offset, padded.data(), padded.size()), true;
  });
}

// bytes of buffer src from srcOffset into buffer dst at dstOffset (each a multiple of 4), on the GPU, after what was
// sent before
API void fg_copy(int64_t g, int64_t src, int64_t srcOffset, int64_t dst, int64_t dstOffset, int64_t bytes) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* s = c ? get(g, src, BUF) : nullptr;
  Obj* d = c ? get(g, dst, BUF) : nullptr;
  if (!s || !d || bytes <= 0) return;
  if (srcOffset < 0 || dstOffset < 0 || srcOffset % 4 || dstOffset % 4 || bytes % 4) return (void)fail("fg_copy: offsets and sizes are multiples of 4");
  if ((uint64_t)(srcOffset + bytes) > s->size || (uint64_t)(dstOffset + bytes) > d->size)
    return (void)fail("fg_copy: " + std::to_string(bytes) + " bytes from " + std::to_string(srcOffset) + " of " + std::to_string(s->size) + " into " + std::to_string(dstOffset) + " of " + std::to_string(d->size));
  scoped(c, [&] {
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c->dev, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, (WGPUBuffer)s->p, srcOffset, (WGPUBuffer)d->p, dstOffset, bytes);
    return submit(c, enc);
  });
}

API int64_t fg_read(int64_t g, int64_t buf, void* out, int64_t bytes) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* b = c ? get(g, buf, BUF) : nullptr;
  if (!b) return -1;
  if (bytes < 0 || (uint64_t)bytes > b->size) return fail("fg_read: " + std::to_string(bytes) + " bytes from a buffer of " + std::to_string(b->size)), -1;
  if (bytes == 0) return 0;
  if (!out) return fail("fg_read: nowhere to read into"), -1;
  count(C_READ_BYTES, bytes);
  if (!b->readBack) b->readBack = true, count(C_BUFFERS_READ, 1);
  if (b->flow) b->flow->cpuReads++;
  uint64_t size = ((uint64_t)bytes + 3) / 4 * 4;
  WGPUBuffer st = nullptr;
  bool ok = scoped(c, [&] {
    st = staging(c, size);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c->dev, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, (WGPUBuffer)b->p, 0, st, 0, size);
    return submit(c, enc);
  });
  ok = ok && mapRead(c, st, size);
  if (ok) {
    const void* p = wgpuBufferGetConstMappedRange(st, 0, size);
    ok = p ? (memcpy(out, p, bytes), true) : fail("fg_read: the mapped buffer has no memory");
    wgpuBufferUnmap(st);
  }
  if (st) wgpuBufferRelease(st);
  return ok ? bytes : -1;
}

API int64_t fg_shader(int64_t g, const char* wgsl) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  if (!wgsl) return fail("fg_shader: no source"), 0;
  WGPUShaderSourceWGSL src = WGPU_SHADER_SOURCE_WGSL_INIT;
  src.code = {wgsl, WGPU_STRLEN};
  WGPUShaderModuleDescriptor d = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  d.nextInChain = &src.chain;
  push(c);
  int64_t t0 = nowUs();
  WGPUShaderModule m = wgpuDeviceCreateShaderModule(c->dev, &d);
  std::string scopeErr = pop(c), msgs;  // the compiler's messages say where; the scope's error is the fallback
  WGPUCompilationInfoCallbackInfo cb{nullptr, WGPUCallbackMode_WaitAnyOnly,
                                     [](WGPUCompilationInfoRequestStatus s, WGPUCompilationInfo const* info, void* u, void*) {
                                       if (s != WGPUCompilationInfoRequestStatus_Success || !info) return;
                                       for (size_t i = 0; i < info->messageCount; i++) {
                                         const WGPUCompilationMessage& e = info->messages[i];
                                         if (e.type != WGPUCompilationMessageType_Error) continue;
                                         std::string& s = *(std::string*)u;
                                         s += (s.empty() ? "" : "\n") + std::to_string(e.lineNum) + ":" + std::to_string(e.linePos) + ": " + str(e.message);
                                       }
                                     },
                                     &msgs, nullptr};
  if (m) wait(c, wgpuShaderModuleGetCompilationInfo(m, cb));
  compiled("shader", t0);
  if (m && msgs.empty() && scopeErr.empty()) return add(SHADER, g, m);
  if (m) wgpuShaderModuleRelease(m);
  return fail(!msgs.empty() ? msgs : !scopeErr.empty() ? scopeErr : "fg_shader: could not compile"), 0;
}

API int64_t fg_compute(int64_t g, int64_t shader, const char* entry, const char* layouts) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* s = c ? get(g, shader, SHADER) : nullptr;
  if (!s) return 0;
  WGPUComputePipelineDescriptor d = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
  d.compute.module = (WGPUShaderModule)s->p, d.compute.entryPoint = sv(entry);
  uint32_t imm, group = 0;
  bool uniform;
  if (!pipelineLayout(c, g, layouts, d.layout, "fg_compute: layouts", imm, uniform, group)) return 0;
  WGPUComputePipeline p = nullptr;
  int64_t t0 = nowUs();
  bool ok = scoped(c, [&] { return (p = wgpuDeviceCreateComputePipeline(c->dev, &d)) != nullptr; });
  compiled(entry ? entry : "compute", t0);
  if (d.layout) wgpuPipelineLayoutRelease(d.layout);
  if (!ok) return p ? wgpuComputePipelineRelease(p) : void(), 0;
  int64_t h = add(COMPUTE, g, p);
  objs[h].imm = imm, objs[h].immUniform = uniform, objs[h].immGroup = group;
  if (c->stamps) objs[h].stampName = stampName(entry && *entry ? entry : "compute");
  return h;
}

static bool textureFormat(const std::string& n, WGPUTextureFormat& f, uint32_t& texel, const char* what);
static bool vertexFormat(const std::string& name, WGPUVertexFormat& f, uint64_t& size) {
  static const struct { const char* n; WGPUVertexFormat f; uint64_t size; } formats[] = {
      {"uint8", WGPUVertexFormat_Uint8, 1}, {"uint8x2", WGPUVertexFormat_Uint8x2, 2}, {"uint8x4", WGPUVertexFormat_Uint8x4, 4},
      {"sint8", WGPUVertexFormat_Sint8, 1}, {"sint8x2", WGPUVertexFormat_Sint8x2, 2}, {"sint8x4", WGPUVertexFormat_Sint8x4, 4},
      {"unorm8", WGPUVertexFormat_Unorm8, 1}, {"unorm8x2", WGPUVertexFormat_Unorm8x2, 2}, {"unorm8x4", WGPUVertexFormat_Unorm8x4, 4},
      {"snorm8", WGPUVertexFormat_Snorm8, 1}, {"snorm8x2", WGPUVertexFormat_Snorm8x2, 2}, {"snorm8x4", WGPUVertexFormat_Snorm8x4, 4},
      {"uint16", WGPUVertexFormat_Uint16, 2}, {"uint16x2", WGPUVertexFormat_Uint16x2, 4}, {"uint16x4", WGPUVertexFormat_Uint16x4, 8},
      {"sint16", WGPUVertexFormat_Sint16, 2}, {"sint16x2", WGPUVertexFormat_Sint16x2, 4}, {"sint16x4", WGPUVertexFormat_Sint16x4, 8},
      {"unorm16", WGPUVertexFormat_Unorm16, 2}, {"unorm16x2", WGPUVertexFormat_Unorm16x2, 4}, {"unorm16x4", WGPUVertexFormat_Unorm16x4, 8},
      {"snorm16", WGPUVertexFormat_Snorm16, 2}, {"snorm16x2", WGPUVertexFormat_Snorm16x2, 4}, {"snorm16x4", WGPUVertexFormat_Snorm16x4, 8},
      {"float16", WGPUVertexFormat_Float16, 2}, {"float16x2", WGPUVertexFormat_Float16x2, 4}, {"float16x4", WGPUVertexFormat_Float16x4, 8},
      {"float32", WGPUVertexFormat_Float32, 4}, {"float32x2", WGPUVertexFormat_Float32x2, 8},
      {"float32x3", WGPUVertexFormat_Float32x3, 12}, {"float32x4", WGPUVertexFormat_Float32x4, 16},
      {"uint32", WGPUVertexFormat_Uint32, 4}, {"uint32x2", WGPUVertexFormat_Uint32x2, 8},
      {"uint32x3", WGPUVertexFormat_Uint32x3, 12}, {"uint32x4", WGPUVertexFormat_Uint32x4, 16},
      {"sint32", WGPUVertexFormat_Sint32, 4}, {"sint32x2", WGPUVertexFormat_Sint32x2, 8},
      {"sint32x3", WGPUVertexFormat_Sint32x3, 12}, {"sint32x4", WGPUVertexFormat_Sint32x4, 16},
      {"unorm10-10-10-2", WGPUVertexFormat_Unorm10_10_10_2, 4}, {"snorm10-10-10-2", WGPUVertexFormat_Snorm10_10_10_2, 4},
      {"unorm8x4-bgra", WGPUVertexFormat_Unorm8x4BGRA, 4}};
  for (auto& e : formats)
    if (name == e.n) return f = e.f, size = e.size, true;
  return fail("fg_render: unknown vertex format \"" + name + "\" (float32, float32x2, uint32x4, unorm8x4, ...)");
}

API int64_t fg_render(int64_t g, int64_t shader, const char* vs, const char* fs, const char* attrs, int topology, const char* layouts) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* s = c ? get(g, shader, SHADER) : nullptr;
  if (!s) return 0;
  static const WGPUPrimitiveTopology topologies[] = {WGPUPrimitiveTopology_TriangleList, WGPUPrimitiveTopology_PointList,
                                                     WGPUPrimitiveTopology_LineList, WGPUPrimitiveTopology_TriangleStrip,
                                                     WGPUPrimitiveTopology_LineStrip};
  bool depth = topology & 8;  // 8: test and write the depth buffer (nearer fragments win)
  bool blend = topology & 16;
  topology &= ~24;
  if (topology < 0 || topology > 4) return fail("fg_render: topology is 0 triangle-list, 1 point-list, 2 line-list, 3 triangle-strip, 4 line-strip"), 0;
  // attrs: the vertex buffer's formats, then after a '|' what it draws into: color formats and a depth one (the frame's
  // format and depth24plus if none)
  std::string all = attrs ? attrs : "", targets;
  if (size_t bar = all.find('|'); bar != std::string::npos) targets = all.substr(bar + 1), all.resize(bar);
  std::vector<WGPUVertexAttribute> va;
  uint64_t stride = 0;
  for (const char* p = all.c_str(); *p;) {
    while (*p == ' ') p++;
    const char* q = p;
    while (*q && *q != ' ') q++;
    if (q == p) break;
    WGPUVertexAttribute a = WGPU_VERTEX_ATTRIBUTE_INIT;
    uint64_t size;
    if (!vertexFormat(std::string(p, q), a.format, size)) return 0;
    a.offset = stride, a.shaderLocation = (uint32_t)va.size(), stride += size;
    va.push_back(a), p = q;
  }
  WGPUVertexBufferLayout vb = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
  vb.stepMode = WGPUVertexStepMode_Vertex, vb.arrayStride = stride, vb.attributeCount = va.size(), vb.attributes = va.data();
  WGPUBlendState sourceOver = WGPU_BLEND_STATE_INIT;
  sourceOver.color = {WGPUBlendOperation_Add, WGPUBlendFactor_SrcAlpha, WGPUBlendFactor_OneMinusSrcAlpha};
  sourceOver.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_OneMinusSrcAlpha};
  std::vector<WGPUColorTargetState> ts;
  WGPUTextureFormat depthFormat = WGPUTextureFormat_Depth24Plus;
  for (const char* p = targets.c_str(); *p;) {
    while (*p == ' ') p++;
    const char* q = p;
    while (*q && *q != ' ') q++;
    if (q == p) break;
    std::string n(p, q);
    p = q;
    WGPUTextureFormat f;
    uint32_t texel;
    if (n == "depth24plus") { depthFormat = WGPUTextureFormat_Depth24Plus; continue; }
    if (!textureFormat(n, f, texel, "fg_render")) return 0;
    if (f == WGPUTextureFormat_Depth32Float) { depthFormat = f; continue; }
    WGPUColorTargetState t = WGPU_COLOR_TARGET_STATE_INIT;
    t.format = f;
    ts.push_back(t);
  }
  if (targets.empty()) {
    WGPUColorTargetState t = WGPU_COLOR_TARGET_STATE_INIT;
    t.format = c->format;
    ts.push_back(t);
  }
  for (auto& t : ts) if (blend && t.format != WGPUTextureFormat_R32Uint) t.blend = &sourceOver;  // (whole numbers don't blend)
  WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
  frag.module = (WGPUShaderModule)s->p, frag.entryPoint = sv(fs), frag.targetCount = ts.size(), frag.targets = ts.data();
  WGPUShaderModule null = nullptr;
  if (gpuAblate() == 1) {  // WIKA_GPU_ABLATE=fragment: a fragment stage that does nothing but write 0s
    std::string w = "struct WikaNull {", body;
    for (size_t i = 0; i < ts.size(); i++) {
      bool u = ts[i].format == WGPUTextureFormat_R32Uint;
      w += " @location(" + std::to_string(i) + ") c" + std::to_string(i) + (u ? ": u32," : ": vec4f,");
      body += (body.empty() ? "" : ", ") + std::string(u ? "0u" : "vec4f(0)");
    }
    w += " }\n@fragment fn wikaNull() -> WikaNull { return WikaNull(" + body + "); }\n";
    WGPUShaderSourceWGSL src = WGPU_SHADER_SOURCE_WGSL_INIT;
    src.code = {w.c_str(), w.size()};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &src.chain;
    if ((null = wgpuDeviceCreateShaderModule(c->dev, &md))) frag.module = null, frag.entryPoint = sv("wikaNull");
  }
  WGPURenderPipelineDescriptor d = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  d.vertex.module = (WGPUShaderModule)s->p, d.vertex.entryPoint = sv(vs);
  d.vertex.bufferCount = va.empty() ? 0 : 1, d.vertex.buffers = &vb;
  d.primitive.topology = topologies[topology];
  d.fragment = &frag;
  WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
  ds.format = depthFormat, ds.depthWriteEnabled = depth ? WGPUOptionalBool_True : WGPUOptionalBool_False;
  ds.depthCompare = depth ? WGPUCompareFunction_Less : WGPUCompareFunction_Always;
  d.depthStencil = &ds;
  uint32_t imm, group = 0;
  bool uniform;
  if (!pipelineLayout(c, g, layouts, d.layout, "fg_render: layouts", imm, uniform, group)) return 0;
  WGPURenderPipeline p = nullptr;
  int64_t t0 = nowUs();
  bool ok = scoped(c, [&] { return (p = wgpuDeviceCreateRenderPipeline(c->dev, &d)) != nullptr; });
  compiled("render", t0);
  if (null) wgpuShaderModuleRelease(null);
  if (d.layout) wgpuPipelineLayoutRelease(d.layout);
  if (!ok) return p ? wgpuRenderPipelineRelease(p) : void(), 0;
  int64_t h = add(RENDER, g, p);
  objs[h].imm = imm, objs[h].immUniform = uniform, objs[h].immGroup = group;
  if (c->stamps) objs[h].stampName = stampName(std::string(vs && *vs ? vs : "vs") + "/" + (fs && *fs ? fs : "fs"));
  return h;
}

// A group's layout: its resources' binding types in order, "uniform", "read-only-storage" or "storage" (read_write),
// each seen by every stage that may (a read_write one by fragment and compute: a vertex stage can't take one).
API int64_t fg_layout(int64_t g, const char* types) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  std::vector<WGPUBindGroupLayoutEntry> es;
  for (const char* p = types ? types : ""; *p;) {
    while (*p == ' ') p++;
    const char* q = p;
    while (*q && *q != ' ') q++;
    if (q == p) break;
    std::string t(p, q);
    p = q;
    WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    e.binding = (uint32_t)es.size();
    e.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
    if (t == "uniform") e.buffer.type = WGPUBufferBindingType_Uniform;
    else if (t == "read-only-storage") e.buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    else if (t == "storage") e.buffer.type = WGPUBufferBindingType_Storage, e.visibility = WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
    else if (t == "texture-float" || t == "texture-unfilterable" || t == "texture-uint") {
      e.texture.sampleType = t == "texture-float" ? WGPUTextureSampleType_Float : t == "texture-uint" ? WGPUTextureSampleType_Uint : WGPUTextureSampleType_UnfilterableFloat;
      e.texture.viewDimension = WGPUTextureViewDimension_2D;
    } else if (t == "sampler-filtering") e.sampler.type = WGPUSamplerBindingType_Filtering;
    else if (t == "sampler-nonfiltering") e.sampler.type = WGPUSamplerBindingType_NonFiltering;
    else return fail("fg_layout: a binding is uniform, read-only-storage, storage, texture-float, texture-unfilterable, texture-uint, sampler-filtering or sampler-nonfiltering, not " + t), 0;
    es.push_back(e);
  }
  WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  d.entryCount = es.size(), d.entries = es.data();
  WGPUBindGroupLayout l = nullptr;
  if (!scoped(c, [&] { return (l = wgpuDeviceCreateBindGroupLayout(c->dev, &d)) != nullptr; }))
    return l ? wgpuBindGroupLayoutRelease(l) : void(), 0;
  return add(LAYOUT, g, l);
}

// A bind group of a layout: its resources (handles of buffers, textures and samplers, in binding order)
API int64_t fg_group(int64_t g, int64_t layout, const char* resources) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* l = c ? get(g, layout, LAYOUT) : nullptr;
  if (!l) return 0;
  std::vector<WGPUBindGroupEntry> entries;
  std::vector<int64_t> held;  // its buffers
  for (const char* p = resources ? resources : ""; *p;) {
    while (*p == ' ') p++;
    if (!*p) break;
    char* end;
    long long h = strtoll(p, &end, 10);
    if (end == p) return fail(std::string("fg_group: \"") + resources + "\" is not a list of handles"), 0;
    p = end;
    std::string at = "fg_group: binding " + std::to_string(entries.size());
    auto it = objs.find(h);
    if (!h || it == objs.end()) return fail(at + " has no buffer, texture or sampler"), 0;
    Obj& o = it->second;
    if (o.g != g) return fail(at + ": it belongs to another GPU context"), 0;
    WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
    e.binding = (uint32_t)entries.size();
    if (o.kind == BUF) e.buffer = (WGPUBuffer)o.p, e.offset = 0, e.size = WGPU_WHOLE_SIZE, held.push_back(h);
    else if (o.kind == TEX) e.textureView = ((Tex*)o.p)->v;
    else if (o.kind == SAMPLER) e.sampler = (WGPUSampler)o.p;
    else return fail(at + ": a " + kindName(o.kind) + " isn't a buffer, texture or sampler"), 0;
    entries.push_back(e);
  }
  WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  d.layout = (WGPUBindGroupLayout)l->p, d.entryCount = entries.size(), d.entries = entries.data();
  WGPUBindGroup bg = nullptr;
  if (!scoped(c, [&] { return (bg = wgpuDeviceCreateBindGroup(c->dev, &d)) != nullptr; }))
    return bg ? wgpuBindGroupRelease(bg) : void(), 0;
  int64_t h = add(BIND, g, bg);
  objs[h].bufs = std::move(held);
  return h;
}

// ---- textures and samplers
static bool textureFormat(const std::string& n, WGPUTextureFormat& f, uint32_t& texel, const char* what) {
  static const struct { const char* n; WGPUTextureFormat f; uint32_t texel; } formats[] = {
      {"rgba8unorm", WGPUTextureFormat_RGBA8Unorm, 4}, {"rgba8unorm-srgb", WGPUTextureFormat_RGBA8UnormSrgb, 4},
      {"bgra8unorm", WGPUTextureFormat_BGRA8Unorm, 4}, {"bgra8unorm-srgb", WGPUTextureFormat_BGRA8UnormSrgb, 4},
      {"r8unorm", WGPUTextureFormat_R8Unorm, 1}, {"rg8unorm", WGPUTextureFormat_RG8Unorm, 2},
      {"rgba16float", WGPUTextureFormat_RGBA16Float, 8}, {"r16float", WGPUTextureFormat_R16Float, 2}, {"rg16float", WGPUTextureFormat_RG16Float, 4},
      {"r32float", WGPUTextureFormat_R32Float, 4}, {"rg32float", WGPUTextureFormat_RG32Float, 8}, {"rgba32float", WGPUTextureFormat_RGBA32Float, 16},
      {"r32uint", WGPUTextureFormat_R32Uint, 4},
      {"depth32float", WGPUTextureFormat_Depth32Float, 4}};
  for (auto& e : formats)
    if (n == e.n) return f = e.f, texel = e.texel, true;
  return fail(std::string(what) + ": unknown format \"" + n + "\" (rgba8unorm, rgba8unorm-srgb, r8unorm, rgba16float, r32float, depth32float, ...)");
}
// A 2D texture of w x h texels with levels mip levels: sampled, copied to and from, and drawn into
API int64_t fg_texture(int64_t g, int w, int h, const char* format, int levels) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  if (w < 1 || h < 1 || w > 16384 || h > 16384) return fail("fg_texture: the size must be 1..16384 by 1..16384"), 0;
  int most = 1;
  while ((std::max(w, h) >> most) > 0) most++;
  if (levels < 1 || levels > most) return fail("fg_texture: a " + std::to_string(w) + "x" + std::to_string(h) + " texture has 1 to " + std::to_string(most) + " levels, not " + std::to_string(levels)), 0;
  Tex* t = new Tex;
  if (!textureFormat(format ? format : "", t->format, t->texel, "fg_texture")) return delete t, 0;
  t->w = w, t->h = h, t->levels = levels;
  WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
  d.size = {(uint32_t)w, (uint32_t)h, 1}, d.format = t->format, d.mipLevelCount = levels;
  d.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopySrc | WGPUTextureUsage_RenderAttachment;
  if (t->format != WGPUTextureFormat_Depth32Float) d.usage |= WGPUTextureUsage_CopyDst;  // (a depth texture is drawn, not written)
  bool ok = scoped(c, [&] {
    t->t = wgpuDeviceCreateTexture(c->dev, &d);
    t->v = t->t ? wgpuTextureCreateView(t->t, nullptr) : nullptr;
    WGPUTextureViewDescriptor rd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    rd.mipLevelCount = 1;
    t->rv = t->t ? wgpuTextureCreateView(t->t, &rd) : nullptr;
    return t->v && t->rv;
  });
  if (!ok) {
    if (t->rv) wgpuTextureViewRelease(t->rv);
    if (t->v) wgpuTextureViewRelease(t->v);
    if (t->t) wgpuTextureRelease(t->t);
    return delete t, 0;
  }
  return add(TEX, g, t);
}
static Tex* level(int64_t g, int64_t tex, int lv, uint32_t& w, uint32_t& h, const char* what) {
  Obj* o = get(g, tex, TEX);
  if (!o) return nullptr;
  Tex* t = (Tex*)o->p;
  if (lv < 0 || (uint32_t)lv >= t->levels) return fail(std::string(what) + ": level " + std::to_string(lv) + " of a texture of " + std::to_string(t->levels)), nullptr;
  w = std::max(1u, t->w >> lv), h = std::max(1u, t->h >> lv);
  return t;
}
// level lv's texels, rows top first, packed tight
API void fg_texwrite(int64_t g, int64_t tex, int lv, const void* data, int64_t bytes) {
  LOCK;
  Ctx* c = ctx(g);
  uint32_t w, h;
  Tex* t = c ? level(g, tex, lv, w, h, "fg_texwrite") : nullptr;
  if (!t) return;
  uint64_t want = (uint64_t)w * h * t->texel;
  if (t->format == WGPUTextureFormat_Depth32Float) return (void)fail("fg_texwrite: a depth32float texture is drawn into (as a frame's depth), not written");
  if (!data || (uint64_t)bytes < want) return (void)fail("fg_texwrite: level " + std::to_string(lv) + " is " + std::to_string(want) + " bytes, got " + std::to_string(bytes));
  count(C_UPLOADS, 1), count(C_UPLOAD_BYTES, want);
  scoped(c, [&] {
    WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dst.texture = t->t, dst.mipLevel = lv;
    WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    layout.bytesPerRow = w * t->texel, layout.rowsPerImage = h;
    WGPUExtent3D ext{w, h, 1};
    wgpuQueueWriteTexture(c->queue, &dst, data, want, &layout, &ext);
    return true;
  });
}
API int64_t fg_texread(int64_t g, int64_t tex, int lv, void* out, int64_t bytes) {
  LOCK;
  Ctx* c = ctx(g);
  uint32_t w, h;
  Tex* t = c ? level(g, tex, lv, w, h, "fg_texread") : nullptr;
  if (!t) return -1;
  uint32_t row = w * t->texel, stride = (row + 255) / 256 * 256;
  if (!out || (uint64_t)bytes < (uint64_t)row * h) return fail("fg_texread: level " + std::to_string(lv) + " is " + std::to_string((uint64_t)row * h) + " bytes"), -1;
  uint64_t size = (uint64_t)stride * h;
  count(C_READ_BYTES, (int64_t)row * h);
  WGPUBuffer st = nullptr;
  bool ok = scoped(c, [&] {
    st = staging(c, size);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c->dev, nullptr);
    WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    src.texture = t->t, src.mipLevel = lv;
    WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    dst.buffer = st, dst.layout.bytesPerRow = stride, dst.layout.rowsPerImage = h;
    WGPUExtent3D ext{w, h, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &dst, &ext);
    return submit(c, enc);
  });
  ok = ok && mapRead(c, st, size);
  if (ok) {
    auto* p = (const uint8_t*)wgpuBufferGetConstMappedRange(st, 0, size);
    if (p)
      for (uint32_t y = 0; y < h; y++) memcpy((uint8_t*)out + (size_t)y * row, p + (size_t)y * stride, row);
    else ok = fail("fg_texread: the mapped buffer has no memory");
    wgpuBufferUnmap(st);
  }
  if (st) wgpuBufferRelease(st);
  return ok ? (int64_t)row * h : -1;
}
// desc: "mag min mipmap addressU addressV lodMin lodMax": filters 0 nearest, 1 linear; addresses 0 clamp-to-edge,
// 1 repeat, 2 mirror-repeat
API int64_t fg_sampler(int64_t g, const char* desc) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  int mag, min, mip, u, v;
  float lo, hi;
  if (!desc || sscanf(desc, "%d %d %d %d %d %f %f", &mag, &min, &mip, &u, &v, &lo, &hi) != 7 || mag < 0 || mag > 1 || min < 0 ||
      min > 1 || mip < 0 || mip > 1 || u < 0 || u > 2 || v < 0 || v > 2)
    return fail(std::string("fg_sampler: \"") + (desc ? desc : "") + "\" is not mag min mipmap addressU addressV lodMin lodMax"), 0;
  static const WGPUAddressMode modes[] = {WGPUAddressMode_ClampToEdge, WGPUAddressMode_Repeat, WGPUAddressMode_MirrorRepeat};
  WGPUSamplerDescriptor d = WGPU_SAMPLER_DESCRIPTOR_INIT;
  d.magFilter = mag ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest, d.minFilter = min ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
  d.mipmapFilter = mip ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
  d.addressModeU = modes[u], d.addressModeV = modes[v], d.addressModeW = WGPUAddressMode_ClampToEdge;
  d.lodMinClamp = lo, d.lodMaxClamp = hi;
  WGPUSampler sm = nullptr;
  if (!scoped(c, [&] { return (sm = wgpuDeviceCreateSampler(c->dev, &d)) != nullptr; }))
    return sm ? wgpuSamplerRelease(sm) : void(), 0;
  return add(SAMPLER, g, sm);
}

API int64_t fg_bind(int64_t g, int64_t pipeline, int64_t b0, int64_t b1, int64_t b2, int64_t b3, int64_t b4) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* p = c ? get(g, pipeline, COMPUTE, RENDER) : nullptr;
  if (!p) return 0;
  int64_t bs[] = {b0, b1, b2, b3, b4};
  std::vector<WGPUBindGroupEntry> entries;
  for (uint32_t i = 0; i < 5 && bs[i]; i++) {
    Obj* b = get(g, bs[i], BUF);
    if (!b) return fail("fg_bind: binding " + std::to_string(i) + ": " + err), 0;
    WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
    e.binding = i, e.buffer = (WGPUBuffer)b->p, e.offset = 0, e.size = WGPU_WHOLE_SIZE;
    entries.push_back(e);
  }
  WGPUBindGroup bg = nullptr;
  bool ok = scoped(c, [&] {
    WGPUBindGroupLayout layout = p->kind == COMPUTE ? wgpuComputePipelineGetBindGroupLayout((WGPUComputePipeline)p->p, 0)
                                                    : wgpuRenderPipelineGetBindGroupLayout((WGPURenderPipeline)p->p, 0);
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = layout, d.entryCount = entries.size(), d.entries = entries.data();
    bg = wgpuDeviceCreateBindGroup(c->dev, &d);
    if (layout) wgpuBindGroupLayoutRelease(layout);
    return bg != nullptr;
  });
  if (!ok) return bg ? wgpuBindGroupRelease(bg) : void(), 0;
  int64_t h = add(BIND, g, bg);
  for (uint32_t i = 0; i < 5 && bs[i]; i++) objs[h].bufs.push_back(bs[i]);
  return h;
}

// binds: the bind groups, "h0 h1 ...", group i the i-th (0: none)
API void fg_dispatch(int64_t g, int64_t pipeline, const char* binds, int x, int y, int z) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* p = c ? get(g, pipeline, COMPUTE) : nullptr;
  std::vector<void*> bs;
  if (!p || !handles(g, binds, BIND, bs, "fg_dispatch: group")) return;
  if (x < 0 || y < 0 || z < 0) return (void)fail("fg_dispatch: negative workgroup counts");
  if (!immFor(c, p, "fg_dispatch")) return;
  count(C_DISPATCHES, 1);
  flowBinds(binds, true);
  scoped(c, [&] {
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c->dev, nullptr);
    WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    WGPUPassTimestampWrites tw;
    cd.timestampWrites = stampFor(c, p->stampName, tw);
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
    wgpuComputePassEncoderSetPipeline(pass, (WGPUComputePipeline)p->p);
    for (size_t i = 0; i < bs.size(); i++)
      if (bs[i]) wgpuComputePassEncoderSetBindGroup(pass, (uint32_t)i, (WGPUBindGroup)bs[i], 0, nullptr);
    if (p->imm) {
      uint32_t zero = 0;
      if (p->immUniform) wgpuComputePassEncoderSetBindGroup(pass, p->immGroup, c->immBind, 1, &zero);
      else wgpuComputePassEncoderSetImmediates(pass, 0, c->imm.data(), p->imm);
    }
    wgpuComputePassEncoderDispatchWorkgroups(pass, x, y, z);
    wgpuComputePassEncoderEnd(pass), wgpuComputePassEncoderRelease(pass);
    return submit(c, enc);
  });
}

// What the device has beyond WebGPU's core, as words: "immediates <the most bytes a pipeline's may be>", "tables",
// "f16", "subgroups <smallest size> <largest>", "sampled <the most textures a shader stage may bind>"
API const char* fg_features(int64_t g) {
  LOCK;
  static thread_local std::string out;
  Ctx* c = ctx(g);
  out.clear();
  if (c && c->immMax) out += "immediates " + std::to_string(c->immMax);
  if (c && c->tables) out += std::string(out.empty() ? "" : " ") + "tables";
  if (c && c->f16) out += std::string(out.empty() ? "" : " ") + "f16";
  if (c && c->subMin) out += std::string(out.empty() ? "" : " ") + "subgroups " + std::to_string(c->subMin) + " " + std::to_string(c->subMax);
  if (c) out += std::string(out.empty() ? "" : " ") + "sampled " + std::to_string(c->sampled);
  return out.c_str();
}
// A resource table of size slots, its first ones these textures (handles, "h0 h1 ..."); the rest empty, which read as
// an opaque black texture
API int64_t fg_table(int64_t g, int size, const char* textures) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  if (!c->tables) return fail("fg_table: this device has no resource tables"), 0;
  std::vector<void*> ts;
  if (!handles(g, textures, TEX, ts, "fg_table: texture")) return 0;
  if (size < 1 || ts.size() > (size_t)size) return fail("fg_table: " + std::to_string(ts.size()) + " textures in a table of " + std::to_string(size)), 0;
  WGPUResourceTable t = nullptr;
  bool ok = scoped(c, [&] {
    WGPUResourceTableDescriptor d = WGPU_RESOURCE_TABLE_DESCRIPTOR_INIT;
    d.size = (uint32_t)size;
    if (!(t = wgpuDeviceCreateResourceTable(c->dev, &d))) return false;
    for (size_t i = 0; i < ts.size(); i++) {
      Tex* x = (Tex*)ts[i];
      if (!x->tv) {  // (a table's views may only be bound)
        WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
        vd.usage = WGPUTextureUsage_TextureBinding;
        if (!(x->tv = wgpuTextureCreateView(x->t, &vd))) return false;
      }
      WGPUBindingResource r = WGPU_BINDING_RESOURCE_INIT;
      r.textureView = x->tv;
      if (wgpuResourceTableUpdate(t, (uint32_t)i, &r) != WGPUStatus_Success) return fail("fg_table: slot " + std::to_string(i));
    }
    return true;
  });
  if (!ok) return t ? wgpuResourceTableDestroy(t), wgpuResourceTableRelease(t), 0 : 0;
  return add(TABLE, g, t);
}
// The immediates the next draws and dispatches set (each pipeline takes as many bytes as it reads), until changed
API void fg_immediates(int64_t g, const void* data, int64_t bytes) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return;
  if (bytes < 0 || bytes > IMM_UNIFORM) return (void)fail("fg_immediates: at most " + std::to_string(IMM_UNIFORM) + " bytes");
  c->imm.assign((const uint8_t*)data, (const uint8_t*)data + bytes);
}

API int fg_frame(int64_t g, int rgb) {
  submitted++;
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  c->clear = {((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0, 1};
  c->onTex = false;
  if (c->headless) return c->tex = c->target, c->texView = c->targetView, c->frame = true, c->cleared = false, 1;
  if (!pthread_main_np()) return fail("fg_frame: the window's frames must be drawn on the main thread"), 0;
  endFrame(c);  // a frame left open is shown first
  Pool pool;
  uint32_t w, h;
  viewSize(c, w, h);
  if (w != c->w || h != c->h) configure(c, w, h);  // the window was resized or moved to another screen
  WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
  for (int tries = 0; tries < 2; tries++) {
    if (st.texture) wgpuTextureRelease(st.texture), st.texture = nullptr;
    wgpuSurfaceGetCurrentTexture(c->surface, &st);
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_Outdated && st.status != WGPUSurfaceGetCurrentTextureStatus_Lost) break;
    configure(c, w, h);
  }
  if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
    if (st.texture) wgpuTextureRelease(st.texture);
    return fail("fg_frame: could not get the window's next texture (status " + std::to_string((int)st.status) + ")"), 0;
  }
  c->tex = st.texture, c->texView = wgpuTextureCreateView(st.texture, nullptr);
  c->frame = true, c->cleared = false;
  return 1;
}

// binds: as fg_dispatch's
static void drawWith(int64_t g, int64_t pipeline, const char* binds, int64_t vbuf, int count, int64_t args, int64_t argsAt, const char* what);
API void fg_draw(int64_t g, int64_t pipeline, const char* binds, int64_t vbuf, int count) {
  drawWith(g, pipeline, binds, vbuf, count, 0, 0, "fg_draw");
}
// as fg_draw, its vertex count, instances, first vertex and first instance (4 u32s) from args (a storage buffer) at argsAt
API void fg_drawind(int64_t g, int64_t pipeline, const char* binds, int64_t vbuf, int64_t args, int64_t argsAt) {
  drawWith(g, pipeline, binds, vbuf, 0, args, argsAt, "fg_drawind");
}
static void drawWith(int64_t g, int64_t pipeline, const char* binds, int64_t vbuf, int count, int64_t args, int64_t argsAt, const char* what) {
  LOCK;
  Ctx* c = ctx(g);
  Obj* p = c ? get(g, pipeline, RENDER) : nullptr;
  std::vector<void*> bs;
  std::string hs = binds ? binds : "";
  WGPUResourceTable table = nullptr;  // "t<handle>": the resource table it reads
  if (size_t at = hs.find('t'); at != std::string::npos) {
    Obj* t = c ? get(g, strtoll(hs.c_str() + at + 1, nullptr, 10), TABLE) : nullptr;
    if (!t) return (void)fail(std::string(what) + ": table: " + err);
    table = (WGPUResourceTable)t->p, hs.resize(at);
  }
  if (!p || !handles(g, hs.c_str(), BIND, bs, (std::string(what) + ": group").c_str())) return;
  Obj* v = vbuf ? get(g, vbuf, BUF) : nullptr;
  if (vbuf && !v) return;
  Obj* a = args ? get(g, args, BUF) : nullptr;
  if (args && !a) return;
  if (a && (argsAt < 0 || argsAt % 4 || argsAt + 16 > (int64_t)a->size))
    return (void)fail(std::string(what) + ": a draw's 4 words at " + std::to_string(argsAt) + " of " + std::to_string(a->size) + " bytes");
  if (!c->frame && !c->onTex) return (void)fail(std::string(what) + ": no frame (call fg_frame first)");
  if (count < 0) return (void)fail(std::string(what) + ": a negative vertex count");
  std::vector<WGPUBindGroup> groups;
  for (void* b : bs) groups.push_back((WGPUBindGroup)b);
  if (!immFor(c, p, what)) return;
  ::count(C_DRAWS, 1);
  flowBinds(hs.c_str(), false);
  if (v) flowUse(*v, false);
  if (a) flowUse(*a, false);
  if (scoped(c, [&] { return pass(c, (WGPURenderPipeline)p->p, groups, v ? (WGPUBuffer)v->p : nullptr, count, p, table, a ? (WGPUBuffer)a->p : nullptr, (uint64_t)argsAt); }))
    (c->onTex ? c->texCleared : c->cleared) = true;
}

// Draw into textures until the next fg_frame: colors (texture handles, a pass's targets in order; their level 0) and
// depth (a depth32float texture, or 0 for a depth24plus buffer of ours), all one size. rgb >= 0 clears them to it (and
// depth to 1) now; -1 keeps what they hold.
API int fg_frameto(int64_t g, const char* colors, int64_t depth, int rgb) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return 0;
  std::vector<void*> ts;
  if (!handles(g, colors, TEX, ts, "fg_frameto: target")) return 0;
  if (ts.empty() || ts.size() > 8) return fail("fg_frameto: 1 to 8 color targets, not " + std::to_string(ts.size())), 0;
  Tex* d = nullptr;
  if (depth) {
    Obj* o = get(g, depth, TEX);
    if (!o) return fail(std::string("fg_frameto: depth: ") + err), 0;
    d = (Tex*)o->p;
    if (d->format != WGPUTextureFormat_Depth32Float) return fail("fg_frameto: depth is a depth32float texture"), 0;
  }
  Tex* first = nullptr;
  std::vector<WGPUTextureView> views;
  std::vector<bool> uints;
  for (size_t i = 0; i < ts.size(); i++) {
    Tex* t = (Tex*)ts[i];
    if (!t) return fail("fg_frameto: target " + std::to_string(i) + " has no texture"), 0;
    if (t->format == WGPUTextureFormat_Depth32Float) return fail("fg_frameto: target " + std::to_string(i) + " is a depth texture: it goes in depth"), 0;
    if (!first) first = t;
    if (t->w != first->w || t->h != first->h) return fail("fg_frameto: target " + std::to_string(i) + " is " + std::to_string(t->w) + "x" + std::to_string(t->h) + ", and target 0 " + std::to_string(first->w) + "x" + std::to_string(first->h)), 0;
    views.push_back(t->rv), uints.push_back(t->format == WGPUTextureFormat_R32Uint);
  }
  if (d && (d->w != first->w || d->h != first->h)) return fail("fg_frameto: depth is " + std::to_string(d->w) + "x" + std::to_string(d->h) + ", and the targets " + std::to_string(first->w) + "x" + std::to_string(first->h)), 0;
  if (!d && (!c->ownDepth || c->odw != first->w || c->odh != first->h)) {
    if (c->ownDepthView) wgpuTextureViewRelease(c->ownDepthView);
    if (c->ownDepth) wgpuTextureRelease(c->ownDepth);
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.size = {first->w, first->h, 1}, td.format = WGPUTextureFormat_Depth24Plus, td.usage = WGPUTextureUsage_RenderAttachment;
    c->ownDepth = wgpuDeviceCreateTexture(c->dev, &td);
    c->ownDepthView = wgpuTextureCreateView(c->ownDepth, nullptr);
    c->odw = first->w, c->odh = first->h;
  }
  c->onTex = true, c->texColors = views, c->texUint = uints, c->texDepth = d ? d->rv : c->ownDepthView;
  c->texCleared = rgb < 0;
  if (rgb >= 0) {
    c->texClear = {((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0, 1};
    if (!scoped(c, [&] { return pass(c, nullptr, {}, nullptr, 0); })) return 0;
    c->texCleared = true;
  }
  return 1;
}

API void fg_present(int64_t g) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return;
  if (c->headless) clearFrame(c), stampsFlush(c), stampsPoll(c, false);
  else endFrame(c);
}

API int64_t fg_pixels(int64_t g, void* out) {
  LOCK;
  Ctx* c = ctx(g);
  if (!c) return -1;
  if (!c->headless) return fail("fg_pixels: only a headless context can be read back"), -1;
  if (!out) return fail("fg_pixels: nowhere to copy into"), -1;
  if (!clearFrame(c)) return -1;
  uint32_t row = c->w * 4, stride = (row + 255) / 256 * 256;  // copies take rows 256-byte aligned
  uint64_t size = (uint64_t)stride * c->h;
  count(C_READ_BYTES, (int64_t)row * c->h);
  WGPUBuffer st = nullptr;
  bool ok = scoped(c, [&] {
    st = staging(c, size);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c->dev, nullptr);
    WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    src.texture = c->target;
    WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    dst.buffer = st, dst.layout.bytesPerRow = stride, dst.layout.rowsPerImage = c->h;
    WGPUExtent3D ext{c->w, c->h, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &dst, &ext);
    return submit(c, enc);
  });
  ok = ok && mapRead(c, st, size);
  if (ok) {
    auto* p = (const uint8_t*)wgpuBufferGetConstMappedRange(st, 0, size);
    if (p)
      for (uint32_t y = 0; y < c->h; y++) memcpy((uint8_t*)out + (size_t)y * row, p + (size_t)y * stride, row);
    else ok = fail("fg_pixels: the mapped buffer has no memory");
    wgpuBufferUnmap(st);
  }
  if (st) wgpuBufferRelease(st);
  return ok ? (int64_t)row * c->h : -1;
}
