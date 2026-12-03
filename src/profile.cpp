// wika --profile out.prof: exact counts per function, the same natively and in wasm, and the same every run.
//
// With profOn, every function's code counts its calls (rt_profIn, at its entry), its loops' iterations (an add to
// its iters word at each back-edge: gen_a64.h / gen_wasm.h profLoop) and the objects allocated while it is the
// innermost wika function running (its self allocations, builtins it calls included): a shadow stack of the
// functions running, per isolate, and the allocator's exact count (gcAllocations) read at each entry and exit.
// Tier 2 is off (noTier), so these are tier 1's counts: optimized code inlines and moves work, and the counts
// would depend on when the sampler happened to tier a function up.
//
// Entries are kept by file, name and the hash of the declaration's lines (wika map's "hash"), so a reload that keeps a
// function reuses its counts, and one that changes it starts an entry of its own. A lambda is named by its
// owner and line ("draw@12") and keeps its entry across reloads of its owner.
//
// What it doesn't follow: a fiber's yield (the shadow stack is the isolate's, so after a switch the
// allocations go to whatever was pushed last), and an error a builtin catches (wika code's catches put the stack back).
#include "wika.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <tuple>
#include <atomic>
#include <map>
#include <chrono>
#include <thread>
#ifndef __wasm__
#include <unistd.h>
#endif
#include <mutex>
#include <set>
#include <unordered_map>

bool profOn;

namespace {
struct Entry {
  std::string file, name, hash, deep;
  bool open = false;
  int line, end;
  std::atomic<uint64_t> calls{0}, iters{0}, allocs{0};
  uint64_t lastCalls = 0, lastIters = 0;  // at the last frame's end
  uint32_t callsHist[48] = {}, itersHist[48] = {};  // frames by its calls (iterations) in them: [k] has 2^k..2^(k+1)-1
  std::atomic<uint64_t> ns{0}, selfNs{0};               // --pass time: in it (callees included), and in it alone
  std::atomic<uint32_t> durHist[48] = {};              // calls by how long they took: [k] took 2^k..2^(k+1)-1 us ([0]: under 2 us)
};
// Entries never move (code holds the address of an entry's iters) and are read without the lock while another
// isolate compiles: chunks of 1024, made as needed, under a fixed table.
constexpr size_t CHUNK = 1024, CHUNKS = 4096;
struct Entries {
  Entry* chunk[CHUNKS] = {};
  std::atomic<size_t> n{0};
  Entry& operator[](size_t i) { return chunk[i / CHUNK][i % CHUNK]; }
  size_t size() const { return n.load(std::memory_order_acquire); }
  Entry& add() {
    size_t i = n.load(std::memory_order_relaxed);
    if (i / CHUNK >= CHUNKS) fprintf(stderr, "wika: --profile: too many functions\n"), abort();
    if (!chunk[i / CHUNK]) chunk[i / CHUNK] = new Entry[CHUNK];
    return chunk[i / CHUNK][i % CHUNK];
  }
  void added() { n.fetch_add(1, std::memory_order_release); }
} entries;
std::mutex entriesMu;
std::unordered_map<std::string, u32> byKey;  // file, name and hash (a lambda's: none, see profileSpan)

struct Timing { uint64_t start, child; };  // --pass time: when the call began, and the time in timed callees
// the functions running, innermost last; allocations at the last change; the line running in the innermost (its
// callers' in `lines`, put back when it returns)
struct Shadow { std::vector<u32> ids; std::vector<Timing> times; uint64_t mark = 0; int line = 0; std::vector<int> lines; };
TLS Shadow shadow;
ISO_LOCAL(shadow);

uint64_t topAllocs;
bool timing;  // --pass time
std::set<std::string> timed;  // its functions' names  // allocations while no wika function ran (the program's top level, and builtins it called directly)

// Allocation sites (the counts pass): each object the isolate makes, by the function and line running when it was
// made and what it is, and of those, how many a collection found still reachable (survived) after they were made.
// Statements tell the line (rt_profLine: gen_a64.h / gen_wasm.h profLine). The heap's tracker reads the objects off
// the runs at each change of line or function, so JIT code allocating inline is counted the same.
}  // namespace
uint32_t allocKind(Obj* o) {  // its kind, with an instance's class name (a symbol) or a buffer's element type
  if (o->kind == K::Inst && ((Inst*)o)->cls) return (u32)K::Inst | (u32)((Inst*)o)->cls->name << 8;
  if (o->kind == K::Buf) return (u32)K::Buf | (u32)(uint8_t)((Buf*)o)->et << 8;
  return (u32)o->kind;
}
std::string allocKindName(uint32_t k) {
  K kind = K(k & 255);
  if (kind == K::Inst && k >> 8) return symName((int)(k >> 8));
  if (kind == K::Buf) return bufName((char)(k >> 8));
  static const char* n[] = {"string", "list", "function", "class", "instance", "map", "closure", "fiber", "js value", "channel", "task"};
  return (size_t)kind < sizeof n / sizeof *n ? n[(size_t)kind] : "object";
}
namespace {
struct SiteStat { uint64_t count = 0, bytes = 0, survived = 0, young = 0; };  // young: made after the last collection (not yet looked at)
using SiteKey = std::tuple<u32, int, u32>;  // entry (~0u: none running), line, allocKind
struct SiteTrack : GcTrack {
  std::mutex mu;
  std::map<SiteKey, SiteStat> sites;
  std::vector<std::pair<Obj*, SiteStat*>> young;  // made since the last collection
  SiteKey lastKey{~0u, -1, ~0u};
  SiteStat* last = nullptr;
  void made(Obj* o, size_t bytes) override;
  void collected() override {
    std::lock_guard<std::mutex> lock(mu);
    for (auto& [o, st] : young) st->survived += gcSurvives(o), st->young--;
    young.clear();
  }
};
std::mutex tracksMu;
std::vector<SiteTrack*> tracks;  // every isolate's (kept after it ends, for the report)
TLS SiteTrack* myTrack;
ISO_LOCAL(myTrack);
void SiteTrack::made(Obj* o, size_t bytes) {
  SiteKey k{shadow.ids.empty() ? ~0u : shadow.ids.back(), shadow.line, allocKind(o)};
  std::lock_guard<std::mutex> lock(mu);
  if (!last || k != lastKey) lastKey = k, last = &sites[k];
  last->count++, last->bytes += bytes, last->young++, young.push_back({o, last});
}
void siteFlush() {  // what the isolate made so far goes to the line and function running now
  if (!myTrack) {
    if (profilePass != PASS_COUNTS || timing) return;
    myTrack = new SiteTrack;
    gcTrack(myTrack);
    std::lock_guard<std::mutex> lock(tracksMu);
    tracks.push_back(myTrack);
  }
  gcFlushNew();
}
void rt_profLine(uint64_t line) { siteFlush(), shadow.line = (int)line; }

void credit() {  // what was allocated since the last change goes to the innermost function
  uint64_t now = gcAllocations(), d = now - shadow.mark;
  shadow.mark = now;
  if (!d) return;
  if (shadow.ids.empty()) __atomic_fetch_add(&topAllocs, d, __ATOMIC_RELAXED);
  else entries[shadow.ids.back()].allocs.fetch_add(d, std::memory_order_relaxed);
}
uint64_t nowNs() { return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
uint64_t rt_profIn(uint64_t id) {
  if (!timing) credit(), siteFlush(), shadow.lines.push_back(shadow.line), shadow.line = entries[id].line;
  entries[id].calls.fetch_add(1, std::memory_order_relaxed);
  if (shadow.ids.capacity() == 0) shadow.ids.reserve(1024), shadow.times.reserve(timing ? 1024 : 0);
  shadow.ids.push_back((u32)id);
  if (timing) shadow.times.push_back({nowNs(), 0});
  return shadow.ids.size();
}
V rt_profOut(V result) {
  if (!timing) {
    credit(), siteFlush();
    if (!shadow.lines.empty()) shadow.line = shadow.lines.back(), shadow.lines.pop_back();
  }
  else if (!shadow.times.empty()) {
    uint64_t dt = nowNs() - shadow.times.back().start, child = shadow.times.back().child;
    Entry& e = entries[shadow.ids.back()];
    e.ns.fetch_add(dt, std::memory_order_relaxed), e.selfNs.fetch_add(dt - std::min(dt, child), std::memory_order_relaxed);
    e.durHist[dt < 2000 ? 0 : std::min(47, 63 - __builtin_clzll(dt / 1000))].fetch_add(1, std::memory_order_relaxed);
    shadow.times.pop_back();
    if (!shadow.times.empty()) shadow.times.back().child += dt;
  }
  if (!shadow.ids.empty()) shadow.ids.pop_back();
  return result;
}
V rt_profTo(uint64_t depth, V caught) {  // a catch: the functions the error left are no longer running (their time: lost)
  if (!timing) {
    credit(), siteFlush();
    if (depth < shadow.lines.size()) shadow.line = shadow.lines[depth], shadow.lines.resize(depth);
  }
  if (depth < shadow.ids.size()) shadow.ids.resize(depth);
  if (depth < shadow.times.size()) shadow.times.resize(depth);
  return caught;
}
}  // namespace

// FNV-1a over lines line..end of src, as written: a declaration's version (wika map --json's "hash")
std::string lineHash(std::string_view src, int line, int end) {
  size_t a = 0;
  for (int l = 1; l < line && a != std::string_view::npos; l++) a = src.find('\n', a), a = a == std::string_view::npos ? a : a + 1;
  if (a == std::string_view::npos) a = src.size();
  size_t b = a;
  for (int l = line; l <= end && b < src.size(); l++) b = src.find('\n', b), b = b == std::string_view::npos ? src.size() : b + 1;
  uint64_t h = 1469598103934665603ull;
  for (size_t i = a; i < b; i++) h = (h ^ (unsigned char)src[i]) * 1099511628211ull;
  char o[17];
  snprintf(o, sizeof o, "%016llx", (unsigned long long)h);
  return std::string(o, 12);
}

bool profileWants(const std::string& name) {  // does this function count (or, --pass time, is it timed)?
  if (profilePass == PASS_COUNTS) return true;
  if (profilePass != PASS_TIME) return false;
  size_t dot = name.rfind('.');
  return timed.count(name) || (dot != std::string::npos && timed.count(name.substr(dot + 1)));
}
u32 profileEntry(const std::string& file, const std::string& name, int line, int end, const std::string& hash) {
  std::lock_guard<std::mutex> lock(entriesMu);
  auto [it, fresh] = byKey.try_emplace(file + '\0' + name + '\0' + hash, (u32)entries.size());
  if (!fresh) return entries[it->second].line = line, it->second;
  Entry& e = entries.add();
  e.file = file, e.name = name, e.hash = hash, e.line = line, e.end = end;
  entries.added();
  return (u32)(entries.size() - 1);
}
namespace {
std::unordered_map<std::string, FnDeep> decls;  // file \0 name -> the latest compile's line range and hashes
}
void profileDeep(const std::vector<FnDeep>& deep) {  // the latest compile's: an entry keeps its function's latest
  std::lock_guard<std::mutex> lock(entriesMu);
  std::unordered_map<std::string, const FnDeep*> by;
  for (auto& d : deep) by[d.file + '\0' + d.name] = &d, decls[d.file + '\0' + d.name] = d;
  for (size_t i = 0; i < entries.size(); i++)
    if (auto it = by.find(entries[i].file + '\0' + entries[i].name); it != by.end()) entries[i].deep = it->second->deep, entries[i].open = it->second->open;
}
void profileSpan(u32 id, int end, const std::string& hash) {  // a lambda's, once its body is compiled
  std::lock_guard<std::mutex> lock(entriesMu);
  entries[id].end = end;
  if (entries[id].hash.empty()) entries[id].hash = hash;
}
uint64_t* profileIters(u32 id) { return (uint64_t*)&entries[id].iters; }

static std::string jsonStr(const std::string& s) {
  std::string o = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += (char)c;
    else if (c < 0x20) {
      char b[8];
      snprintf(b, sizeof b, "\\u%04x", c);
      o += b;
    } else o += (char)c;
  }
  return o + "\"";
}
static std::string declFields(const std::string& file, const std::string& name) {  // as wika map keys it, when known
  auto it = decls.find(file + '\0' + name);
  if (it == decls.end()) return "";
  const FnDeep& d = it->second;
  return ",\"line\":" + std::to_string(d.line) + ",\"end\":" + std::to_string(d.end) + ",\"hash\":" + jsonStr(d.hash) +
         ",\"deep\":" + jsonStr(d.deep) + (d.open ? ",\"deepOpen\":true" : "");
}
int profilePass = -1;  // (none: not profiling)

// The program's state, as a hash: every global's value, followed through lists, maps, instances and closures,
// by content (numbers by their bits, strings by their bytes, an object seen before by when it was first seen), never
// by address. Functions and classes are code: only their names count. A pass that measured the run without
// changing it ends in the same state as the others: the profile says so (header "state"), and replays compare them.
std::string stateFingerprint() {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) { for (int i = 0; i < 8; i++) h = (h ^ ((v >> (8 * i)) & 0xff)) * 1099511628211ull; };
  std::unordered_map<Obj*, uint64_t> seen;
  std::vector<V> todo;
  for (int g = MAXG; g-- > 0;) todo.push_back(vm->globals[g]);
  while (!todo.empty()) {
    V v = todo.back();
    todo.pop_back();
    if (!isObj(v)) { mix(v); continue; }
    Obj* o = obj(v);
    auto [it, fresh] = seen.try_emplace(o, seen.size());
    if (!fresh) { mix(0xfeed0000ull | it->second); continue; }
    mix(uint64_t(o->kind) << 56);
    switch (o->kind) {
      case K::Str: for (char c : ((Str*)o)->sv()) h = (h ^ (unsigned char)c) * 1099511628211ull; mix(((Str*)o)->len); break;
      case K::List: {
        auto* l = (List*)o;
        mix(l->size());
        if (l->compact()) for (uint8_t b : l->bits) mix(b);
        else for (size_t i = l->vals.size(); i-- > 0;) todo.push_back(l->vals[i]);
        break;
      }
      case K::Map: {
        auto* m = (Map*)o;
        mix(m->e.size());
        for (size_t i = m->e.size(); i-- > 0;) todo.push_back(m->e[i].second), todo.push_back(m->e[i].first);
        break;
      }
      case K::Inst: {
        auto* in = (Inst*)o;
        u32 n = in->cls->layout.size();
        mix((uint64_t)in->cls->name), mix(n);
        for (u32 i = n; i-- > 0;) todo.push_back(in->slots[i]);
        break;
      }
      case K::Clo: {
        auto* c = (Clo*)o;
        mix((uint64_t)c->fn->name), mix(c->n);
        for (u32 i = c->n; i-- > 0;) todo.push_back(c->env()[i]);
        break;
      }
      case K::Fn: mix((uint64_t)((Fn*)o)->name); break;
      case K::Class: mix((uint64_t)((Class*)o)->name); break;
      case K::Buf: {
        auto* b = (Buf*)o;
        mix(b->n), mix((uint64_t)b->et);
        for (size_t i = 0, n = b->p ? b->n * bufElem(b->et) : 0; i < n; i++) h = (h ^ b->p[i]) * 1099511628211ull;
        break;
      }
      default: break;  // a fiber, a channel, a task, a JavaScript value: that there is one
    }
  }
  char hex[17];
  snprintf(hex, sizeof hex, "%016llx", (unsigned long long)h);
  return hex;
}
static double startedAt;

// ---- frames: present() (or frameMark()) ends one ----
namespace {
struct FrameRec { double ms; uint64_t steps, allocs; };
std::vector<FrameRec> frameRecs;
std::vector<std::string> frameStates;  // with --evidence: each frame's end state
// counters: what a library or program counts (profileCount, wika_profile_add): bytes uploaded to the GPU, readbacks,
// draws. Each frame's (those it counted) and in all; a name ending in Us is a time in microseconds, so not exact.
constexpr int NC = 64;
char counterNames[NC][40];
std::atomic<int> nCounters;
std::mutex counterMu;
std::atomic<int64_t> counterCur[NC], counterTotal[NC];
struct FrameCount { u32 frame, id; int64_t n; };
std::vector<FrameCount> frameCounts;
double frameAt = -1;
uint64_t frameSteps, frameAllocs;  // the totals at the last frame's end
// events (profileEvent): what happened in which frame, for a slow frame's hitch record
struct Event { u32 frame; float us; char kind[12]; char name[52]; };
constexpr u32 NE = 16384;
Event events[NE];
std::atomic<u32> nEvents, frameNow;  // (frameNow: the frame under way, frameRecs' next)
int log2of(uint64_t n) { return 63 - __builtin_clzll(n); }
std::string histJson(const uint32_t* h, int n) {  // {"lower bound": frames, ...}
  std::string o;
  for (int k = 0; k < n; k++) if (h[k]) o += (o.empty() ? "" : ",") + ("\"" + std::to_string(1ull << k) + "\":" + std::to_string(h[k]));
  return "{" + o + "}";
}
}  // namespace
void profileFrame() {
  if (profilePass < 0) return;
  causalPay();  // (a frame: Coz's progress point, where a thread pays what it owes)
  double t = now();
  FrameRec r{(t - frameAt) * 1000, 0, 0};
  frameAt = t;
  if (profilePass == PASS_COUNTS) {
    credit();
    std::lock_guard<std::mutex> lock(entriesMu);
    uint64_t steps = 0, allocs = __atomic_load_n(&topAllocs, __ATOMIC_RELAXED);
    for (size_t i = 0; i < entries.size(); i++) {
      Entry& e = entries[i];
      uint64_t c = e.calls.load(std::memory_order_relaxed), it = e.iters.load(std::memory_order_relaxed);
      steps += c + it, allocs += e.allocs.load(std::memory_order_relaxed);
      if (c > e.lastCalls) e.callsHist[log2of(c - e.lastCalls)]++;
      if (it > e.lastIters) e.itersHist[log2of(it - e.lastIters)]++;
      e.lastCalls = c, e.lastIters = it;
    }
    r.steps = steps - frameSteps, r.allocs = allocs - frameAllocs, frameSteps = steps, frameAllocs = allocs;
  }
  for (int i = 0, n = nCounters.load(std::memory_order_acquire); i < n; i++)
    if (int64_t c = counterCur[i].exchange(0, std::memory_order_relaxed)) frameCounts.push_back({(u32)frameRecs.size(), (u32)i, c});
  if (!evidenceName.empty()) frameStates.push_back(stateFingerprint());
  frameRecs.push_back(r);
  frameNow.store((u32)frameRecs.size(), std::memory_order_relaxed);
}
double profileSlowestFrame() {
  double m = 0;
  for (auto& f : frameRecs) m = std::max(m, f.ms);
  return m;
}
void profileEvent(const char* kind, const char* name, double us) {
  if (profilePass < 0) return;
  u32 i = nEvents.fetch_add(1, std::memory_order_relaxed);
  if (i >= NE) return;
  Event& e = events[i];
  e.frame = frameNow.load(std::memory_order_relaxed), e.us = (float)us;
  snprintf(e.kind, sizeof e.kind, "%s", kind), snprintf(e.name, sizeof e.name, "%s", name ? name : "");
}
static thread_local bool inside[4];  // (an activity within one of its kind: the outer one's)
double profileBegin(uint8_t what) {
  if (what >= 4 || inside[what]) return -1;
  return inside[what] = true, now();
}
void profileEnd(uint8_t what, const char* name, double t0) {
  inside[what] = false;
  double us = (now() - t0) * 1e6;
  bool gc = what == ACT_GC, reload = name && !strcmp(name, "reload");
  if (!gc && !reload && us < 20) return;  // (a tier-up another isolate had just done)
  const char* kind = gc ? "gc" : reload ? "reload" : "compile";
  profileEvent(kind, reload ? "" : name, us);
  if (gc) {
    PROFILE_COUNT("gc.collections", 1);
    PROFILE_COUNT("gc.pauseUs", us);
  } else if (reload) {
    PROFILE_COUNT("reloads", 1);
    PROFILE_COUNT("reloadUs", us);
  } else {
    PROFILE_COUNT("compiles", 1);
    PROFILE_COUNT("compileUs", us);
  }
}
int profileCounter(const char* name) {  // a counter's id (once: then profileAdd is an atomic add), or -1 when not profiling
  if (profilePass < 0) return -1;
  std::lock_guard<std::mutex> lock(counterMu);
  int n = nCounters.load(std::memory_order_relaxed);
  for (int i = 0; i < n; i++) if (!strcmp(counterNames[i], name)) return i;
  if (n == NC || strlen(name) >= sizeof counterNames[0]) return -1;
  strcpy(counterNames[n], name);
  nCounters.store(n + 1, std::memory_order_release);
  return n;
}
void profileAdd(int id, int64_t n) {
  if (id < 0 || id >= NC) return;
  counterCur[id].fetch_add(n, std::memory_order_relaxed), counterTotal[id].fetch_add(n, std::memory_order_relaxed);
}
#ifdef __wasm__
#define PROFILE_EXPORT(name) extern "C" __attribute__((export_name(#name)))
#else
#define PROFILE_EXPORT(name) extern "C" __attribute__((visibility("default"), used))
#endif
// for libraries outside wika (std/gpu's wikagpu.cpp finds them with dlsym; gpu.js through wika.js)
PROFILE_EXPORT(wika_profile_counter) int wika_profile_counter(const char* name) { return profileCounter(name); }
PROFILE_EXPORT(wika_profile_add) void wika_profile_add(int id, int64_t n) { profileAdd(id, n); }
PROFILE_EXPORT(wika_profile_frame) uint32_t wika_profile_frame() { return frameNow.load(std::memory_order_relaxed); }  // (the frame under way)
PROFILE_EXPORT(wika_profile_event) void wika_profile_event(const char* kind, const char* name, double us) { profileEvent(kind, name, us); }
static std::string countersJson() {  // the counters' totals
  std::string o;
  for (int i = 0, n = nCounters.load(); i < n; i++)
    if (int64_t t = counterTotal[i].load()) o += (o.empty() ? "" : ",") + jsonStr(counterNames[i]) + ":" + std::to_string(t);
  return o.empty() ? "" : ",\"counters\":{" + o + "}";
}
static std::string eventJson(const Event& e) {
  char b[64];
  snprintf(b, sizeof b, ",\"us\":%.0f}", e.us);
  return "{\"kind\":" + jsonStr(e.kind) + (e.name[0] ? ",\"name\":" + jsonStr(e.name) : "") + b;
}
static std::string eventsReport(double p50) {  // each kind's events in all; then each slow frame, what happened in it
  u32 n = std::min(nEvents.load(), NE);
  if (!n) return "";
  struct Sum { uint64_t n = 0; double us = 0, max = 0; };
  std::map<std::string, Sum> kinds;
  for (u32 i = 0; i < n; i++) {
    Sum& s = kinds[events[i].kind];
    s.n++, s.us += events[i].us, s.max = std::max(s.max, (double)events[i].us);
  }
  std::string o = "{\"type\":\"events\"" + std::string(nEvents.load() > NE ? ",\"dropped\":" + std::to_string(nEvents.load() - NE) : "") + ",\"kinds\":{";
  bool first = true;
  for (auto& [k, s] : kinds) {
    char b[128];
    snprintf(b, sizeof b, ":{\"n\":%llu,\"us\":%.0f,\"maxUs\":%.0f,\"slowest\":[", (unsigned long long)s.n, s.us, s.max);
    std::vector<const Event*> top;  // its 10 slowest, named (which compile took the time)
    for (u32 i = 0; i < n; i++) if (k == events[i].kind) top.push_back(&events[i]);
    size_t m = std::min<size_t>(10, top.size());
    std::partial_sort(top.begin(), top.begin() + m, top.end(), [](const Event* a, const Event* b) { return a->us > b->us; });
    std::string sl;
    for (size_t j = 0; j < m; j++) sl += (j ? "," : "") + eventJson(*top[j]);
    o += (first ? "" : ",") + jsonStr(k) + b + sl + "]}", first = false;
  }
  o += "}}\n";
  if (frameRecs.empty()) return o;
  double over = std::max(2 * p50, p50 + 4);  // slow: twice the median frame, and 4 ms more
  std::vector<std::vector<const Event*>> in(frameRecs.size());
  for (u32 i = 0; i < n; i++) if (events[i].frame < in.size()) in[events[i].frame].push_back(&events[i]);
  for (size_t f = 0; f < frameRecs.size(); f++) {
    if (frameRecs[f].ms <= over) continue;
    auto& es = in[f];
    std::sort(es.begin(), es.end(), [](const Event* a, const Event* b) { return a->us > b->us; });
    double sum = 0;
    for (auto* e : es) sum += e->us;
    char b[160];
    snprintf(b, sizeof b, "{\"type\":\"hitch\",\"n\":%zu,\"ms\":%.3f,\"p50\":%.3f,\"eventsMs\":%.3f,\"events\":[", f, frameRecs[f].ms, p50, sum / 1000);
    o += b;
    for (size_t i = 0; i < es.size() && i < 16; i++) o += (i ? "," : "") + eventJson(*es[i]);
    o += "]}\n";
  }
  return o;
}
static std::string framesReport() {  // the frames' summary, then each frame
  if (frameRecs.empty()) return eventsReport(0);
  std::vector<double> ms;
  uint32_t hist[48] = {};
  for (auto& f : frameRecs) ms.push_back(f.ms), hist[f.ms >= 1 / 1024.0 ? std::min(47, log2of(uint64_t(f.ms * 1024))) : 0]++;
  std::sort(ms.begin(), ms.end());
  auto pct = [&](double p) { return ms[std::min(ms.size() - 1, size_t(p * double(ms.size())))]; };
  std::string h;  // ms by log2 buckets, keyed by lower bound in ms
  for (int k = 0; k < 48; k++) if (hist[k]) {
    char b[64];
    snprintf(b, sizeof b, "%s\"%g\":%u", h.empty() ? "" : ",", double(1ull << k) / 1024, hist[k]);
    h += b;
  }
  char b[256];
  snprintf(b, sizeof b, "{\"type\":\"frames\",\"n\":%zu,\"ms\":{\"p50\":%.3f,\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f},\"msLog2\":{", frameRecs.size(), pct(0.5), pct(0.95), pct(0.99), ms.back());
  std::string o = b + h + "}";
  {  // each counter's per-frame percentiles (frames that didn't count it: 0)
    std::vector<std::vector<int64_t>> per(nCounters.load());
    for (auto& c : frameCounts) per[c.id].push_back(c.n);
    std::string cs;
    for (size_t i = 0; i < per.size(); i++) {
      auto& v = per[i];
      if (v.empty()) continue;
      v.resize(frameRecs.size(), 0), std::sort(v.begin(), v.end());
      auto at = [&](double p) { return std::to_string(v[std::min(v.size() - 1, size_t(p * double(v.size())))]); };
      cs += (cs.empty() ? "" : ",") + jsonStr(counterNames[i]) + ":{\"p50\":" + at(0.5) + ",\"p95\":" + at(0.95) + ",\"max\":" + std::to_string(v.back()) + "}";
    }
    if (!cs.empty()) o += ",\"counters\":{" + cs + "}";
  }
  o += "}\n";
  size_t c = 0;
  for (size_t i = 0; i < frameRecs.size(); i++) {
    snprintf(b, sizeof b, "{\"type\":\"frame\",\"n\":%zu,\"ms\":%.3f", i, frameRecs[i].ms);
    o += b;
    if (profilePass == PASS_COUNTS) o += ",\"steps\":" + std::to_string(frameRecs[i].steps) + ",\"allocs\":" + std::to_string(frameRecs[i].allocs);
    std::string cs;
    for (; c < frameCounts.size() && frameCounts[c].frame == i; c++) cs += (cs.empty() ? "" : ",") + jsonStr(counterNames[frameCounts[c].id]) + ":" + std::to_string(frameCounts[c].n);
    o += (cs.empty() ? "" : ",\"counters\":{" + cs + "}") + (i < frameStates.size() ? ",\"state\":\"" + frameStates[i] + "\"" : "") + "}\n";
  }
  return o + eventsReport(pct(0.5));
}
static std::string samplesReport();
static std::string timeReport();
static std::string runFields() {  // every header's: the run's wall time and its end state
  char b[96];
  snprintf(b, sizeof b, ",\"seconds\":%.6f,\"state\":\"", now() - startedAt);
  return b + stateFingerprint() + "\"" + countersJson();
}
// ---- gpu fns run on the CPU (gpu_eval.cpp's gangs): their GpuStats, by unit (a specialization is a unit of its own)
namespace {
struct GpuEntry {
  const void* unit;
  std::string file, name;
  int line;
  GpuStats s;
  GpuEntry(const void* u, const std::string& f, const std::string& n, int l) : unit(u), file(f), name(n), line(l) {}
};
std::mutex gpuMu;
std::deque<GpuEntry> gpuEntries;  // (a deque: each GpuStats stays where it is)
}  // namespace
GpuStats* profileGpu(const void* unit, const std::string& file, const std::string& name, int line) {
  if (profilePass < 0) return nullptr;
  std::lock_guard<std::mutex> lock(gpuMu);
  for (auto& e : gpuEntries) if (e.unit == unit && e.line == line && e.name == name && e.file == file) return &e.s;
  return &gpuEntries.emplace_back(unit, file, name, line).s;
}
static std::string gpuReport() {  // a record per gpu fn that ran on the CPU, its units' counts summed
  std::lock_guard<std::mutex> lock(gpuMu);
  std::map<std::tuple<std::string, int, std::string>, std::array<uint64_t, 7>> by;
  for (auto& e : gpuEntries) {
    auto& a = by[{e.file, e.line, e.name}];
    const GpuStats& s = e.s;
    uint64_t v[7] = {s.invocations, s.nodes, s.slots, s.live, s.byLane, s.gathers, s.alone};
    for (int i = 0; i < 7; i++) a[i] += v[i];
  }
  std::string o;
  for (auto& [k, a] : by) {
    if (!a[0]) continue;
    auto& [file, line, name] = k;
    std::string d = declFields(file, name);
    char b[200];
    snprintf(b, sizeof b, ",\"invocations\":%llu,\"alone\":%llu,\"nodes\":%llu,\"byLane\":%llu,\"gathers\":%llu", (unsigned long long)a[0],
             (unsigned long long)a[6], (unsigned long long)a[1], (unsigned long long)a[4], (unsigned long long)a[5]);
    o += "{\"type\":\"gpu\",\"file\":" + jsonStr(file) + ",\"name\":" + jsonStr(name) + (d.empty() ? ",\"line\":" + std::to_string(line) : d) + b;
    if (a[2]) snprintf(b, sizeof b, ",\"laneFill\":%.4f", double(a[3]) / double(a[2])), o += b;
    o += "}\n";
  }
  return o;
}

namespace {
std::mutex recordsMu;
std::string records;  // profileRecord's, a line each
}  // namespace
// wika --evidence f: f's results beside its f32 translation's
namespace {
std::mutex evidenceMu;
uint64_t evidenceCalls, evidenceDiffer;
double evidenceAbs, evidenceRel;
}  // namespace
void profileEvidence(double r64, double r32) {
  std::lock_guard<std::mutex> lock(evidenceMu);
  evidenceCalls++;
  if (r64 == r32 || (r64 != r64 && r32 != r32)) return;
  evidenceDiffer++;
  double d = std::fabs(r64 - r32), m = std::max(std::fabs(r64), 1e-30);
  if (d != d) d = INFINITY;
  evidenceAbs = std::max(evidenceAbs, d), evidenceRel = std::max(evidenceRel, d / m);
}
static std::string evidenceReport() {
  if (evidenceName.empty()) return "";
  std::string fields;
  for (auto& [k, d] : decls)
    if (d.name == evidenceName) { fields = ",\"file\":" + jsonStr(d.file) + declFields(d.file, d.name); break; }
  char b[200];
  snprintf(b, sizeof b, ",\"as\":\"%s\",\"calls\":%llu,\"differ\":%llu,\"maxAbs\":%s,\"maxRel\":%s}\n", evidenceAs == 1 ? "f32" : "f64",
           (unsigned long long)evidenceCalls, (unsigned long long)evidenceDiffer, jsonNumber(std::isinf(evidenceAbs) ? 1e308 : evidenceAbs).c_str(), jsonNumber(std::isinf(evidenceRel) ? 1e308 : evidenceRel).c_str());
  return "{\"type\":\"evidence\",\"name\":" + jsonStr(evidenceName) + fields + b;
}
static std::string reportOf();
// One JSON object per line: a header, then each function that ran, by file, line and name; gpu fns that ran on the CPU.
static std::string ablateReport();
static std::string causalReport();
static std::string sitesReport();
static std::string tiers;  // tierRecords(), taken before any report lock (a compile holds codeMu, then takes them)
std::string profileReport() {
  tiers = tierRecords();
  std::string o = reportOf() + gpuReport() + evidenceReport() + ablateReport() + causalReport();
  std::lock_guard<std::mutex> lock(recordsMu);
  return o + records;
}
static std::string reportOf() {
  if (profilePass == PASS_SAMPLES) return samplesReport();
  if (profilePass == PASS_TIME) return timeReport();
  if (profilePass == PASS_WALL) return "{\"type\":\"profile\",\"version\":1,\"pass\":\"wall\"" + runFields() + "}\n" + tiers + framesReport();
  credit();
  std::lock_guard<std::mutex> lock(entriesMu);
  std::vector<const Entry*> ran;
  uint64_t allocs = topAllocs;
  for (size_t i = 0; i < entries.size(); i++)
    if (Entry& e = entries[i]; e.calls || e.iters || e.allocs) ran.push_back(&e), allocs += e.allocs;
  std::sort(ran.begin(), ran.end(), [](const Entry* a, const Entry* b) {
    return a->file != b->file ? a->file < b->file : a->line != b->line ? a->line < b->line : a->name < b->name;
  });
  std::string o = "{\"type\":\"profile\",\"version\":1,\"pass\":\"counts\"" + runFields() + ",\"allocs\":" + std::to_string(allocs) +
                  ",\"topAllocs\":" + std::to_string(topAllocs) + "}\n";
  for (const Entry* e : ran)
    o += "{\"type\":\"fn\",\"file\":" + jsonStr(e->file) + ",\"name\":" + jsonStr(e->name) + ",\"line\":" + std::to_string(e->line) +
         ",\"end\":" + std::to_string(e->end) + ",\"hash\":" + jsonStr(e->hash) + (e->deep.empty() ? "" : ",\"deep\":" + jsonStr(e->deep)) + (e->open ? ",\"deepOpen\":true" : "") + ",\"calls\":" + std::to_string(e->calls.load()) +
         ",\"iters\":" + std::to_string(e->iters.load()) + ",\"allocs\":" + std::to_string(e->allocs.load()) +
         (frameRecs.empty() ? "" : ",\"callsPerFrame\":" + histJson(e->callsHist, 48)) + (frameRecs.empty() || !e->iters ? "" : ",\"itersPerFrame\":" + histJson(e->itersHist, 48)) + "}\n";
  // (counted fns stay in tier 1: the ones called often enough to have gone to tier 2 are recorded as if they had, for --warm)
  std::string tiered = tiers;
  for (const Entry* e : ran)
    if (std::string r = "{\"type\":\"tier\",\"name\":" + jsonStr(e->name) + "}\n"; tierCalls() && e->calls >= tierCalls() && tiered.find(r) == std::string::npos) tiered += r;
  return o + tiered + sitesReport() + framesReport();
}
// {"type":"allocsite",...}: where objects were made, most first (see SiteTrack)
static std::string sitesReport() {
  siteFlush();
  std::map<SiteKey, SiteStat> all;
  {
    std::lock_guard<std::mutex> lock(tracksMu);
    for (SiteTrack* t : tracks) {
      std::lock_guard<std::mutex> l(t->mu);
      for (auto& [k, st] : t->sites) {
        SiteStat& a = all[k];
        a.count += st.count, a.bytes += st.bytes, a.survived += st.survived, a.young += st.young;
      }
    }
  }
  std::vector<std::pair<SiteKey, SiteStat>> v(all.begin(), all.end());
  std::stable_sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.count > b.second.count; });
  std::string o;
  for (auto& [k, st] : v) {
    auto [fn, line, kind] = k;
    bool top = fn == ~0u;
    o += "{\"type\":\"allocsite\",\"file\":" + jsonStr(top ? std::string() : entries[fn].file) + ",\"name\":" + jsonStr(top ? std::string("(top)") : entries[fn].name) +
         ",\"line\":" + std::to_string(line) + ",\"kind\":" + jsonStr(allocKindName(kind)) + ",\"count\":" + std::to_string(st.count) +
         ",\"bytes\":" + std::to_string(st.bytes) + ",\"survived\":" + std::to_string(st.survived) + (st.young ? ",\"young\":" + std::to_string(st.young) : "") + "}\n";
  }
  return o;
}

static V n_frameMark() { return profileFrame(), NIL; }  // a frame ended, for a program that doesn't call present()
#ifndef __wasm__
std::string callSite();  // jit.cpp
#endif
static V n_profileSite() {  // profileSite(): where the code calling this library was called from (nil when not profiling)
#ifndef __wasm__
  if (profilePass >= 0)
    if (std::string s = callSite(); !s.empty()) return box(newStr(s));
#endif
  return NIL;
}
PROFILE_EXPORT(wika_profile_record) void wika_profile_record(const char* json) {  // a library's record (wikagpu.cpp's buffers)
  if (profilePass < 0 || !json) return;
  std::lock_guard<std::mutex> lock(recordsMu);
  records += std::string(json) + "\n";
}
void profileNote(const std::string& json) { wika_profile_record(json.c_str()); }
static V n_profileRecord(V m) {  // profileRecord({type: "parity", ...}): a record of the profile's, as JSON (nothing when not profiling)
  if (profilePass < 0) return NIL;
  if (!is(m, K::Map)) ERR("@argument profileRecord(record) expects a map, got %s", typeName(m));
  std::string j = toJs(m, false);
  std::lock_guard<std::mutex> lock(recordsMu);
  records += j + "\n";
  return NIL;
}
static V n_profileCount(V name, V n) {  // profileCount("hits", 3): adds to a counter of the profile's (none when not profiling)
  if (profilePass < 0) return NIL;
  if (!is(name, K::Str) || !isNum(n)) ERR("@argument profileCount(name, n) expects a string and a number, got %s and %s", typeName(name), typeName(n));
  char b[40];
  std::string_view s = as<Str>(name)->sv();
  if (s.size() >= sizeof b) ERR("@argument profileCount(name, n): a name of under 40 bytes, got %zu", s.size());
  memcpy(b, s.data(), s.size()), b[s.size()] = 0;
  return profileAdd(profileCounter(b), (int64_t)num(n)), NIL;
}
// ---- wika --ablate f: f's results kept in one run and returned in place of running it in the next ----
namespace {
std::vector<std::string> kept;  // each call's result, encoded (ablateEncode)
size_t keptAt;
uint64_t ablateCalls;
thread_local bool ablateInside;
// A result as bytes another run reads back: n a number (8 bytes), t f z true false nil, s a string, l a list, m a map
// (its keys and values in order), b a buffer (f32s and the like: its element kind, its count, its bytes)
void put32(std::string& o, uint64_t n) { o.append((const char*)&n, 8); }
bool encodeKept(std::string& o, V v, int depth) {
  if (depth > 1000) return false;
  if (isNum(v)) { double d = num(v); return o += 'n', o.append((const char*)&d, 8), true; }
  if (v == TRUE_ || v == FALSE_ || v == NIL) return o += v == TRUE_ ? 't' : v == FALSE_ ? 'f' : 'z', true;
  if (is(v, K::Str)) { auto t = as<Str>(v)->sv(); return o += 's', put32(o, t.size()), o.append(t), true; }
  if (is(v, K::List)) {
    auto& xs = as<List>(v)->v();
    o += 'l', put32(o, xs.size());
    for (V x : xs) if (!encodeKept(o, x, depth + 1)) return false;
    return true;
  }
  if (is(v, K::Map)) {
    auto& es = as<Map>(v)->e;
    o += 'm', put32(o, es.size());
    for (auto& [k, x] : es) if (!encodeKept(o, k, depth + 1) || !encodeKept(o, x, depth + 1)) return false;
    return true;
  }
  if (is(v, K::Buf)) {
    Buf* b = bufLive(v);
    return o += 'b', o += b->et, put32(o, b->n), o.append((const char*)b->p, b->n * bufElem(b->et)), true;
  }
  return false;
}
struct KeptReader {
  const std::string& s;
  size_t at = 0;
  uint64_t u64() { uint64_t n = 0; if (at + 8 <= s.size()) memcpy(&n, s.data() + at, 8); at += 8; return n; }
  V get() {  // (each part made is in a list or map already, or on the stack: the collector sees it)
    char k = at < s.size() ? s[at++] : 'z';
    switch (k) {
      case 'n': { uint64_t b = u64(); double d; memcpy(&d, &b, 8); return box(d); }
      case 't': return TRUE_;
      case 'f': return FALSE_;
      case 's': { size_t n = u64(); V r = box(newStr(s.substr(at, n))); at += n; return r; }
      case 'l': {
        size_t n = u64();
        List* l = make<List>();
        volatile V keep = box(l);
        (void)keep;
        for (size_t i = 0; i < n; i++) { V x = get(); l->v().push_back(x); }
        return box(l);
      }
      case 'm': {
        size_t n = u64();
        Map* m = make<Map>();
        volatile V keep[2] = {box(m)};
        (void)keep;
        for (size_t i = 0; i < n; i++) { V key = get(); keep[1] = key; V x = get(); mapSet(m, key, x); }
        return box(m);
      }
      case 'b': {
        char et = s[at++];
        size_t n = u64();
        Buf* b = newBuf(et, n);
        memcpy(b->p, s.data() + at, n * bufElem(et)), at += n * bufElem(et);
        return box(b);
      }
      default: return NIL;
    }
  }
};
}  // namespace
static V n_ablateIn() { return ablateInside ? FALSE_ : (ablateInside = true, TRUE_); }
static V n_ablateKeep(V r) {
  ablateInside = false, ablateCalls++;
  std::string o;
  if (!encodeKept(o, r, 0))
    ERR("@argument wika --ablate %s: it returned a %s; ablation keeps numbers, bools, strings, nil, buffers (f32s, ...), and lists and maps of them", ablateName.c_str(), typeName(r));
  kept.push_back(std::move(o));
  return r;
}
static V n_ablateNext() {
  ablateInside = false, ablateCalls++;
  if (keptAt >= kept.size()) ERR("@replay wika --ablate %s: this run called it more often than the run that kept its results (%zu calls): is it pure?", ablateName.c_str(), kept.size());
  KeptReader r{kept[keptAt++]};
  return r.get();
}
std::string ablateDump() {  // each result: its length, ':', its bytes
  std::string o;
  for (auto& k : kept) o += std::to_string(k.size()) + ":" + k;
  return o;
}
bool ablateLoad(const std::string& s) {
  for (size_t at = 0; at < s.size();) {
    size_t colon = s.find(':', at);
    if (colon == std::string::npos) return false;
    size_t len = strtoull(s.c_str() + at, nullptr, 10);
    if (colon + 1 + len > s.size()) return false;
    kept.push_back(s.substr(colon + 1, len)), at = colon + 1 + len;
  }
  return true;
}
// ---- wika --causal f: Coz's virtual speedup. While f runs on one isolate, every other isolate pauses s times as long:
// a ticker (every half millisecond, while f runs) has each isolate pay what it owes at its next safepoint, and so
// do its frames, channel operations and its end. An isolate woken by another was waiting, and would have waited
// anyway: it is credited, owing nothing from before. The run is then `owed` longer than it would be, so its frames
// per second of virtual time (seconds - owed) are the program's as if f were s faster.
namespace {
std::atomic<int64_t> owedNs;          // the delay owed for f's calls that ended, in ns
std::atomic<int64_t> insideN, insideT0;  // the calls of f running now, and the sum of their start times (ns)
TLS int64_t paidNs = -1;  // (an isolate's, not its thread's: ISO_LOCAL)
TLS int64_t causalT0;
TLS bool causalInside;
ISO_LOCAL(paidNs);
ISO_LOCAL(causalT0);
ISO_LOCAL(causalInside);
std::atomic<uint64_t> causalCalls;
int64_t owedNow(int64_t t) {  // with the calls running now, so far
  int64_t n = insideN.load(std::memory_order_relaxed), sum = insideT0.load(std::memory_order_relaxed);
  return owedNs.load(std::memory_order_relaxed) + (int64_t)((n * t - sum) * causalSpeedup);
}
}  // namespace
void causalPay() {
  if (causalSpeedup <= 0) return;
#ifndef __wasm__
  int64_t t = (int64_t)nowNs(), owed = owedNow(t) - (causalInside ? (int64_t)((t - causalT0) * causalSpeedup) : 0);  // (not its own call's)
  if (paidNs < 0) paidNs = owed;  // (an isolate started now owes nothing from before)
  if (int64_t d = owed - paidNs; d > 20000) {
    timespec ts{(time_t)(d / 1000000000), (long)(d % 1000000000)};
    nanosleep(&ts, nullptr), paidNs += (int64_t)nowNs() - t;  // (as long as it slept: a sleep past d counts toward the next)
  }
#endif
}
void causalWoke() {
  if (causalSpeedup > 0) paidNs = owedNow((int64_t)nowNs()) - (causalInside ? (int64_t)(((int64_t)nowNs() - causalT0) * causalSpeedup) : 0);
}
static void causalTicker() {
#ifndef __wasm__
  static bool started;
  if (started) return;
  started = true;
  std::thread([] {
    for (;;) {
      usleep(500);
      if (insideN.load(std::memory_order_relaxed)) eachVM([](VM* v, void*) { __atomic_fetch_or(&v->poll, 256u, __ATOMIC_RELAXED); }, nullptr);
    }
  }).detach();
#endif
}
static V n_causalIn() {
  if (causalInside) return FALSE_;
  causalPay();
  if (causalSpeedup > 0) causalTicker();
  causalInside = true, causalT0 = (int64_t)nowNs();
  insideT0.fetch_add(causalT0, std::memory_order_relaxed), insideN.fetch_add(1, std::memory_order_relaxed);
  return TRUE_;
}
static V n_causalOut(V r) {
  int64_t t = (int64_t)nowNs(), d = (int64_t)((t - causalT0) * causalSpeedup);
  causalInside = false, causalCalls++;
  if (paidNs < 0) paidNs = owedNow(t);
  owedNs.fetch_add(d, std::memory_order_relaxed), paidNs += d;  // (this isolate's own part: paid, by being f)
  insideN.fetch_sub(1, std::memory_order_relaxed), insideT0.fetch_sub(causalT0, std::memory_order_relaxed);
  return r;
}
static std::string causalReport() {
  if (causalSpeedup < 0) return "";
  char b[200];
  snprintf(b, sizeof b, "{\"type\":\"causal\",\"name\":%s,\"speedup\":%g,\"calls\":%llu,\"owed\":%.6f}\n", jsonStr(causalName).c_str(), causalSpeedup,
           (unsigned long long)causalCalls.load(), owedNs.load() / 1e9);
  return b;
}
static std::string ablateReport() {
  if (ablateAs < 0) return "";
  return "{\"type\":\"ablated\",\"name\":" + jsonStr(ablateName) + ",\"as\":\"" + (ablateAs ? "substituted" : "kept") + "\",\"calls\":" + std::to_string(ablateCalls) +
         (ablateAs && keptAt < kept.size() ? ",\"unused\":" + std::to_string(kept.size() - keptAt) : "") + "}\n";
}
void profileInit() {
  native<n_causalIn>("causal@in"), native<n_causalOut>("causal@out");
  native<n_ablateIn>("ablate@in"), native<n_ablateKeep>("ablate@keep"), native<n_ablateNext>("ablate@next");
  vm->helpers[H_PROFIN] = (void*)rt_profIn, vm->helpers[H_PROFOUT] = (void*)rt_profOut, vm->helpers[H_PROFTO] = (void*)rt_profTo, vm->helpers[H_PROFLINE] = (void*)rt_profLine;
  native<n_frameMark>("frameMark");
  native<n_profileCount>("profileCount");
  native<n_profileRecord>("profileRecord");
  native<n_profileSite>("profileSite");
}

// ---- --pass samples: where time goes ----
// A ticker, every millisecond or so (jittered, so it doesn't beat with 60 Hz frames), signals each thread that runs
// isolates and is on a core at that moment (so it samples CPU time, not waiting). The handler records the
// interrupted pc and the return addresses up the frame-pointer chain into a ring, and does nothing else (no locks, no
// allocation); the ticker names them later (codeFrames, under codeMu), before code a reload replaces can be freed.
// A sample's function is its innermost wika frame (code inlined into another is its own); `native` counts the
// samples taken in the runtime (a builtin, the collector, the gpu runner) on that function's behalf. Code runs
// as it does unprofiled: tier 2, inlining and all. Natively only: wasm can't be interrupted.
#if !__wasm__
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <thread>
namespace {
constexpr int DEPTH = 64;
constexpr size_t RING = 1 << 13;
struct Sample { std::atomic<uint64_t> ready{0}; uint32_t n; uint8_t act; uintptr_t lr, pc[DEPTH]; };  // pc[0]: where it was; then return addresses
Sample* ring;
std::atomic<uint64_t> head{0}, dropped{0};
uint64_t tail;
struct Th { pthread_t th; mach_port_t port; uint8_t activity; };
Th threads[512];
std::atomic<int> nthreads{0};
double interval = 0.001;

void onSample(int, siginfo_t*, void* uc) {
  int saved = errno;
  auto* mc = ((ucontext_t*)uc)->uc_mcontext;
  uint64_t i = head.load(std::memory_order_relaxed);
  do {
    if (i - __atomic_load_n(&tail, __ATOMIC_ACQUIRE) >= RING) return dropped.fetch_add(1, std::memory_order_relaxed), void(errno = saved);
  } while (!head.compare_exchange_weak(i, i + 1, std::memory_order_relaxed));
  Sample& s = ring[i % RING];
#if __x86_64__
  uintptr_t sp = mc->__ss.__rsp, *f = (uintptr_t*)mc->__ss.__rbp;
  s.pc[0] = mc->__ss.__rip, s.n = 1, s.act = ACT_RUN, s.lr = 0;
#else
  uintptr_t sp = mc->__ss.__sp, *f = (uintptr_t*)mc->__ss.__fp;
  s.pc[0] = mc->__ss.__pc, s.n = 1, s.act = ACT_RUN, s.lr = mc->__ss.__lr;
#endif
  pthread_t me = pthread_self();
  for (int k = 0, n = nthreads.load(std::memory_order_acquire); k < n; k++) if (threads[k].th == me) s.act = threads[k].activity;
  for (; s.n < DEPTH && f && (uintptr_t)f >= sp && (uintptr_t)f < sp + (64u << 20) && !((uintptr_t)f & 7);) {
    s.pc[s.n++] = f[1];
    auto* up = (uintptr_t*)f[0];
    if (up <= f) break;
    f = up;
  }
  s.ready.store(i + 1, std::memory_order_release);
  errno = saved;
}

struct Agg { uint64_t self = 0, native = 0, total = 0, compile = 0, gc = 0; };
std::map<std::pair<std::string, std::string>, Agg> fns;  // (file, name)
std::map<std::pair<std::string, int>, uint64_t> lines;   // (file, line): samples whose innermost wika frame is there
std::map<std::string, uint64_t> stacks;                  // "outer;inner" (names), for flame graphs
uint64_t taken, outside, compiling, collecting;
TLS uint8_t* myActivity;
std::mutex aggMu;

void drain() {  // name what the ring holds (codeMu: no code is freed meanwhile)
  Locked code(codeMu);
  std::lock_guard<std::mutex> lock(aggMu);
  CodeFrame fr[256];
  for (;;) {
    Sample& s = ring[tail % RING];
    if (s.ready.load(std::memory_order_acquire) != tail + 1) break;
    int n = 0;
    // A function that hasn't saved its frame (a leaf: a runtime helper, optimized code that calls nothing) has its
    // caller only in lr; one that has, has it in the chain too, and in lr perhaps the return from its last call.
    bool lrCaller = inJitCode(s.lr) && (s.n < 2 || s.pc[1] != s.lr) && (!inJitCode(s.pc[0]) || codeStartOf((void*)(s.pc[0])) != codeStartOf((void*)(s.lr - 4)));
    for (uint32_t k = 0; k < s.n && n < 200; k++) {
      if (inJitCode(s.pc[k])) n += codeFrames(k ? s.pc[k] - 4 : s.pc[k], fr + n, 256 - n);  // (a return address: its call)
      if (k == 0 && lrCaller && n < 200) n += codeFrames(s.lr - 4, fr + n, 256 - n);
    }
    taken++, compiling += s.act == ACT_COMPILE, collecting += s.act == ACT_GC;
    if (!n) outside++;
    else {
      Agg& top = fns[{*fr[0].file, *fr[0].name}];
      top.self++, top.native += !inJitCode(s.pc[0]), top.compile += s.act == ACT_COMPILE, top.gc += s.act == ACT_GC;
      lines[{*fr[0].file, fr[0].line}]++;
      std::string st;
      std::set<std::pair<std::string, std::string>> seen;
      for (int k = n; k-- > 0;) {
        st += (st.empty() ? "" : ";") + *fr[k].name;
        if (seen.insert({*fr[k].file, *fr[k].name}).second) fns[{*fr[k].file, *fr[k].name}].total++;
      }
      stacks[st]++;
    }
    __atomic_store_n(&tail, tail + 1, __ATOMIC_RELEASE);
  }
}
std::atomic<bool> tickerStop;
std::thread tickerThread;
void ticker() {
  uint64_t rnd = 0x9e3779b97f4a7c15ull;
  for (int tick = 0; !tickerStop.load(std::memory_order_relaxed); tick++) {
    rnd ^= rnd << 13, rnd ^= rnd >> 7, rnd ^= rnd << 17;
    double d = interval * (0.5 + double(rnd >> 11) / double(1ull << 53));  // 0.5x..1.5x
    timespec t{(time_t)d, (long)((d - (time_t)d) * 1e9)};
    while (nanosleep(&t, &t) == -1 && errno == EINTR) {}
    for (int k = 0, n = nthreads.load(std::memory_order_acquire); k < n; k++) {
      thread_basic_info_data_t info;
      mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
      if (thread_info(threads[k].port, THREAD_BASIC_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS && info.run_state == TH_STATE_RUNNING)
        pthread_kill(threads[k].th, SIGPROF);
    }
    if (tick % 16 == 15) drain();
  }
}
}  // namespace

uint8_t* profileActivitySlot() { return myActivity; }
void profileThread() {
  if (profilePass != PASS_SAMPLES || !ring) return;
  int k = nthreads.load();
  if (k >= 512) return;
  threads[k] = {pthread_self(), pthread_mach_thread_np(pthread_self()), ACT_RUN};
  myActivity = &threads[k].activity;
  nthreads.store(k + 1, std::memory_order_release);
}
bool profileStart(int pass, double every) {
  profilePass = pass, frameAt = startedAt = now();
  if (pass == PASS_TIME) return inferEffectsWanted = true;
  if (pass == PASS_COUNTS) return profOn = noTier = inferEffectsWanted = true;
  inferEffectsWanted = true;  // (each function's line range and hashes, for the report)
  if (pass == PASS_SAMPLES) {
    if (every > 0) interval = every;
    ring = new Sample[RING];
    struct sigaction sa = {};
    sa.sa_sigaction = onSample, sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask), sigaction(SIGPROF, &sa, nullptr);
    profileThread();
    tickerThread = std::thread(ticker);
    // stopped at exit, before the static destructors: a ticker still draining would lock a destroyed mutex
    atexit([] { tickerStop = true; tickerThread.join(); });
  }
  return true;
}
static std::string samplesReport() {
  drain();
  std::lock_guard<std::mutex> lock(aggMu);
  std::lock_guard<std::mutex> lock2(entriesMu);
  char head[256];
  snprintf(head, sizeof head, "\"interval\":%g,\"samples\":%llu,\"outside\":%llu,\"compile\":%llu,\"gc\":%llu,\"dropped\":%llu}\n",
           interval, (unsigned long long)taken, (unsigned long long)outside, (unsigned long long)compiling, (unsigned long long)collecting, (unsigned long long)dropped.load());
  std::string o = "{\"type\":\"profile\",\"version\":1,\"pass\":\"samples\"" + runFields() + "," + head;
  std::vector<std::pair<std::pair<std::string, std::string>, Agg>> fs(fns.begin(), fns.end());
  auto lineOf = [](const std::pair<std::string, std::string>& k) { auto it = decls.find(k.first + '\0' + k.second); return it == decls.end() ? 0 : it->second.line; };
  std::sort(fs.begin(), fs.end(), [&](auto& a, auto& b) { return a.first.first != b.first.first ? a.first.first < b.first.first : lineOf(a.first) != lineOf(b.first) ? lineOf(a.first) < lineOf(b.first) : a.first.second < b.first.second; });
  for (auto& [k, a] : fs)
    o += "{\"type\":\"fn\",\"file\":" + jsonStr(k.first) + ",\"name\":" + jsonStr(k.second) + declFields(k.first, k.second) + ",\"self\":" + std::to_string(a.self) +
         ",\"native\":" + std::to_string(a.native) + ",\"compile\":" + std::to_string(a.compile) + ",\"gc\":" + std::to_string(a.gc) + ",\"total\":" + std::to_string(a.total) + "}\n";
  for (auto& [k, n] : lines) o += "{\"type\":\"line\",\"file\":" + jsonStr(k.first) + ",\"line\":" + std::to_string(k.second) + ",\"self\":" + std::to_string(n) + "}\n";
  for (auto& [st, n] : stacks) o += "{\"type\":\"stack\",\"stack\":" + jsonStr(st) + ",\"n\":" + std::to_string(n) + "}\n";
  return o + tiers + framesReport();
}
#else
uint8_t* profileActivitySlot() { return nullptr; }
void profileThread() {}
bool profileStart(int pass, double) {
  profilePass = pass, frameAt = startedAt = now();
  if (pass == PASS_TIME) return inferEffectsWanted = true;
  if (pass == PASS_COUNTS) return profOn = noTier = inferEffectsWanted = true;
  return pass == PASS_WALL ? inferEffectsWanted = true : false;  // (samples: natively only)
}
static std::string samplesReport() { return ""; }
#endif

// --pass time --time f,g: those functions' calls timed exactly, on entry and exit: in them in all (`ms`, their timed
// callees included), in them alone (`selfMs`), and each call's duration as a log2 histogram (`callUs`: calls by
// lower bound in microseconds), where a hitch shows as the few calls far to the right. The rest of the program runs
// as it does unprofiled; the timed functions stay in tier 1 (and are never inlined), so they run as tier 1 does.
static std::string timeReport() {
  std::lock_guard<std::mutex> lock(entriesMu);
  std::string o = "{\"type\":\"profile\",\"version\":1,\"pass\":\"time\"" + runFields() + "}\n";
  for (size_t i = 0; i < entries.size(); i++) {
    Entry& e = entries[i];
    if (!e.calls) continue;
    uint32_t h[48];
    for (int k = 0; k < 48; k++) h[k] = e.durHist[k].load();
    std::string hist;
    for (int k = 0; k < 48; k++) if (h[k]) hist += (hist.empty() ? "" : ",") + ("\"" + std::to_string(k ? 1ull << k : 0) + "\":" + std::to_string(h[k]));
    char b[160];
    snprintf(b, sizeof b, ",\"calls\":%llu,\"iters\":%llu,\"ms\":%.6f,\"selfMs\":%.6f,\"callUs\":{", (unsigned long long)e.calls.load(), (unsigned long long)e.iters.load(), e.ns.load() / 1e6, e.selfNs.load() / 1e6);
    o += "{\"type\":\"fn\",\"file\":" + jsonStr(e.file) + ",\"name\":" + jsonStr(e.name) + ",\"line\":" + std::to_string(e.line) + ",\"end\":" + std::to_string(e.end) +
         ",\"hash\":" + jsonStr(e.hash) + (e.deep.empty() ? "" : ",\"deep\":" + jsonStr(e.deep)) + b + hist + "}}\n";
  }
  return o + tiers + framesReport();
}
void profileTime(const std::string& names) {  // --time f,g
  size_t a = 0;
  for (size_t b; a <= names.size(); a = b + 1) {
    b = names.find(',', a);
    if (b == std::string::npos) b = names.size();
    if (b > a) timed.insert(names.substr(a, b - a));
  }
  timing = true;
}
