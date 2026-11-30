// fut --profile out.prof: exact counts per function, the same natively and in wasm, and the same every run.
//
// With profOn, every function's code counts its calls (rt_profIn, at its entry), its loops' iterations (an add to
// its iters word at each back-edge: gen_a64.h / gen_wasm.h profLoop) and the objects allocated while it is the
// innermost fut function running (its self allocations, builtins it calls included): a shadow stack of the
// functions running, per isolate, and the allocator's exact count (gcAllocations) read at each entry and exit.
// Tier 2 is off (noTier), so these are tier 1's counts: optimized code inlines and moves work, and the counts
// would depend on when the sampler happened to tier a function up.
//
// Entries are kept by file, name and the hash of the declaration's lines (fut map's "hash"), so a reload that keeps a
// function reuses its counts, and one that changes it starts an entry of its own. A lambda is named by its
// owner and line ("draw@12") and keeps its entry across reloads of its owner.
//
// What it doesn't follow: a fiber's yield (the shadow stack is the isolate's, so after a switch the
// allocations go to whatever was pushed last), and an error a builtin catches (fut code's catches put the stack back).
#include "fut.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>

bool profOn;

namespace {
struct Entry {
  std::string file, name, hash, deep;
  bool open = false;
  int line, end;
  std::atomic<uint64_t> calls{0}, iters{0}, allocs{0};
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
    if (i / CHUNK >= CHUNKS) fprintf(stderr, "fut: --profile: too many functions\n"), abort();
    if (!chunk[i / CHUNK]) chunk[i / CHUNK] = new Entry[CHUNK];
    return chunk[i / CHUNK][i % CHUNK];
  }
  void added() { n.fetch_add(1, std::memory_order_release); }
} entries;
std::mutex entriesMu;
std::unordered_map<std::string, u32> byKey;  // file, name and hash (a lambda's: none, see profileSpan)

struct Shadow { std::vector<u32> ids; uint64_t mark = 0; };  // the functions running, innermost last; allocations at the last change
TLS Shadow shadow;
ISO_LOCAL(shadow);

uint64_t topAllocs;  // allocations while no fut function ran (the program's top level, and builtins it called directly)

void credit() {  // what was allocated since the last change goes to the innermost function
  uint64_t now = gcAllocations(), d = now - shadow.mark;
  shadow.mark = now;
  if (!d) return;
  if (shadow.ids.empty()) __atomic_fetch_add(&topAllocs, d, __ATOMIC_RELAXED);
  else entries[shadow.ids.back()].allocs.fetch_add(d, std::memory_order_relaxed);
}
uint64_t rt_profIn(uint64_t id) {
  credit();
  entries[id].calls.fetch_add(1, std::memory_order_relaxed);
  if (shadow.ids.capacity() == 0) shadow.ids.reserve(1024);
  shadow.ids.push_back((u32)id);
  return shadow.ids.size();
}
V rt_profOut(V result) {
  credit();
  if (!shadow.ids.empty()) shadow.ids.pop_back();
  return result;
}
V rt_profTo(uint64_t depth, V caught) {  // a catch: the functions the error left are no longer running
  credit();
  if (depth < shadow.ids.size()) shadow.ids.resize(depth);
  return caught;
}
}  // namespace

// FNV-1a over lines line..end of src, as written: a declaration's version (fut map --json's "hash")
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

u32 profileEntry(const std::string& file, const std::string& name, int line, int end, const std::string& hash) {
  std::lock_guard<std::mutex> lock(entriesMu);
  auto [it, fresh] = byKey.try_emplace(file + '\0' + name + '\0' + hash, (u32)entries.size());
  if (!fresh) return entries[it->second].line = line, it->second;
  Entry& e = entries.add();
  e.file = file, e.name = name, e.hash = hash, e.line = line, e.end = end;
  entries.added();
  return (u32)(entries.size() - 1);
}
void profileDeep(const std::vector<FnDeep>& deep) {  // the latest compile's: an entry keeps its function's latest
  std::lock_guard<std::mutex> lock(entriesMu);
  std::unordered_map<std::string, const FnDeep*> by;
  for (auto& d : deep) by[d.file + '\0' + d.name] = &d;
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
// One JSON object per line: a header, then each function that ran, by file, line and name.
std::string profileReport() {
  credit();
  std::lock_guard<std::mutex> lock(entriesMu);
  std::vector<const Entry*> ran;
  uint64_t allocs = topAllocs;
  for (size_t i = 0; i < entries.size(); i++)
    if (Entry& e = entries[i]; e.calls || e.iters || e.allocs) ran.push_back(&e), allocs += e.allocs;
  std::sort(ran.begin(), ran.end(), [](const Entry* a, const Entry* b) {
    return a->file != b->file ? a->file < b->file : a->line != b->line ? a->line < b->line : a->name < b->name;
  });
  std::string o = "{\"type\":\"profile\",\"version\":1,\"pass\":\"counts\",\"allocs\":" + std::to_string(allocs) +
                  ",\"topAllocs\":" + std::to_string(topAllocs) + "}\n";
  for (const Entry* e : ran)
    o += "{\"type\":\"fn\",\"file\":" + jsonStr(e->file) + ",\"name\":" + jsonStr(e->name) + ",\"line\":" + std::to_string(e->line) +
         ",\"end\":" + std::to_string(e->end) + ",\"hash\":" + jsonStr(e->hash) + (e->deep.empty() ? "" : ",\"deep\":" + jsonStr(e->deep)) + (e->open ? ",\"deepOpen\":true" : "") + ",\"calls\":" + std::to_string(e->calls.load()) +
         ",\"iters\":" + std::to_string(e->iters.load()) + ",\"allocs\":" + std::to_string(e->allocs.load()) + "}\n";
  return o;
}

void profileInit() {
  vm->helpers[H_PROFIN] = (void*)rt_profIn, vm->helpers[H_PROFOUT] = (void*)rt_profOut, vm->helpers[H_PROFTO] = (void*)rt_profTo;
}
