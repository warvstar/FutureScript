// Runtime: symbols, values, errors, helpers called from compiled code, natives. Portable: the arm64 half
// (executable memory, stack traces, fibers, C calls) is in jit.cpp, the WebAssembly half in wasm.cpp.
#include "wika.h"
#include "numeric.h"
#include <algorithm>
#include <charconv>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <time.h>
#if __wasm__
#include "buffer_loop.h"
#include <wasm_simd128.h>
extern "C" __attribute__((import_module("host"), import_name("pow"))) double host_pow(double, double);
#else
#include <sys/mman.h>
#endif

std::deque<Global> globals;
static std::vector<Fn*> builtins[16];  // by object kind, then method sym
std::vector<V> consts;
std::string mainFile;
void (*pollHook)();
u32 pollEpoch;
std::string* asmListing;
bool inferEffectsWanted;
bool gpuFitWanted;
std::string evidenceName;  // wika --evidence f
int evidenceAs;            // 0: f's own result (and the f32 one beside it); 1: the f32 one in its place
std::string ablateName;    // wika --ablate f
std::string causalName;    // wika --causal f
double causalSpeedup = -1; // its run's virtual speedup of f (0..1), or -1
int ablateAs = -1;         // 0: f runs, its results kept; 1: f doesn't run, the kept results returned in order
bool verbose, noTier, optWasm, osrWasm = true;
u32 hotAt = 1000;  // (compile.h HOT)
static_assert(offsetof(Obj, cid) == 4 && sizeof(Str) == 16 && sizeof(Obj) == 8 && offsetof(Class, isize) == CLS_IRUN + 4);

// ---------------- symbols ----------------
// Names live in blocks that never move (stable storage for the views in `tab`), so symName reads without a lock
// while another isolate's compile interns more. Interning locks.
constexpr int NB = 1024;
static std::atomic<std::string*> nameBlocks[1 << 12];
static std::atomic<int> nnames;
static Mutex symMu;
struct SymSlot { std::string_view s; uint32_t h; int id = -1; };
static std::vector<SymSlot> tab(1 << 10);  // open addressing, FNV-1a, power-of-two size
static SymSlot& symSlot(std::string_view s, uint32_t h) {  // s's slot, or the empty one to put it in
  size_t m = tab.size() - 1, i = h & m;
  while (tab[i].id >= 0 && !(tab[i].h == h && tab[i].s == s)) i = (i + 1) & m;
  return tab[i];
}
int intern(std::string_view s) {
  uint32_t h = 2166136261u;
  for (char c : s) h = (h ^ (uint8_t)c) * 16777619u;
  Locked g(symMu);
  SymSlot& e = symSlot(s, h);
  if (e.id >= 0) return e.id;
  int id = nnames.load(std::memory_order_relaxed);
  if (id >= NB * (1 << 12)) fputs("wika: too many names\n", stderr), exit(1);
  std::string* b = nameBlocks[id / NB].load(std::memory_order_relaxed);
  if (!b) nameBlocks[id / NB].store(b = new std::string[NB], std::memory_order_release);
  b[id % NB] = s;
  e = {b[id % NB], h, id};
  nnames.store(id + 1, std::memory_order_release);
  if ((size_t)(id + 1) * 2 > tab.size())
    for (auto& e : std::exchange(tab, std::vector<SymSlot>(tab.size() * 2))) if (e.id >= 0) symSlot(e.s, e.h) = e;
  return id;
}
int symFind(std::string_view s) {  // its id, -1 if no name s was interned (and none is)
  uint32_t h = 2166136261u;
  for (char c : s) h = (h ^ (uint8_t)c) * 16777619u;
  Locked g(symMu);
  return symSlot(s, h).id;
}
const std::string& symName(int s) { return nameBlocks[s / NB].load(std::memory_order_acquire)[s % NB]; }

static int nextGlobal;
int globalCount() { return nextGlobal; }
static void newGlobalSlot(int slot);
Global& global(int sym) {
  if (Global& g = growAt(globals, sym); g.slot < 0) {
    if (nextGlobal >= MAXG) compileFail("too many globals", false);
    g.slot = nextGlobal, newGlobalSlot(g.slot);
  }
  return globals[sym];
}
Global* findGlobal(int sym) { return (size_t)sym < globals.size() && globals[sym].slot >= 0 ? &globals[sym] : nullptr; }
Global* fnNamed(int sym) {
  Global* g = findGlobal(sym);
  return g && g->kind == 'f' && g->o ? g : nullptr;
}
static Fn* builtin(K k, uint64_t s) { return s < builtins[(int)k].size() ? builtins[(int)k][s] : nullptr; }
// Inline caches live in each isolate's VM block, at the same index in all of them. A new one is made empty in
// every block (no isolate runs the code using it yet); filling and clearing touch only the running isolate's.
static int nics = 1;  // (0 is no cache: Compiler::cache under an editor check, and a site's feedback)
static constexpr uint64_t EMPTY = ~0ull;  // matches no header
static std::vector<int> setICs;
static Mutex icMu;  // nics, setICs, vms
static std::vector<VM*> vms;
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
extern "C" void AnnotateIgnoreWritesBegin(const char*, int), AnnotateIgnoreWritesEnd(const char*, int);
#define TSAN_UNSEEN_BEGIN() AnnotateIgnoreWritesBegin(__FILE__, __LINE__)
#define TSAN_UNSEEN_END() AnnotateIgnoreWritesEnd(__FILE__, __LINE__)
#endif
#endif
#ifndef TSAN_UNSEEN_BEGIN
#define TSAN_UNSEEN_BEGIN()
#define TSAN_UNSEEN_END()
#endif
// Polymorphic sites: a cache filled for one class's instances, then another's, keeps each (header, val) it held here
// (up to 4 classes), which the optimizing tier reads (polyIC) to test the header against each. A fifth makes the site
// megamorphic: it records no more. (A class's instances whose slots moved out of line have a header of their own,
// INST_OUT: its first, made before the layout had its fields, often has; they count as the class.)
static std::unordered_map<int, std::vector<IC>> polys;  // (under icMu)
static uint8_t polyMega[MAXIC];
// What each field read's slow path has seen (by its cache's index; any isolate's, racy: feedback only): SAW_* bits,
// so the optimizing tier tells a site that only reads vectors (v.x) from one reading maps, whose caches stay empty too;
// and 16 once it returned a default (noteDefault)
static uint8_t icSaw[MAXIC];
static bool instKey(uint64_t k) { return (k & (0xffff & ~((uint64_t)INST_OUT << 8))) == (uint64_t)K::Inst && (k >> 16 & 0xffff) != 0xffff; }
static std::vector<int>* icLog;  // (the warm test runner) the caches filled since icLogReset
static void icLogged(IC* ic) { if (icLog) icLog->push_back(int(ic - vm->ics)); }
static void icFill(IC* ic, IC v) {
  icLogged(ic);
  IC old = *ic;
  *ic = v;
  long i = ic - vm->ics;
  if (old.key == v.key || !instKey(old.key) || !instKey(v.key) || i <= 0 || i >= MAXIC || polyMega[i]) return;
  Locked g(icMu);
  auto& p = polys[(int)i];
  for (IC e : {old, v}) {
    auto at = std::find_if(p.begin(), p.end(), [&](const IC& q) { return q.key == e.key; });
    if (at != p.end()) *at = e;
    else p.push_back(e);
  }
  auto cls = [](const IC& e) { return e.key & ~((uint64_t)INST_OUT << 8); };
  size_t classes = 0;  // (no allocation: this runs at each miss of a site that changes class)
  for (size_t a = 0; a < p.size(); a++)
    classes += std::none_of(p.begin(), p.begin() + a, [&](const IC& q) { return cls(q) == cls(p[a]); });
  if (classes > 4 || p.size() > 8) polyMega[i] = 1, polys.erase((int)i);
}
std::vector<IC> polyIC(int i) {
  Locked g(icMu);
  auto it = polys.find(i);
  return it == polys.end() ? std::vector<IC>{} : it->second;
}
// Fields declared a vector (`var pos: vec3f`): their (class, slot), recorded as a read site's cache is filled, which
// the optimizing tier reads (vecSlot) to take such a field's value as a vector (still behind a check of its header)
static std::map<std::pair<uint64_t, u32>, uint8_t> vecSlots;  // (under icMu)
static uint64_t slotClass(uint64_t key) { return key & ~((uint64_t)INST_OUT << 8); }
int vecSlot(uint64_t key, u32 slot) {
  Locked g(icMu);
  auto it = vecSlots.find({slotClass(key), slot});
  return it == vecSlots.end() ? 0 : it->second;
}
static void vecSlotSeen(Inst* in, int64_t s, u32 i) {
  const Class::FieldType* ty = in->cls->typed((int)s);
  if (!ty) return;
  uint64_t t = typeResolve(ty->type);
  if ((t & 15) != TY_BUF || char(t >> 8) != 'f' || !(t >> 16 & 255)) return;
  Locked g(icMu);
  uint64_t h;
  memcpy(&h, in, 8);
  vecSlots.try_emplace({slotClass(h), i}, (uint8_t)(t >> 16 & 255));
}
// Field reads' slow paths that returned a declared default (a field never assigned: its slot ABSENT), by cache: each
// instance header and the default, a number, bool or nil (the optimizing tier reads the slot and takes that when ABSENT)
static std::unordered_map<int, std::vector<std::pair<uint64_t, V>>> defaults;  // (under icMu)
static void noteDefault(IC* ic, uint64_t h, V d) {
  ptrdiff_t i = ic - vm->ics;
  if (i <= 0 || i >= MAXIC || isObj(d) || (__atomic_load_n(&icSaw[i], __ATOMIC_RELAXED) & 16)) return;  // (16: noted)
  __atomic_fetch_or(&icSaw[i], 16, __ATOMIC_RELAXED);
  Locked g(icMu);
  auto& ds = defaults[(int)i];
  for (auto& [k, v] : ds) if (k == h) return;
  if (ds.size() < 4) ds.push_back({h, d});
}
bool fieldDefault(int ic, uint64_t header, V* out) {
  Locked g(icMu);
  auto it = defaults.find(ic);
  if (it != defaults.end())
    for (auto& [k, v] : it->second) if (k == header) return *out = v, true;
  return false;
}
static void polyClear(int first) {  // (under icMu)
  std::erase_if(polys, [&](auto& e) { return e.first >= first; });
  std::erase_if(defaults, [&](auto& e) { return e.first >= first; });
  if (first < MAXIC) memset(polyMega + first, 0, MAXIC - first), memset(icSaw + first, 0, MAXIC - first);
}
void icPreset(int ic, uint64_t val) {
  Locked g(icMu);
  TSAN_UNSEEN_BEGIN();
  for (VM* v : vms) v->ics[ic].val = val;
  TSAN_UNSEEN_END();
}
std::set<std::string> seedNames;
int newIC(bool set) {
  Locked g(icMu);
  if (nics == MAXIC) compileFail("too many inline caches", false);
  if (set) setICs.push_back(nics);
  // Each isolate's slot for the new cache, written from the compiling thread. The isolate's own writes to it (rt_setf)
  // come after: only code compiled from here names the slot, and that code reaches the isolate published under codeMu.
  // TSan doesn't see that ordering, since what carries it is JIT code, which it doesn't instrument, so these writes
  // are hidden from it (and only these).
  TSAN_UNSEEN_BEGIN();
  for (VM* v : vms) v->ics[nics].key = EMPTY, v->ics[nics].val = 0;
  __atomic_store_n(&icSaw[nics], 0, __ATOMIC_RELAXED);
  TSAN_UNSEEN_END();
  return nics++;
}
void discardICs(int first) {
  Locked g(icMu);
  nics = first;
  while (!setICs.empty() && setICs.back() >= first) setICs.pop_back();
  polyClear(first);
}
// Each isolate's copy of a new global starts nil (a new isolate's: vmNew, which sets only the slots in use, as most
// of its 64K are never used). Written from the compiling thread, as newIC's.
static void newGlobalSlot(int slot) {
  Locked g(icMu);
  TSAN_UNSEEN_BEGIN();
  for (VM* v : vms) v->globals[slot] = NIL;
  TSAN_UNSEEN_END();
  nextGlobal = slot + 1;
}
// Before each warm test (testcache.cpp): its lookups must miss once to be traced, as in a process of its own, so the
// caches filled since the last one go (all of them the first time). Only those: clearing all is O(program) a test.
void icLogReset() {
  if (!icLog) return clearICs(), void(icLog = new std::vector<int>);
  for (int i : *icLog) vm->ics[i].key = EMPTY;
  icLog->clear();
}
void clearSetICs() { Locked g(icMu); for (int i : setICs) vm->ics[i].key = EMPTY; }
u32 icEpoch = 1;
void clearICs() {  // a reload: every isolate is stopped
  Locked g(icMu);
  icEpoch++;
  for (VM* v : vms) for (int i = 0; i < nics; i++) v->ics[i].key = EMPTY;
  polyClear(0);
}
void StateIO::section(const char* name) {
  std::string n = name;
  if (!loading) return sections.push_back({n, b.size()}), str(n);
  std::string got;
  str(got);
  if (got != n) fprintf(stderr, "wika: state: expected section %s, got %s\n", name, got.c_str()), exit(1);
}
void stateFail(const std::string& what) { fprintf(stderr, "wika: patch: %s\n", what.c_str()), abort(); }
void symbolsState(StateIO& io) {  // names in id order (a client interns the new ones, which get the same ids)
  io.section("symbols");
  u32 n = (u32)nnames.load();
  io.raw(n);
  for (u32 i = 0; i < n; i++) {
    std::string s = io.loading ? "" : symName((int)i);
    io.str(s);
    if (io.loading && (i < (u32)nnames.load() ? symName((int)i) != s : intern(s) != (int)i)) stateFail("symbol " + std::to_string(i) + " is not " + s);
  }
  if (io.loading && (u32)nnames.load() != n) stateFail("the client has symbols the server lacks, starting at '" + symName((int)n) + "'");
}
extern bool stepsOn;
static void externsState(StateIO& io);
void globalsState(StateIO& io) {  // globals (and the value of each that holds its fn or class), constants, inline caches, ...
  io.section("globals");
  u32 n = (u32)globals.size();
  int next = nextGlobal;
  io.raw(n), io.raw(next);
  if (io.loading) {
    globals.resize(n);
    for (int s = nextGlobal; s < next; s++) newGlobalSlot(s);
  }
  for (u32 i = 0; i < n; i++) {
    Global& g = globals[i];
    io.raw(g.slot), io.raw(g.cell), io.raw(g.kind), io.bits(g.stub), io.raw(g.o), io.raw(g.inited), io.raw(g.type), io.raw(g.typeSite);
    if (io.loading && g.stub) g.stub = (CodeUnit*)codeIn((uintptr_t)g.stub);
    bool bound = g.slot >= 0 && g.o && vm->globals[g.slot] == box(g.o);  // a fn's, extern's or class's (globalObj)
    io.raw(bound);
    if (bound && io.loading) vm->globals[g.slot] = box(g.o);
  }
  io.section("consts");
  io.vals(consts);
  io.section("ics");
  int k = nics;
  u32 epoch = icEpoch;
  std::vector<int> set = setICs;
  io.raw(k), io.raw(epoch), io.pods(set);
  if (io.loading) {
    Locked g(icMu);
    for (VM* v : vms) for (int i = nics; i < k; i++) v->ics[i].key = EMPTY;
    nics = k, setICs = std::move(set);
    polyClear(0);
    if (epoch != icEpoch) {
      icEpoch = epoch;
      for (VM* v : vms) for (int i = 0; i < nics; i++) v->ics[i].key = EMPTY;
    }
  }
  io.section("misc");
  io.raw(classCount), io.str(mainFile), io.raw(stepsOn);
  externsState(io);
}
VM* vmNew() {
#if __wasm__
  VM* v = (VM*)calloc(1, sizeof(VM));
#else  // most of it (globals, caches) is only touched as it is used
  VM* v = (VM*)mmap(nullptr, sizeof(VM), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (v == MAP_FAILED) perror("mmap"), exit(1);
#endif
  Locked g(icMu);
  if (!vms.empty()) memcpy(v->helpers, vms[0]->helpers, sizeof v->helpers);
  for (int i = 0; i < nextGlobal; i++) v->globals[i] = NIL;  // (the rest: newGlobalSlot)
  for (int i = 0; i < nics; i++) v->ics[i].key = EMPTY;
  v->allowed = EFF_BITS, v->hstack = NIL;  // unchecked, no handlers (as effectsInit)
  v->fuel = int64_t(1) << 62;              // no budget (fuel.cpp)
  v->epoch = &pollEpoch;
  vms.push_back(v);
  return v;
}
void vmFree(VM* v) {
  {
    Locked g(icMu);
    std::erase(vms, v);
  }
#if __wasm__
  free(v);
#else
  munmap(v, sizeof(VM));
#endif
}
void eachVM(void (*f)(VM*, void*), void* ctx) { Locked g(icMu); for (VM* v : vms) f(v, ctx); }
static uint64_t header(Obj* o) { uint64_t h; memcpy(&h, o, 8); return h; }

// ---------------- values ----------------
const char* typeName(V v) {
  if (isNum(v)) return "number";
  if (!isObj(v)) return v == NIL ? "nil" : "bool";
  if (obj(v)->kind == K::Buf) return bufName(((Buf*)obj(v))->et);
  if (obj(v)->kind == K::Wide) return ((Wide*)obj(v))->sign() ? "i64" : "u64";
  if (obj(v)->kind == K::Vec) {
    static const char* names[][3] = {{"vec2f", "vec3f", "vec4f"}, {"vec2h", "vec3h", "vec4h"}};
    const Vec* x = as<Vec>(v);
    if (x->n() == F32_LANES) return "f32x8";
    return names[x->half()][x->n() - 2];
  }
  if (obj(v)->kind == K::Mat) { static const char* mn[] = {"mat2x2f", "mat3x3f", "mat4x4f"}; return mn[obj(v)->nslots - 2]; }
  static const char* n[] = {"string", "list", "function", "class", "instance", "map", "function", "fiber", "js value", "channel", "task"};
  return n[(int)obj(v)->kind];
}
static std::string numberText(double d) {
  if (std::isnan(d)) return "(0/0)";
  if (std::isinf(d)) return d < 0 ? "-1e309" : "1e309";
  if (std::fabs(d) <= 9007199254740992.0 && d == std::trunc(d))
    return d == 0 && std::signbit(d) ? "-0" : std::to_string((int64_t)d);

  // Get the shortest round-tripping significand, then choose where to put the decimal point.
  char buf[32];
  auto end = std::to_chars(buf, buf + sizeof buf, d, std::chars_format::scientific).ptr;
  const char* e = std::find(buf, end, 'e');
  int exponent = 0;
  std::from_chars(e + 2, end, exponent);
  if (e[1] == '-') exponent = -exponent;
  if (exponent < -6 || exponent >= 21) return std::string(buf, e + 1 - buf) + std::to_string(exponent);
  std::string out = d < 0 ? "-" : "";
  const char* first = buf + out.size();
  std::string digits(first, first + 1);
  if (first + 1 < e) digits.append(first + 2, e);
  int point = exponent + 1;
  if (point <= 0) return out + "0." + std::string(-point, '0') + digits;
  digits.resize(std::max(digits.size(), (size_t)point), '0');
  if ((size_t)point < digits.size()) digits.insert(point, 1, '.');
  return out + digits;
}

// A finite number as JSON and JavaScript write it: the shortest digits that read back as d (as numberText), with
// 1e+21 for an exponent and 0 for -0.
std::string jsonNumber(double d) {
  if (d == 0) return "0";
  std::string t = numberText(d);
  size_t e = t.find('e');
  if (e != std::string::npos && e + 1 < t.size() && t[e + 1] != '-') t.insert(e + 1, 1, '+');
  return t;
}

static bool bareKey(std::string_view s) {
  auto letter = [](char c) { return ((c | 32) >= 'a' && (c | 32) <= 'z') || c == '_'; };
  if (s.empty() || !letter(s.front())) return false;
  for (char c : s) if (!letter(c) && !(c >= '0' && c <= '9')) return false;
  static constexpr std::string_view keywords[] = {
#define KEYWORD_TEXT(k) #k,
    KEYWORDS(KEYWORD_TEXT)
#undef KEYWORD_TEXT
  };
  return std::find(std::begin(keywords), std::end(keywords), s) == std::end(keywords);
}
static void renderString(std::string& out, std::string_view s) {
  out += '"';
  for (char c : s) {
    switch (c) {
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      case '\0': out += "\\0"; break;
      case '\r': out += "\\r"; break;
      case '"': case '\\': case '{': out += '\\'; [[fallthrough]];
      default:
        if ((unsigned char)c < 0x20 || c == 0x7f) {  // other control characters, as the escape that writes them
          char b[12];
          snprintf(b, sizeof b, "\\u{%x}", (unsigned)(unsigned char)c);
          out += b;
        } else out += c;
    }
  }
  out += '"';
}

static void render(std::string& out, V v, bool quote, std::unordered_set<Obj*>& active) {
  if (isNum(v)) { out += numberText(num(v)); return; }
  if (!isObj(v)) { out += v == NIL ? "nil" : v == TRUE_ ? "true" : "false"; return; }
  Obj* o = obj(v);
  switch (o->kind) {
    case K::Str: {
      auto s = as<Str>(v)->sv();
      if (quote) renderString(out, s);
      else out += s;
      return;
    }
    case K::Fn: out += "<fn " + symName(as<Fn>(v)->name) + ">"; return;
    case K::Clo: out += "<fn " + symName(as<Clo>(v)->fn->name) + ">"; return;
    case K::Class: out += "<class " + symName(as<Class>(v)->name) + ">"; return;
    case K::Fiber: out += "<fiber>"; return;
    case K::Ref: out += "<js value>"; return;
    case K::Wide: out += wideText(as<Wide>(v)); return;
    case K::Chan: out += "<channel>"; return;
    case K::Task: out += "<task>"; return;
    case K::Mat: {
      const Mat* m = as<Mat>(v);
      out += typeName(v), out += '(';
      for (int col = 0; col < m->n(); col++) {
        if (col) out += ", ";
        out += "vec" + std::to_string(m->n()) + "f(";
        for (int row = 0; row < m->n(); row++) {
          if (row) out += ", ";
          char t[32];
          *std::to_chars(t, t + sizeof t - 1, m->column(col)[row]).ptr = 0;
          out += numberText(strtod(t, nullptr));
        }
        out += ')';
      }
      out += ')';
      return;
    }
    case K::Vec: {  // vec3f(1, 0.1, 2): as the call that makes it, each f32 with the fewest digits that give it back
      out += typeName(v), out += '(';
      for (int i = 0; i < as<Vec>(v)->n(); i++) {
        if (i) out += ", ";
        char t[32];
        *std::to_chars(t, t + sizeof t - 1, as<Vec>(v)->c[i]).ptr = 0;
        out += numberText(strtod(t, nullptr));
      }
      out += ')';
      return;
    }
    case K::Buf: {  // f32s[1, 0.1]: an f32 shown with the fewest digits that give it back (a dead handle: [])
      Buf* b = (Buf*)o;
      out += bufName(b->et), out += '[';
      for (size_t i = 0; i < b->n; i++) {
        if (i) out += ", ";
        if (b->et != 'f') { out += numberText(num(bufGet(b, i))); continue; }
        char t[32];
        *std::to_chars(t, t + sizeof t - 1, (float)num(bufGet(b, i))).ptr = 0;
        out += numberText(strtod(t, nullptr));
      }
      out += ']';
      return;
    }
    case K::List: case K::Map: case K::Inst: break;
    default: out += '?'; return;
  }
  char here;  // nested too deep for the C stack (a fiber's is small): cut off; natively, where wika code would stop
  if (active.size() >= 1000 || (!WASM && &here < (char*)vm->limit)) { out += o->kind == K::List ? "[...]" : o->kind == K::Map ? "{...}" : "<...>"; return; }
  if (!active.insert(o).second) { out += "<cycle>"; return; }
  bool first = true;
  auto separator = [&] { if (!std::exchange(first, false)) out += ", "; };
  if (o->kind == K::List) {
    out += '[';
    for (V x : as<List>(v)->v()) {
      separator();
      render(out, x, true, active);
    }
    out += ']';
  } else if (o->kind == K::Map) {
    out += '{';
    for (auto& [k, x] : as<Map>(v)->e) {
      separator();
      bool bare = is(k, K::Str) && bareKey(as<Str>(k)->sv());
      render(out, k, !bare, active);
      out += ": ";
      render(out, x, true, active);
    }
    out += '}';
  } else if (Inst* in = as<Inst>(v); in->cls->sum == 2) {  // an enum's variant: as constructed, Shape.Circle(2)
    out += symName(in->cls->name);
    if (!in->cls->fields.empty()) {
      out += '(';
      for (auto& [f, _] : in->cls->fields) {
        separator();
        render(out, variantField(in, f), true, active);
      }
      out += ')';
    }
  } else {
    out += symName(in->cls->name);
    out += '{';
    // Declared fields first, the base class's before the subclass's (one never assigned shows its default), then
    // the ones made by assignment, in slot order.
    std::vector<Class*> chain;
    for (Class* c = in->cls; c; c = c->super) chain.insert(chain.begin(), c);
    std::vector<int> names;
    for (Class* c : chain)
      for (auto& [f, _] : c->fields) if (std::find(names.begin(), names.end(), f) == names.end()) names.push_back(f);
    const int* slots = in->cls->layout.data.load(std::memory_order_acquire);
    for (u32 i = 0; i < in->nslots; i++)
      if (in->slots[i] != ABSENT && std::find(names.begin(), names.end(), slots[i]) == names.end()) names.push_back(slots[i]);
    for (int f : names) {
      V x = NIL;
      bool method = false;
      if (!fieldOf(v, f, &x, &method) || method) continue;
      separator();
      out += symName(f);
      out += ": ";
      render(out, x, true, active);
    }
    out += '}';
  }
  active.erase(o);
}
std::string toStr(V v, bool quote) {
  std::string out;
  std::unordered_set<Obj*> active;
  render(out, v, quote, active);
  return out;
}
static inline bool equal(V a, V b) {
  if (isNum(a) && isNum(b)) return num(a) == num(b);
  if (a == b) return true;
  K ka = isObj(a) ? obj(a)->kind : K::Free, kb = isObj(b) ? obj(b)->kind : K::Free;
  if (ka == K::Str && kb == K::Str) return as<Str>(a)->sv() == as<Str>(b)->sv();
  if (ka == K::Buf && kb == K::Buf) return bufEqual(as<Buf>(a), as<Buf>(b));
  if (ka == K::Wide) return wideEqual(a, b);  // (by value: a u64 and a number too)
  if (kb == K::Wide) return wideEqual(b, a);
  if (ka == K::Vec && kb == K::Vec) {  // by value: the same size, each component == (a NaN equals nothing)
    if (as<Vec>(a)->n() != as<Vec>(b)->n()) return false;
    for (int i = 0; i < as<Vec>(a)->n(); i++) if (as<Vec>(a)->c[i] != as<Vec>(b)->c[i]) return false;
    return true;
  }
  if (ka == K::Mat && kb == K::Mat) {
    const Mat *x = as<Mat>(a), *y = as<Mat>(b);
    return x->n() == y->n() && std::equal(x->c, x->c + x->n() * x->n(), y->c);
  }
  return false;
}
static u32 componentHash(const float* components, int n) {  // -0 and 0 hash alike
  u32 h = (u32)n;
  for (int i = 0; i < n; i++) h = h * 0x9E3779B1u ^ std::bit_cast<u32>(components[i] == 0 ? 0.0f : components[i]);
  return h;
}
V variantField(Inst* in, int s) {
  int i = in->cls->layout.find(s);
  V v = i >= 0 && i < in->nslots ? in->slots[i] : ABSENT;
  return v == ABSENT ? NIL : v;
}
// ==: equal, and two values of one enum variant when their fields are (an enum's values are data, compared by value)
static bool sameValue(V a, V b, int depth = 0) {
  if (equal(a, b)) return true;
  if (!is(a, K::Inst) || !is(b, K::Inst) || depth > 200) return false;
  Inst *x = as<Inst>(a), *y = as<Inst>(b);
  if (x->cls != y->cls || x->cls->sum != 2) return false;
  for (auto& [f, d] : x->cls->fields) if (!sameValue(variantField(x, f), variantField(y, f), depth + 1)) return false;
  return true;
}
static std::string_view text(V v, std::string& tmp) { return is(v, K::Str) ? as<Str>(v)->sv() : std::string_view(tmp = toStr(v)); }
static u32* mapSlot(Map* m, V k) {  // k's index slot, else the slot to insert it at
  static u32 none = 0;  // for an empty index; never written, as mapSet grows the index first
  if (m->idx.empty()) return &none;
  bool small = isNum(k) && std::fabs(num(k)) < 1e9 && num(k) == (int)num(k);  // includes -0.0, the same key as 0
  u32 h = is(k, K::Str) ? as<Str>(k)->hash : is(k, K::Wide) ? wideHash(as<Wide>(k))
           : is(k, K::Vec) ? componentHash(as<Vec>(k)->c, as<Vec>(k)->n())
           : is(k, K::Mat) ? componentHash(as<Mat>(k)->c, as<Mat>(k)->n() * as<Mat>(k)->n())
           : is(k, K::Buf) ? as<Buf>(k)->hash
           : small ? (u32)(int)num(k) : (u32)((k * 0x9E3779B97F4A7C15ull) >> 32);
  u32* tomb = nullptr;
  for (size_t mask = m->idx.size() - 1;; h++) {
    u32* s = &m->idx[h & mask];
    if (!*s) return tomb ? tomb : s;
    if (*s == ~0u) tomb = tomb ? tomb : s;
    else if (equal(m->e[*s - 1].first, k)) return s;
  }
}
static long mapFind(Map* m, V k) { u32 s = *mapSlot(m, k); return s && s != ~0u ? (long)s - 1 : -1; }

TLS void (*rtErrorTrap)(const char* code, const char* msg);
[[noreturn]] void rtError(void* ra, const char* fmt, ...) {
  const char* code = takeCode(fmt);
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  if (rtErrorTrap) rtErrorTrap(code, msg);
  V v = box(newStr(msg));
  if (code) noteRaised(v, msg, code);
  throwValue(v, ra);
}
static void rt_throw(V v) { throwValue(v, RA()); }

// ---------------- helpers called from JIT code (see Helper enum) ----------------
static V rt_format(V v, V packed, V prefix) {
  FormatSpec f = std::bit_cast<FormatSpec>(packed);
  bool wide = is(v, K::Wide), numeric = isNum(v) || wide, precise = f.precision != FormatSpec::noPrecision;
  bool base = f.type && strchr("xXbo", f.type);
  if (!numeric && (f.type || f.flags))
    ERR("@argument this format needs a number, got %s", typeName(v));
  if (!numeric && precise && !is(v, K::Str))
    ERR("@argument format precision needs a number or string, got %s", typeName(v));
  double d = isNum(v) ? num(v) : wide ? wideNum(as<Wide>(v)) : 0;
  if (base && !wide && (!std::isfinite(d) || std::trunc(d) != d))
    ERR("@argument format '%c' needs a finite whole number", f.type);

  std::string s;
  if (base && wide) {  // a u64's or i64's digits, exactly
    int radix = f.type == 'b' ? 2 : f.type == 'o' ? 8 : 16;
    const char* digits = f.type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    uint64_t n = as<Wide>(v)->v;
    bool neg = as<Wide>(v)->sign() && (int64_t)n < 0;
    if (neg) n = 0 - n;
    do s += digits[n % radix], n /= radix; while (n);
    if (neg) s += '-';
    std::reverse(s.begin(), s.end());
  } else if (base) {
    int radix = f.type == 'b' ? 2 : f.type == 'o' ? 8 : 16;
    const char* digits = f.type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    double n = std::fabs(d);
    // The radices are powers of two, so every digit of even a large whole double is exact.
    do {
      s += digits[(int)std::fmod(n, radix)];
      n = std::trunc(n / radix);
    } while (n != 0);
    if (std::signbit(d)) s += '-';
    std::reverse(s.begin(), s.end());
  } else if (numeric && (precise || f.type || (!wide && (f.flags & FormatSpec::Group) && std::isfinite(d) && std::trunc(d) == d))) {
    // At most 309 digits before the decimal point for a finite double.
    char buf[FormatSpec::maxPrecision + 312];
    int precision = precise ? f.precision : f.type ? 6 : 0;
    snprintf(buf, sizeof buf, f.type == 'e' ? "%.*e" : "%.*f", precision, d);
    s = buf;
  } else {
    s = toStr(v);
    if (precise && s.size() > f.precision) s.resize(f.precision);
  }
  if (f.flags & FormatSpec::Group) {
    size_t first = !s.empty() && s[0] == '-';
    size_t last = first;
    while (last < s.size() && s[last] >= '0' && s[last] <= '9') last++;
    while (last - first > 3) { last -= 3; s.insert(last, 1, ','); }
  }
  if ((f.flags & FormatSpec::Sign) && s[0] != '-') s.insert(0, 1, '+');
  if (s.size() < f.width) {
    size_t padding = f.width - s.size();
    char align = f.align ? f.align : numeric ? '>' : '<';
    if (f.flags & FormatSpec::Zero) s.insert(s[0] == '+' || s[0] == '-', padding, '0');
    else {
      size_t left = align == '>' ? padding : align == '^' ? padding / 2 : 0;
      s.insert(0, left, f.fill);
      s.append(padding - left, f.fill);
    }
  }
  if (prefix != NIL) return box(newStr(as<Str>(prefix)->sv(), s));
  return box(newStr(s));
}

static bool isF32s(V v);
static V elementwise(V a, V b, int op);
static int matSize(V v);
static V matMul(V a, V b, int ma, int mb);
static V matWith(V a, V i, int op, V v);
static V vecField(V o, uint64_t s);
static V bufferVectorField(V o, uint64_t s);
static double toInt32(double x, bool sign, bool wrap) {  // (u32() and i32())
  if (wrap && x == std::trunc(x) && std::fabs(x) < 18446744073709551616.0) {
    double r = std::fmod(x, 4294967296.0);
    if (r < 0) r += 4294967296.0;
    return sign && r >= 2147483648.0 ? r - 4294967296.0 : r;
  }
  return numeric::truncate32(x, sign);
}
static V rt_binop(V a, V b, uint64_t op);
// An f32's + - * / % (op | O_F32): each side a number, rounded to an f32 (a literal's, an untyped one's), and each step
// rounded as the GPU's f32 arithmetic is (% floored: a - b * floor(a / b), as gpu fns compute it).
static V floatBinop(V a, V b, int o, bool half = false) {
  static const char* ops[] = {"+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">="};
  auto side = [&](V v, const char* which) -> float {
    if (!isNum(v)) ERR("@type the %s side of %s must be an %s (it meets one), got %s", which, ops[o], half ? "f16" : "f32", typeName(v));
    return (float)(half ? roundF16(num(v)) : num(v));
  };
  float x = side(a, "left"), y = side(b, "right"), r;
  switch (o) {
    case O_ADD: r = x + y; break;
    case O_SUB: r = x - y; break;
    case O_MUL: r = x * y; break;
    case O_DIV: r = x / y; break;
    case O_EQ: return boxb(x == y);
    case O_NE: return boxb(x != y);
    case O_LT: return boxb(x < y);
    case O_LE: return boxb(x <= y);
    case O_GT: return boxb(x > y);
    case O_GE: return boxb(x >= y);
    default: { float q = std::floor(x / y), m = y * q; r = x - m; }
  }
  return box(half ? roundF16(r) : (double)r);
}
static V typedBinop(V a, V b, uint64_t op) {
  static const char* ops[] = {"+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">=", "&", "|", "^", "<<", ">>"};
  int o = int(op & 31);
  if (o == O_ADD && (is(a, K::Str) || is(b, K::Str))) return rt_binop(a, b, O_ADD);
  if (op & O_F16) {
    if (is(a, K::Vec) || is(b, K::Vec) || ((o == O_EQ || o == O_NE) && (!isNum(a) || !isNum(b)))) return rt_binop(a, b, o);
    return floatBinop(a, b, o, true);
  }
  if ((op & O_F32) == O_F32) {
    if ((o == O_EQ || o == O_NE) && (!isNum(a) || !isNum(b))) return rt_binop(a, b, o);
    return floatBinop(a, b, o);
  }
  bool sign = op & O_I32;
  const char* ty = sign ? "i32" : "u32";
  auto side = [&](V v, const char* which) -> int64_t {
    bool shiftCount = which[0] == 'r' && (o == O_SHL || o == O_SHR);
    double x = isNum(v) ? num(v) : 0.5;
    bool ok = isNum(v) && x == std::trunc(x) && (shiftCount ? x >= -2147483648.0 && x < 4294967296.0
                                                 : sign ? x >= -2147483648.0 && x < 2147483648.0 : x >= 0 && x < 4294967296.0);
    if (!ok) ERR("@type the %s side of %s must be %s (it meets one), got %s", which, ops[o], shiftCount ? "a whole number" : ty,
                 isNum(v) ? ("the number " + toStr(v, true)).c_str() : typeName(v));
    return (int64_t)x;
  };
  int64_t x = side(a, "left"), y = side(b, "right");
  uint32_t ux = (uint32_t)x, uy = (uint32_t)y, r;
  switch (o) {
    case O_ADD: r = ux + uy; break;
    case O_SUB: r = ux - uy; break;
    case O_MUL: r = ux * uy; break;
    case O_DIV:
      if (y == 0) r = ux;
      else if (sign) r = (x == INT32_MIN && y == -1) ? ux : (uint32_t)(int32_t)(x / y);
      else r = ux / uy;
      break;
    case O_MOD:
      if (y == 0) r = 0;
      else if (sign) { int64_t m = x % y; if (m != 0 && (m < 0) != (y < 0)) m += y; r = (uint32_t)m; }
      else r = ux % uy;
      break;
    case O_BAND: r = ux & uy; break;
    case O_BOR: r = ux | uy; break;
    case O_BXOR: r = ux ^ uy; break;
    case O_SHL: r = ux << (uy & 31); break;
    case O_SHR: r = sign ? (uint32_t)((int32_t)ux >> (uy & 31)) : ux >> (uy & 31); break;
    default: ERR("@operand %s on %ss", ops[o], ty);
  }
  return box(sign ? (double)(int32_t)r : (double)r);
}
// An operator on u32s or i32s (op | O_U32 or O_I32: the compiler knew one side's type): each side must be one (an
// untyped one is checked here), and the result wraps. / truncates (x / 0 is x), % is floored (x % 0 is 0), a shift's
// count is taken mod 32, >> of an i32 keeps the sign. A string under + still concatenates.
static V typedBinop(V a, V b, uint64_t op);
// What a value is, as arithmetic feedback keeps it (a nibble): 1 a number, 2..4 an f32s of that many (a vector), 15
// anything else
uint8_t valueShape(V v) {
  if (isNum(v)) return 1;
  if (!is(v, K::Buf)) return 15;
  Buf* b = as<Buf>(v);
  return b->et == 'f' && !b->gone && b->n >= 2 && b->n <= 4 ? (uint8_t)b->n : 15;
}
// Operand `which`'s nibble in s: v's shape, or 15 once it has been two (racy between isolates: feedback only)
void noteShape(uint8_t* s, int which, V v) {
  uint8_t sh = __atomic_load_n(s, __ATOMIC_RELAXED);
  int was = sh >> (4 * which) & 15, now = valueShape(v);
  if (was != now) __atomic_store_n(s, uint8_t((sh & ~(15 << (4 * which))) | (was ? 15 : now) << (4 * which)), __ATOMIC_RELAXED);
}
static V rt_binop(V a, V b, uint64_t op) {
  if (u32 ic = u32(op >> O_SITE_SHIFT); ic && ic < MAXIC) noteShape(&icSaw[ic], 0, a), noteShape(&icSaw[ic], 1, b);
  op &= (1u << O_SITE_SHIFT) - 1;
  static const char* ops[] = {"+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">=", "&", "|", "^", "<<", ">>"};
  if (op & O_W64) {  // (a string under + still concatenates)
    if ((op & 31) == O_ADD && (is(a, K::Str) || is(b, K::Str))) return rt_binop(a, b, O_ADD);
    return wideBinop(a, b, int(op & 31), true);
  }
  if (op >= O_U32) return typedBinop(a, b, op);
  if (op >= O_BAND) {  // integer operators: on whole numbers (exact up to 2^53) that are int64s, computed in 64 bits
    auto whole = [](V v) { return isNum(v) && num(v) >= -9223372036854775808.0 && num(v) < 9223372036854775808.0 && num(v) == std::trunc(num(v)); };
    if ((!whole(a) || !whole(b)) && (is(a, K::Wide) || is(b, K::Wide))) return wideBinop(a, b, (int)op, false);
    if (!whole(a) || !whole(b)) ERR("@operand '%s' needs whole numbers, got %s and %s", ops[op], toStr(a, true).c_str(), toStr(b, true).c_str());
    int64_t x = (int64_t)num(a), y = (int64_t)num(b);
    bool in = y >= 0 && y < 64;
    return box((double)(op == O_BAND ? x & y : op == O_BOR ? x | y : op == O_BXOR ? x ^ y
                       : op == O_SHL ? (in ? int64_t(uint64_t(x) << y) : 0) : x >> (in ? y : 63)));
  }
  if (isNum(a) && isNum(b)) {  // (mostly inline; a NaN may come here: wasm's op= takes a number to be equal to itself)
    double x = num(a), y = num(b);
    switch (op) {
      case O_ADD: return box(x + y);
      case O_SUB: return box(x - y);
      case O_MUL: return box(x * y);
      case O_DIV: return box(x / y);
      case O_MOD: return box(x - y * std::floor(x / y));
      case O_LT: return boxb(x < y);
      case O_LE: return boxb(x <= y);
      case O_GT: return boxb(x > y);
      case O_GE: return boxb(x >= y);
      default: break;
    }
  }
  if (op == O_EQ || op == O_NE) return boxb(sameValue(a, b) == (op == O_EQ));
  if ((is(a, K::Wide) || is(b, K::Wide)) && !(op == O_ADD && (is(a, K::Str) || is(b, K::Str)))) return wideBinop(a, b, (int)op, false);
  if (op == O_ADD && (is(a, K::Str) || is(b, K::Str))) {
    std::string x, y;
    volatile V keep[] = {a, b};  // on the stack, so the GC sees the operands while newStr allocates
    return (void)keep, box(newStr(text(a, x), text(b, y)));
  }
  if (op == O_ADD && is(a, K::List) && is(b, K::List)) {
    List* l = make<List>();
    l->v() = as<List>(a)->v();
    l->v().insert(l->v().end(), as<List>(b)->v().begin(), as<List>(b)->v().end());
    return box(l);
  }
  if (op >= O_LT && op <= O_GE && is(a, K::Str) && is(b, K::Str)) {
    int c = as<Str>(a)->sv().compare(as<Str>(b)->sv());
    return boxb(op == O_LT ? c < 0 : op == O_LE ? c <= 0 : op == O_GT ? c > 0 : c >= 0);
  }
  if (op == O_MUL && (is(a, K::Mat) || is(b, K::Mat) || is(a, K::List) || is(b, K::List)))
    if (int ma = matSize(a), mb = matSize(b); ma || mb) return matMul(a, b, ma, mb);
  if (op <= O_MOD && (is(a, K::Vec) || is(b, K::Vec) || isF32s(a) || isF32s(b))) return elementwise(a, b, (int)op);
  ERR("@operand bad operands for '%s': %s and %s", ops[op], typeName(a), typeName(b));
}
// Fields: slow paths of the inline caches emitted by the compiler; they also fill the cache.
// Strings the runtime makes for m.name keys (m["name"]) and single characters are made once and kept in consts.
// Per isolate, since they are in its heap: isolateMark keeps them.
static TLS std::vector<V> keyStrs;
static TLS V charStrs[256];
ISO_LOCAL(keyStrs);
ISO_LOCAL(charStrs);
static V cached(V& slot, std::string_view s) { return slot ? slot : (slot = box(newStr(s))); }
static V mapKey(uint64_t s) { return cached(growAt(keyStrs, s), symName(s)); }
// What a shape type checks: o's field or key named s, if it has one (a map's key; an instance's field, or its method).
V* mapField(Map* m, int s) {  // its value under the key named s, if it has one
  long i = mapFind(m, mapKey((uint64_t)s));
  return i >= 0 ? &m->e[i].second : nullptr;
}
bool fieldOf(V o, int s, V* out, bool* method) {
  if (is(o, K::Map)) {
    long i = mapFind(as<Map>(o), mapKey((uint64_t)s));
    return i >= 0 ? (*out = as<Map>(o)->e[i].second, true) : false;
  }
  if (!is(o, K::Inst)) return false;
  Inst* in = as<Inst>(o);
  if (u32 i = (u32)in->cls->layout.find(s); i < in->nslots && in->slots[i] != ABSENT) return *out = in->slots[i], true;
  if (const V* d = in->cls->declared(s)) return *out = *d, true;
  if (in->cls->find(s)) return *out = NIL, *method = true, true;  // a method: a shape's fn field accepts it
  return false;
}
void isolateMark(void (*mark)(V)) {
  for (V v : keyStrs) if (v) mark(v);
  for (V v : charStrs) if (v) mark(v);
}
static V rt_geti(V a, V i);
static V rt_seti(V a, V i, V v);
static V vecSetField(V o, uint64_t s, V v);
void* boundCode;
// o.m as a value: a closure over [o, m] whose function takes what m does (less self) and runs boundCode, which calls
// m's code with o as self. A new one each time (m's parameters may change on a reload).
static V boundMethod(V o, Fn* m) {
  Fn* b = make<Fn>();
  volatile V keep = box(b);
  (void)keep;
  b->code = boundCode, setShape(b, shapeOf(m)), b->name = m->name;
  Clo* c = make<Clo>(2 * 8);
  c->fn = b, c->n = 2, c->env()[0] = o, c->env()[1] = box(m);
  return box(c);
}
enum { SAW_INST = 1, SAW_MAP = 2, SAW_VEC = 4, SAW_OTHER = 8 };
uint8_t arithShapes(int ic) { return ic > 0 && ic < MAXIC ? __atomic_load_n(&icSaw[ic], __ATOMIC_RELAXED) : 0; }
uint8_t fieldSaw(int ic) { return ic > 0 && ic < MAXIC ? __atomic_load_n(&icSaw[ic], __ATOMIC_RELAXED) & 15 : 0; }
static void noteSaw(IC* ic, V o) {
  ptrdiff_t i = ic - vm->ics;
  if (i <= 0 || i >= MAXIC) return;
  uint8_t b = is(o, K::Inst) ? SAW_INST : is(o, K::Map) ? SAW_MAP : is(o, K::Buf) && valueShape(o) - 2u < 3 ? SAW_VEC : SAW_OTHER;
  if (!(icSaw[i] & b)) __atomic_fetch_or(&icSaw[i], b, __ATOMIC_RELAXED);
}
static V rt_getf(V o, uint64_t s, IC* ic) {
  if (ic) noteSaw(ic, o);
  if (is(o, K::Map)) return rt_geti(o, mapKey(s));
  if (is(o, K::Inst)) {
    Inst* in = as<Inst>(o);
    if (u32 i = (u32)in->cls->layout.find((int)s); i < in->nslots && in->slots[i] != ABSENT) {
      V result = in->slots[i];
      if (ic) {
        uint64_t size = is(result, K::Vec) && !as<Vec>(result)->half() && as<Vec>(result)->n() <= 4 ? as<Vec>(result)->n() : 0;
        icFill(ic, {header(in), i | (size << 32)});
        vecSlotSeen(in, (int64_t)s, i);
      }
      return result;
    }
    if (const V* d = in->cls->declared((int)s)) {  // never assigned (or declared since it was made): the default
      if (ic) noteDefault(ic, header(in), *d);
      return *d;
    }
    if (Fn* m = in->cls->find((int)s); m && (int)s != invariantSym()) return boundMethod(o, m);  // a method, as a value
    if (in->cls->closed()) ERR("@no-field %s has no field '%s'", symName(in->cls->name).c_str(), symName(s).c_str());
  }
  if (is(o, K::Vec)) return vecField(o, s);
  if (isF32s(o)) return bufferVectorField(o, s);
  if (isObj(o) && !is(o, K::Inst))
    if (Fn* m = builtin(obj(o)->kind, s)) return boundMethod(o, m);  // xs.push as a value
  std::string hint = is(o, K::List) || is(o, K::Str) ? memberHint(obj(o)->kind, symName(s), false, is(o, K::List) ? "l" : "s") : "";
  ERR("@no-field %s has no field '%s'%s", typeName(o), symName(s).c_str(), hint.c_str());
}
// What JIT constructors read from a class: a new instance has room for every field the class has had so far.
// Hold layoutMu. Isolates construct while it changes: the cell size is written (one word) before the header that
// says how many slots, and constructors read the header first (ldar), so a cell always has room for its slots.
static u32 instCap(Class* c) { return (u32)std::min<size_t>(std::max<size_t>(c->layout.size(), c->minSlots), 0xffff); }
void reshape(Class* c) {
  u32 cap = instCap(c);
  int k = sizeClass(sizeof(Inst) + cap * 8);
  uint64_t run = u32((char*)&vm->runs[k] - (char*)vm) | (uint64_t)(k < NCLS ? sizeClasses[k] : 16) << 32;  // too big: runs[NCLS] is empty, so 16 never fits
  __atomic_store_n((uint64_t*)&c->irun, run, __ATOMIC_RELAXED);
  __atomic_store_n(&c->ihdr, (uint64_t)K::Inst | (uint64_t)cap << 16 | (uint64_t)c->id << 32, __ATOMIC_RELEASE);
}
static V rt_setf(V o, uint64_t s, V v, IC* ic) {
  bool outside = s & SETF_OUTSIDE;
  s &= ~SETF_OUTSIDE;
  if (ic) noteSaw(ic, o);
  if (is(o, K::Map)) return rt_seti(o, mapKey(s), v);
  if (is(o, K::Vec))  // (a variable's: the compiler makes v.x = e v = a new vector, where it knows v is one)
    ERR("@type a vector is a value, and doesn't change: v.%s = e on a variable declared one (var v: %s) makes it a new one; else write the whole vector (%s(...))",
        symName(s).c_str(), typeName(o), typeName(o));
  if (isF32s(o)) return vecSetField(o, s, v);
  if (!is(o, K::Inst)) ERR("@no-field cannot set field '%s' on %s", symName(s).c_str(), typeName(o));
  Inst* in = as<Inst>(o);
  touch(in);  // in a transaction: saved before its first change (the cache isn't filled, so every store comes here)
  if (in->cls->closed() && !in->cls->declared((int)s))
    ERR("@no-field %s has no field '%s' (its fields are declared: add 'var %s' to the class)", symName(in->cls->name).c_str(), symName(s).c_str(), symName(s).c_str());
  int f = in->cls->layout.find((int)s);
  if (f < 0) {
    Locked g(layoutMu);
    f = (int)in->cls->layout.add((int)s), reshape(in->cls);
  }
  u32 i = (u32)f;
  if (i >= in->nslots) {  // a field this instance had no room for: move the slots out of line
    u32 n = (u32)std::max<size_t>(in->cls->layout.size(), in->cls->minSlots);
    if (n > 0xffff) ERR("@limit too many fields");
    V* s = (V*)malloc(n * 8);
    std::copy(in->slots, in->slots + in->nslots, s), std::fill(s + in->nslots, s + n, ABSENT);
    if (in->slots != in->inl()) free(in->slots);
    else gcOwn(in);  // the GC frees the slots when the instance dies
    in->slots = s, in->nslots = (uint16_t)n, in->typed |= INST_OUT;
  }
  const Class::FieldType* ty = in->cls->typed((int)s);
  if (ty && !typeAccepts(ty->type, v, ty->site)) typeFail(ty->site, v, RA(), ty->type);
  if (ty) v = typeConvert(ty->type, v);  // an f32 field's value rounded, a u64's made one (their stores all come here)
  // A store from outside an instance whose class has invariants: the site checks them next (bit 33 of the cached slot
  // tells its fast path to ask the same, through vm->invObj).
  bool inv = outside && in->cls->find(invariantSym());
  if (inv) vm->invObj = o;
  // A number field's store sites check inline (bit 32 of the slot: a number; bit 34: whole, 0..2^32, or with bit 35
  // -2^31..2^31: a u32's or i32's; bit 36: an f32's, the number rounded to the nearest f32); other typed fields'
  // stores come here.
  char whole = ty ? wholeType(ty->type) : 0;
  if (whole != 'w' && whole != 'j') whole = 0;
  // A vector's (bits 32 and 37, its size in 38..40): tier 1's stores, taking it for a number's, miss and come here;
  // the optimizing tier's check the value is a vector of that size.
  bool f32 = ty && f32Type(ty->type);
  uint64_t vt = ty ? typeResolve(ty->type) : 0;
  uint64_t vn = (vt & 15) == TY_BUF && char(vt >> 8) == 'f' && !(vt & TY_OPT) ? vt >> 16 & 255 : 0;
  if (ic && !vm->txn && (!ty || ty->type == TY_NUM || whole || f32 || vn))
    icFill(ic, {header(in), i | (ty ? 1ull << 32 : 0) | (inv ? 1ull << 33 : 0) | (whole ? 1ull << 34 : 0) | (whole == 'j' ? 1ull << 35 : 0) |
                               (f32 ? 1ull << 36 : 0) | (vn ? 1ull << 37 | vn << 38 : 0)});
  return in->slots[i] = v;
}
#define INDEX(i, n) (isNum(i) && num(i) >= 0 && num(i) < (n) ? (size_t)num(i) : \
  (ERR("@index index %s out of range (len %zu)%s", toStr(i).c_str(), (size_t)(n), \
       isNum(i) && num(i) < 0 ? "; use l[l.len() - 1] for the last element" : ""), 0))
#define NUMARG(v, f) (isNum(v) ? num(v) : (ERR("@argument " f "() expects a number"), 0.0))
static V char1(V s, size_t i) { return cached(charStrs[(uint8_t)as<Str>(s)->s()[i]], {as<Str>(s)->s() + i, 1}); }
void mapSet(Map* m, V k, V v) {
  if ((m->used + 1) * 4 > m->idx.size() * 3) {  // grow (and drop deleted slots): rebuild the index
    m->idx.assign(std::bit_ceil(m->e.size() * 2 + 8), 0), m->used = (u32)m->e.size();
    for (u32 i = 0; i < m->e.size(); i++) *mapSlot(m, m->e[i].first) = i + 1;
  }
  u32* s = mapSlot(m, k);
  if (*s && *s != ~0u) return void(m->e[*s - 1].second = v);
  m->used += !*s, *s = (u32)m->e.size() + 1, m->e.push_back({k, v});
}
void mapPut(Map* m, std::string_view k, V v) {
  volatile V keep[] = {box(m), v};  // on the stack while the key allocates
  (void)keep, mapSet(m, box(newStr(k)), v);
}
static V rt_geti(V a, V i) {
  if (is(a, K::Buf)) return bufIndex(a, i);
  if (is(a, K::Vec)) return box((double)as<Vec>(a)->c[INDEX(i, (size_t)as<Vec>(a)->n())]);
  if (is(a, K::Mat)) {
    const Mat* m = as<Mat>(a);
    return newVec(m->column(INDEX(i, (size_t)m->n())), m->n());
  }
  if (is(a, K::Map)) {
    long e = mapFind(as<Map>(a), i);
    return e < 0 ? NIL : as<Map>(a)->e[e].second;
  }
  if (!is(a, K::List) && !is(a, K::Str)) ERR("@index cannot index %s", typeName(a));
  if (is(a, K::List)) {
    List* l = as<List>(a);
    if (l->compact()) return l->bits[INDEX(i, l->bits.size())] ? TRUE_ : FALSE_;
    return l->vals[INDEX(i, l->vals.size())];
  }
  return char1(a, INDEX(i, as<Str>(a)->len));
}
static V rt_seti(V a, V i, V v) {
  if (is(a, K::Buf)) return touch(obj(a)), bufStore(a, i, v);
  if (is(a, K::Vec))
    ERR("@type a vector is a value, and doesn't change: v[i] = e on a variable declared one (var v: %s) makes it a new one; else write the whole vector", typeName(a));
  if (is(a, K::Mat))
    ERR("@type a matrix is a value, and doesn't change: m[i] = e on a variable declared one (var m: %s) makes it a new one; else write the whole matrix", typeName(a));
  if (is(a, K::Map)) {
    if (obj(a)->typed & FRESH) obj(a)->typed &= ~FRESH;
    if (obj(a)->typed & 1) v = typeWrite(obj(a), i, v, RA());
    return touch(obj(a)), mapSet(as<Map>(a), i, v), v;
  }
  if (!is(a, K::List)) ERR("@index cannot assign into %s", typeName(a));
  if (List* c = as<List>(a); c->compact() && (v == TRUE_ || v == FALSE_)) {
    size_t at = INDEX(i, c->bits.size());
    touch(obj(a));  // (in a transaction, which saves it as values)
    if (c->compact()) return c->bits[at] = v == TRUE_, v;
  }
  auto& l = as<List>(a)->v();
  size_t at = INDEX(i, l.size());
  if (obj(a)->typed & FRESH) obj(a)->typed &= ~FRESH;
  if (obj(a)->typed & 1) v = typeWrite(obj(a), NIL, v, RA());
  return touch(obj(a)), l[at] = v;
}
static V rt_iter(V c, uint64_t i) {
  if (is(c, K::List)) {
    List* l = as<List>(c);
    if (l->compact()) return i < l->bits.size() ? (l->bits[i] ? TRUE_ : FALSE_) : END;
    return i < l->vals.size() ? l->vals[i] : END;
  }
  if (is(c, K::Buf)) return i < bufLive(c)->n ? bufGet(as<Buf>(c), i) : END;
  if (is(c, K::Vec)) return i < (uint64_t)as<Vec>(c)->n() ? box((double)as<Vec>(c)->c[i]) : END;
  if (is(c, K::Mat)) {
    const Mat* m = as<Mat>(c);
    return i < (uint64_t)m->n() ? newVec(m->column((int)i), m->n()) : END;
  }
  if (is(c, K::Map)) return i < as<Map>(c)->e.size() ? as<Map>(c)->e[i].first : END;
  if (is(c, K::Chan)) return chanNext(c, RA());  // each value received, until it is closed and drained
  if (is(c, K::Fiber)) {  // each yielded value; the fiber's return value ends the loop
    V r = as<Fiber>(c)->state == FIB_DONE ? END : fiberResume(c, NIL);
    return as<Fiber>(c)->state == FIB_DONE ? END : r;
  }
  if (!is(c, K::Str)) ERR("@not-iterable cannot iterate over %s", typeName(c));
  return i < as<Str>(c)->len ? char1(c, i) : END;
}
// A list or map literal of n values (pairs); n | LIT_FRESH: one made where it meets a type (FRESH)
static V rt_list(V* w, uint64_t n) {
  List* l = make<List>();
  if (n & LIT_FRESH) l->typed |= FRESH, n &= ~LIT_FRESH;
  l->v().assign(w, w + n);
  return box(l);
}
static V rt_map(V* w, uint64_t n) {
  Map* m = make<Map>();
  if (n & LIT_FRESH) m->typed |= FRESH, n &= ~LIT_FRESH;
  for (uint64_t i = 0; i < n; i++) mapSet(m, w[2 * i], w[2 * i + 1]);
  return box(m);
}
static V rt_closure(V fn, uint64_t n, V* w) {
  Clo* c = make<Clo>(n * 8);
  c->fn = as<Fn>(fn), c->n = (u32)n;
  memcpy(c->env(), w, n * 8);
  return box(c);
}
static void* identCode;  // constructor of a class without init: returns self
// Resolve a call. w[0] is the callee or receiver, w[1..n] the args; on return the JIT loads x0..x7 from w (x8 = w).
// ic: a method call's cache (key: receiver header), or a constructor site's (key: the class value).
int invariantSym() { static int s = intern("inv@"); return s; }
bool builtinMethod(K k, int sym) { return builtin(k, (uint64_t)sym) != nullptr; }
std::string builtinMethods(K k) {  // "push, pop, len, ..." in sym order
  std::string out;
  for (size_t s = 0; s < builtins[(int)k].size(); s++)
    if (builtins[(int)k][s]) out += (out.empty() ? "" : ", ") + symName((int)s);
  return out;
}
// What to use instead of x.name on a list or str that has no such member, written for x (empty: no hint). Shared by the
// runtime error and the compile-time one, so both say the same thing.
std::string memberHint(K k, const std::string& name, bool call, const std::string& x) {
  static const char* const lists[] = {"all", "any", "contains", "count", "filter", "find", "flatten",
    "indexOf", "map", "max", "min", "range", "reduce", "reverse", "sort", "sortable", "sortBy", "sum", "unique"};
  static const char* const strings[] = {"count", "endsWith", "lines", "lower", "padEnd", "padStart",
    "repeat", "replace", "reverse", "startsWith", "upper", "words"};
  static const char* const alone[] = {"sort", "reverse", "unique", "flatten", "sum", "min", "max", "lines", "lower", "upper", "words"};
  auto in = [&](auto& names) { return std::find(std::begin(names), std::end(names), name) != std::end(names); };
  std::string rest = in(alone) ? ")" : ", ...)";
  if (name == "length" || name == "size" || (name == "len" && !call)) return "; use " + x + ".len() or len(" + x + ")";
  if (k == K::List) {
    if (name == "has" || name == "includes") return "; import \"std/lists\" and use lists.contains(" + x + ", v)";
    if (name == "append" || name == "add") return "; use " + x + ".push(v)";
    if (call && in(lists)) return "; import \"std/lists\" and use lists." + name + "(" + x + rest;
  } else if (k == K::Str) {
    if (name == "includes" || name == "contains") return "; use " + x + ".has(part)";
    if (name == "indexOf") return "; use " + x + ".find(part)";
    if (name == "substring" || name == "substr") return "; use " + x + ".slice(a, b)";
    if (name == "strip") return "; use " + x + ".trim()";
    if (name == "toUpperCase" || name == "toLowerCase")
      return std::string("; import \"std/strings\" and use strings.") + (name == "toUpperCase" ? "upper" : "lower") + "(" + x + ")";
    if (call && in(strings)) return "; import \"std/strings\" and use strings." + name + "(" + x + rest;
  }
  return "";
}
// A call whose arguments f doesn't take as they are: it leaves some of f's optional parameters out, or f collects
// the rest in a list (...xs). The window holds `have` values (with the receiver or closure); f takes f->arity (its
// last the list, if it has one). Natively they go to vm->padBuf, and the code returned (a padStub) loads them, then
// jumps to f's code (vm->padTo). In wasm the callee's parameters are its caller's window (the callers of rt_prep pass
// the first four from there too): they are written in place.
[[noreturn]] static void arityError(Fn* f, int n, int self) {
  int most = f->arity - self - f->rest, least = most - f->opt;
  if (f->rest) ERR("@arity %s expects at least %d argument%s, got %d", symName(f->name).c_str(), least, least == 1 ? "" : "s", n);
  if (f->opt) ERR("@arity %s expects %d to %d arguments, got %d", symName(f->name).c_str(), least, most, n);
  ERR("@arity %s expects %d arguments, got %d", symName(f->name).c_str(), most, n);
}
// In wasm the window has `room` slots (prepRoom), and past them is a frame: a callee that wants more (one compiled
// after the call site, wider than every function before it) is an error, not a write over that frame.
static void* padded(Fn* f, V* w, int have, int room) {
  if (!f->rest && have >= f->arity) return f->code;
  int named = f->arity - f->rest;
#if __wasm__
  if (named + f->rest > room)
    ERR("@limit on WebAssembly %s takes more parameters (%d) than this call through a method, closure or class has room "
        "for (%d), as it was compiled before %s was: pass the ones left out as nil, or call it by name",
        symName(f->name).c_str(), f->arity, room, symName(f->name).c_str());
#else
  (void)room;
#endif
  V rest = NIL;
  if (f->rest) {
    List* l = make<List>();
    if (have > named) l->v().assign(w + named, w + have);
    rest = box(l), have = std::min(have, named);
  }
#if __wasm__
  for (int i = have; i < named; i++) w[i] = NIL;
  if (f->rest) w[named] = rest;
  return f->code;
#else
  for (int i = 0; i < have; i++) vm->padBuf[i] = w[i];
  for (int i = have; i < named; i++) vm->padBuf[i] = NIL;
  if (f->rest) vm->padBuf[named] = rest;
  vm->padTo = f->code;
  return padStub(f->arity);
#endif
}
// A new instance of class c, every slot ABSENT, as rt_prep makes one before its init (the optimizing tier's NEWINST,
// whose code checked c is a class with no collection fields' initializers: its construction's cache was filled)
static V rt_newinst(V c) {
  Class* k = as<Class>(c);
  if (!__atomic_load_n(&k->ihdr, __ATOMIC_ACQUIRE)) {
    Locked g(layoutMu);
    reshape(k);
  }
  u32 cap = instCap(k);
  Inst* in = make<Inst>(cap * 8);
  in->cls = k, in->cid = k->id, in->nslots = (uint16_t)cap, in->slots = in->inl();
  for (V* p = in->slots; p < in->slots + cap; p++) __atomic_store_n(p, ABSENT, __ATOMIC_RELAXED);
  return box(in);
}
static void* rt_prep(V* w, uint64_t n, uint64_t sym, V sup, IC* ic) {
  int room = int(n >> 32);  // (0: native code, or n_spreadCall's window, with room for every callee)
  n &= 0xffffffff;
  if (!room) room = 72;
  V r = w[0];
  Fn* f = nullptr;
  IC* ctor = sym ? nullptr : ic;
  if (sym && is(r, K::Map) && !builtin(K::Map, sym) && (int)sym != invariantSym()) {  // m.f(x) calls m["f"]
    long e = mapFind(as<Map>(r), mapKey(sym));
    if (e < 0) ERR("@not-callable map has no key '%s' to call", symName(sym).c_str());
    r = w[0] = as<Map>(r)->e[e].second, sym = 0;
  }
  if (sym) {  // method call (sym 0 is the keyword 'var', never a method name)
    if (Class* c = sup ? as<Class>(sup)->super : is(r, K::Inst) ? as<Inst>(r)->cls : nullptr; c && traceOn) traceLookup(c->name, (int)sym);
    if (sup) f = as<Class>(sup)->super ? as<Class>(sup)->super->find(sym) : nullptr;
    else if (is(r, K::Inst)) f = as<Inst>(r)->cls->find(sym);
    else if (isObj(r)) f = builtin(obj(r)->kind, sym);
    if (!f && (int)sym == invariantSym()) {  // no invariant to check: the receiver is the result
      if (ic && is(r, K::Inst) && !sup) *ic = {header(obj(r)), (uint64_t)identCode}, icLogged(ic);
      return identCode;
    }
    if (!f) {
      const auto& method = symName(sym);
      std::string hint = is(r, K::List) || is(r, K::Str) ? memberHint(obj(r)->kind, method, true, is(r, K::List) ? "l" : "s") : "";
      ERR("@no-method %s has no method '%s'%s", typeName(r), method.c_str(), hint.c_str());
    }
    if (ic && (is(r, K::Inst) || is(r, K::Buf)) && f->arity == (int)n + 1 && !f->rest)
      icFill(ic, {header(obj(r)), (uint64_t)f->code});
  } else if (is(r, K::Fn)) {
    f = as<Fn>(r);
    if (f->op) return effPrep(f, w, n);  // an effect's operation: a handler, the builtin, or an error
    if (!arityFits(f, (int)n)) {
      if (traceOn) traceCalled(f->name);
      arityError(f, (int)n, 0);
    }
    memmove(w, w + 1, n * 8);
    return padded(f, w, (int)n, room);
  } else if (is(r, K::Clo)) f = as<Clo>(r)->fn;
  else if (is(r, K::Class)) {
    Class* c = as<Class>(r);
    if (traceOn) traceLookup(c->name, S_init);
    if (!__atomic_load_n(&c->ihdr, __ATOMIC_ACQUIRE)) {  // its first construction: what JIT constructors read
      Locked g(layoutMu);
      reshape(c);
    }
    u32 cap = instCap(c);
    Inst* in = make<Inst>(cap * 8);
    in->cls = c, in->cid = c->id, in->nslots = (uint16_t)cap, in->slots = in->inl();
    for (V* p = in->slots; p < in->slots + cap; p++) __atomic_store_n(p, ABSENT, __ATOMIC_RELAXED);  // no memset call
    w[0] = box(in);
    for (Class* owner = c; owner; owner = owner->super) {
      for (auto [sym, kind] : owner->collectionInits) {
        if (owner != c && c->declared(sym) != owner->declared(sym)) continue;
        V value = kind == K::List ? box(make<List>()) : box(make<Map>());
        rt_setf(w[0], sym, value, nullptr);
        ctor = nullptr;  // inline allocation alone would skip these initializers
      }
    }
    if (__atomic_load_n(&c->initEpoch, __ATOMIC_ACQUIRE) != icEpoch)  // isolates may race to fill it: same value
      __atomic_store_n(&c->init, c->find(S_init), __ATOMIC_RELAXED), __atomic_store_n(&c->initEpoch, icEpoch, __ATOMIC_RELEASE);
    if (!(f = __atomic_load_n(&c->init, __ATOMIC_RELAXED))) {
      if (n) ERR("@arity %s takes no arguments (no init)", symName(as<Class>(r)->name).c_str());
      if (ctor) *ctor = {r, (uint64_t)identCode};
      return identCode;
    }
    if (!arityFits(f, (int)n + 1)) arityError(f, (int)n, 1);
    if (ctor && f->arity == (int)n + 1 && !f->rest) *ctor = {r, (uint64_t)f->code};  // the site allocates inline from now on (until the next reload)
    return padded(f, w, (int)n + 1, room);
  } else ERR("@not-callable cannot call %s", typeName(r));
  if (!arityFits(f, (int)n + 1)) arityError(f, (int)n, 1);
  return padded(f, w, (int)n + 1, room);
}
// f(...xs), o.m(a, ...xs), C(...xs): the arguments, gathered in a list, go to the window rt_prep reads (sym: 0, or
// the method's), then to the callee. (A C++ frame between: a fiber may still yield in it, as in an effect handler.)
static V n_spreadCall(V target, V sym, V args) {
  const std::vector<V>& v = as<List>(args)->v();
  if (v.size() > 64) ERR("@limit a call passes at most 64 arguments, got %zu", v.size());
  V w[72] = {};  // (room for the receiver, 64 arguments and what padded writes past them)
  w[0] = target;
  std::copy(v.begin(), v.end(), w + 1);
  volatile V keep = args;
  (void)keep;
  void* code = rt_prep(w, v.size(), (uint64_t)num(sym), 0, nullptr);
  return vmEnter(code, w);
}
// n - i pushes of v onto l, an untyped list (the optimizing tier's loop that only pushes: Passes::fillLoops)
static V rt_fill(V l, V v, int64_t i, int64_t n) {
  if (i >= n) return l;
  touch(obj(l));
  List* o = as<List>(l);
  size_t k = size_t(n - i);
  if ((v == TRUE_ || v == FALSE_) && (o->compact() || o->vals.capacity() == 0)) o->bits.insert(o->bits.end(), k, v == TRUE_);
  else {
    auto& vs = o->v();
    vs.insert(vs.end(), k, v);
  }
  return l;
}
// The optimizer has checked the input range. Summing unsigned words makes each
// chunk associative, including sums that wrap in signed Wika code.
#if __wasm__
__attribute__((target("simd128")))
#endif
static V rt_sum32(V address, int64_t start, int64_t limit, V initial) {
  if (start >= limit) return (u32)initial;
  const u32* data = (const u32*)(uintptr_t)address + start;
  u32 remaining = (u32)std::min<int64_t>(limit - start, UINT32_MAX);
  u32 taken = 0, sum = (u32)initial;
  while (taken < remaining && !__atomic_load_n(&vm->poll, __ATOMIC_RELAXED)) {
    u32 count = std::min<u32>(remaining - taken, 256);
    for (u32 i = 0; i < count; ++i) sum += data[taken + i];
    taken += count;
  }
  return (V(taken) << 32) | sum;
}

#if __wasm__
// Run one decoded operation over several packets at a time. The compiler
// leaves an incomplete packet and pending safepoints to the scalar loop.
__attribute__((target("simd128")))
static V rt_bufferLoop(V address, int64_t start, int64_t limit) {
  using namespace bufferloop;
  const auto& plan = *(const Plan*)(uintptr_t)address;
  const auto* code = (const Node*)(&plan + 1);
  constexpr int packetsPerBatch = 16;
  int lanes = (int)plan.lanes;
  v128_t slots[maxSlots][packetsPerBatch];
  const v128_t nan = wasm_i64x2_splat(0x7ff8000000000000ll);
  const v128_t nan32 = wasm_i32x4_splat(0x7fc00000);
  int64_t current = start;
  while (current >= 0 && limit - current >= lanes && !__atomic_load_n(&vm->poll, __ATOMIC_RELAXED)) {
    int packets = (int)std::min<int64_t>((limit - current) / lanes, packetsPerBatch);
    for (uint32_t pc = 0; pc < plan.count; ++pc) {
      const Node& n = code[pc];
      v128_t* out = slots[n.dst];
      const v128_t* a = slots[n.a];
      const v128_t* b = slots[n.b];
#define MAP_PACKET(opcode, expr) case opcode: for (int q = 0; q < packets; ++q) out[q] = expr; break
      switch (n.op) {
        case LOAD: {
          int stride = 1 << n.b;
          const u32* in = (const u32*)(uintptr_t)plan.bases[n.a] + current * stride + n.imm;
          if (stride == 1) {
            for (int q = 0; q < packets; ++q) out[q] = wasm_v128_load(in + q * lanes);
          } else {
            for (int q = 0; q < packets; ++q, in += lanes * stride)
              out[q] = wasm_i32x4_make(in[0], in[stride], in[2 * stride], in[3 * stride]);
          }
          break;
        }
        case LOAD4: {
          const u32* in = (const u32*)(uintptr_t)plan.bases[n.a] + current * 4;
          v128_t* one = slots[n.b];
          v128_t* two = slots[n.imm & 255];
          v128_t* three = slots[n.imm >> 8];
          for (int q = 0; q < packets; ++q, in += lanes * 4) {
            v128_t p0 = wasm_v128_load(in), p1 = wasm_v128_load(in + 4);
            v128_t p2 = wasm_v128_load(in + 8), p3 = wasm_v128_load(in + 12);
            v128_t low02 = wasm_i32x4_shuffle(p0, p1, 0, 4, 2, 6);
            v128_t high02 = wasm_i32x4_shuffle(p2, p3, 0, 4, 2, 6);
            v128_t low13 = wasm_i32x4_shuffle(p0, p1, 1, 5, 3, 7);
            v128_t high13 = wasm_i32x4_shuffle(p2, p3, 1, 5, 3, 7);
            out[q] = wasm_i32x4_shuffle(low02, high02, 0, 1, 4, 5);
            one[q] = wasm_i32x4_shuffle(low13, high13, 0, 1, 4, 5);
            two[q] = wasm_i32x4_shuffle(low02, high02, 2, 3, 6, 7);
            three[q] = wasm_i32x4_shuffle(low13, high13, 2, 3, 6, 7);
          }
          break;
        }
        case STORE: {
          u32* dst = (u32*)(uintptr_t)plan.bases[n.a] + current;
          for (int q = 0; q < packets; ++q) wasm_v128_store(dst + q * lanes, b[q]);
          break;
        }
        case LOAD_F64: {
          const double* src = (const double*)(uintptr_t)plan.bases[n.a] + current;
          for (int q = 0; q < packets; ++q) {
            v128_t value = wasm_v128_load(src + q * 2);
            out[q] = n.imm ? wasm_v128_bitselect(value, nan, wasm_f64x2_eq(value, value)) : value;
          }
          break;
        }
        case STORE_F64: {
          double* dst = (double*)(uintptr_t)plan.bases[n.a] + current;
          for (int q = 0; q < packets; ++q, dst += 2) {
            v128_t value = b[q];
            if (n.imm) value = wasm_v128_bitselect(value, wasm_v128_load(dst), slots[n.imm - 1][q]);
            wasm_v128_store(dst, value);
          }
          break;
        }
        case LOAD_F32: {
          const float* src = (const float*)(uintptr_t)plan.bases[n.a] + current;
          for (int q = 0; q < packets; ++q) {
            v128_t value = wasm_v128_load(src + q * 4);
            out[q] = n.imm ? wasm_v128_bitselect(value, nan32, wasm_f32x4_eq(value, value)) : value;
          }
          break;
        }
        case STORE_F32: {
          float* dst = (float*)(uintptr_t)plan.bases[n.a] + current;
          for (int q = 0; q < packets; ++q, dst += 4) {
            v128_t value = b[q];
            if (n.imm) value = wasm_v128_bitselect(value, wasm_v128_load(dst), slots[n.imm - 1][q]);
            wasm_v128_store(dst, value);
          }
          break;
        }
        MAP_PACKET(SPLAT, wasm_i32x4_splat(n.imm));
        MAP_PACKET(ADD, wasm_i32x4_add(a[q], b[q]));
        MAP_PACKET(SUB, wasm_i32x4_sub(a[q], b[q]));
        MAP_PACKET(MUL, wasm_i32x4_mul(a[q], b[q]));
        MAP_PACKET(AND, wasm_v128_and(a[q], b[q]));
        MAP_PACKET(AND_NOT, wasm_v128_andnot(b[q], a[q]));
        MAP_PACKET(OR, wasm_v128_or(a[q], b[q]));
        MAP_PACKET(XOR, wasm_v128_xor(a[q], b[q]));
        MAP_PACKET(SHL, wasm_i32x4_shl(a[q], n.imm));
        MAP_PACKET(SHR_S, wasm_i32x4_shr(a[q], n.imm));
        MAP_PACKET(SHR_U, wasm_u32x4_shr(a[q], n.imm));
        MAP_PACKET(EQ, wasm_i32x4_eq(a[q], b[q]));
        MAP_PACKET(NE, wasm_i32x4_ne(a[q], b[q]));
        MAP_PACKET(SELECT, wasm_v128_bitselect(b[q], slots[n.imm][q], a[q]));
        MAP_PACKET(SPLAT_F64, wasm_i64x2_splat(plan.constants[n.dst]));
        MAP_PACKET(ADD_F64, wasm_f64x2_add(a[q], b[q]));
        MAP_PACKET(SUB_F64, wasm_f64x2_sub(a[q], b[q]));
        MAP_PACKET(MUL_F64, wasm_f64x2_mul(a[q], b[q]));
        MAP_PACKET(DIV_F64, wasm_f64x2_div(a[q], b[q]));
        MAP_PACKET(NEG_F64, wasm_f64x2_neg(a[q]));
        MAP_PACKET(SQRT_F64, wasm_f64x2_sqrt(a[q]));
        MAP_PACKET(FLOOR_F64, wasm_f64x2_floor(a[q]));
        MAP_PACKET(EQ_F64, wasm_f64x2_eq(a[q], b[q]));
        MAP_PACKET(NE_F64, wasm_f64x2_ne(a[q], b[q]));
        MAP_PACKET(LT_F64, wasm_f64x2_lt(a[q], b[q]));
        MAP_PACKET(GT_F64, wasm_f64x2_gt(a[q], b[q]));
        MAP_PACKET(LE_F64, wasm_f64x2_le(a[q], b[q]));
        MAP_PACKET(GE_F64, wasm_f64x2_ge(a[q], b[q]));
        MAP_PACKET(SPLAT_F32, wasm_f32x4_splat((float)std::bit_cast<double>(plan.constants[n.dst])));
        MAP_PACKET(ADD_F32, wasm_f32x4_add(a[q], b[q]));
        MAP_PACKET(SUB_F32, wasm_f32x4_sub(a[q], b[q]));
        MAP_PACKET(MUL_F32, wasm_f32x4_mul(a[q], b[q]));
        MAP_PACKET(DIV_F32, wasm_f32x4_div(a[q], b[q]));
        MAP_PACKET(NEG_F32, wasm_f32x4_neg(a[q]));
        MAP_PACKET(SQRT_F32, wasm_f32x4_sqrt(a[q]));
        MAP_PACKET(FLOOR_F32, wasm_f32x4_floor(a[q]));
        MAP_PACKET(EQ_F32, wasm_f32x4_eq(a[q], b[q]));
        MAP_PACKET(NE_F32, wasm_f32x4_ne(a[q], b[q]));
        MAP_PACKET(LT_F32, wasm_f32x4_lt(a[q], b[q]));
        MAP_PACKET(GT_F32, wasm_f32x4_gt(a[q], b[q]));
        MAP_PACKET(LE_F32, wasm_f32x4_le(a[q], b[q]));
        MAP_PACKET(GE_F32, wasm_f32x4_ge(a[q], b[q]));
        MAP_PACKET(F32_BITS, wasm_v128_bitselect(a[q], nan32, wasm_f32x4_eq(a[q], a[q])));
      }
#undef MAP_PACKET
    }
    current += lanes * packets;
  }
  return current;
}
#endif

// WIKA_DEOPT_STRESS=N[,seed]: 0 one time in N, at random, which fails the guard it precedes (Passes::stressGuards)
static V rt_wide(int64_t v, int64_t sign) { return newWide((uint64_t)v, sign); }
// H_WDIV: a u64's or i64's / or % on raw integers (how: 1 an i64's, 2 %), as bin64: x / 0 is x, x % 0 is 0, an i64's
// / toward zero (its least / -1 is itself), its % floored
static int64_t rt_wdiv(int64_t x, int64_t y, int64_t how) {
  uint64_t ux = (uint64_t)x, uy = (uint64_t)y;
  if (!(how & 1)) return how & 2 ? (int64_t)(uy ? ux % uy : 0) : (int64_t)(uy ? ux / uy : ux);
  if (!(how & 2)) return y == 0 || (y == -1 && x == INT64_MIN) ? x : x / y;
  int64_t r = y == 0 || y == -1 ? 0 : x % y;
  return r != 0 && (r < 0) != (y < 0) ? r + y : r;
}  // H_WIDE: the optimizing tier's u64 or i64, boxed
static V rt_stress() {
#if __wasm__
  return 1;
#else
  static thread_local uint64_t n, s;
  if (!n) {
    const char* e = getenv("WIKA_DEOPT_STRESS");
    const char* c = e ? strchr(e, ',') : nullptr;
    n = e ? std::max(1L, atol(e)) : 1, s = (c ? (uint64_t)atoll(c + 1) : 0) * 2654435761u + 0x9e3779b97f4a7c15u;
  }
  s ^= s << 13, s ^= s >> 7, s ^= s << 17;
  return s % n != 0;
#endif
}
static V rt_numchk(V v) { return isNum(v) ? v : (ERR("@operand expected a number, got %s", typeName(v)), v); }
static void rt_poll();
static void rt_stack_only() { ERR("@stack-overflow stack overflow"); }
static void rt_stack() {  // wasm: the entry check also fails while a safepoint is wanted (gen_wasm.h)
  char here;
  if (WASM && vm->poll && &here + 256 >= (char*)vm->limit) return rt_poll();
  rt_stack_only();
}
static void rt_undef() { ERR("@not-callable call to undefined function"); }
static void rt_stale(uint64_t sym, void* ra) {
  rtError(ra, "@stale-call stale call to '%s': its parameters changed, but this caller is old code that is still running",
          symName(sym).c_str());
}

// ---------------- fibers and C calls: the parts both platforms share ----------------
V vmCall(void* code, std::initializer_list<V> a) {
  V args[8] = {};
  std::copy(a.begin(), a.end(), args);
  return vmEnter(code, args);
}
V fiberCall(Fiber* f) {
  return is(f->fn, K::Clo) ? vmCall(as<Clo>(f->fn)->fn->code, {f->fn, f->val}) : vmCall(as<Fn>(f->fn)->code, {f->val});
}
V newFiber(V fn) {
  testBail();  // (a warm test: in a process of its own)
  Fn* f = is(fn, K::Clo) ? as<Clo>(fn)->fn : is(fn, K::Fn) ? as<Fn>(fn) : (ERR("@fiber fiber() expects a function"), nullptr);
  if (f->arity - is(fn, K::Clo) > 1) ERR("@arity a fiber's function takes at most one parameter (the first value sent)");
  Fiber* b = make<Fiber>();
  b->fn = fn, b->val = NIL, fiberStack(b);
  b->allowed = vm->allowed, b->who = vm->who, b->hstack = NIL, b->inv = 0;  // it may do what its creator may, and has its own handlers
  return box(b);
}
V fiberResume(V fv, V v) {  // run fv until it yields (giving the yielded value) or returns (its result)
  testBail();  // (a warm test: in a process of its own)
  Fiber* f = as<Fiber>(fv);
  if (f->state == FIB_DONE) ERR("@fiber resume of a finished fiber");
  if (f->state == FIB_RUNNING) ERR("@fiber resume of a running fiber");
  bool start = f->state == FIB_NEW;
  f->val = v, f->resumer = fiberCur, f->state = FIB_RUNNING;
  EffState mine = effSave();  // each fiber has its own effect state (allowed effects, handlers)
  volatile V keep = mine.hstack;
  (void)keep;
  effLoad({f->allowed, f->hstack, f->who, f->inv});
  u32 budgets = budgetFiberEnter();
  fiberRun(f, start);
  budgetFiberLeave(budgets);
  f->allowed = vm->allowed, f->hstack = vm->hstack, f->who = vm->who, f->inv = vm->inv;
  effLoad(mine);
  if (f->state == FIB_DONE) {
    fiberFree(f);
    if (int r = f->fail) {
      V e = f->val;
      f->fail = 0, f->val = NIL;
      if (r == 2) restartMain();
      throwValue(e, RA());  // catchable here; else reported with both traces
    }
  }
  return std::exchange(f->val, NIL);
}
V rt_yield(V v) {
  testBail();  // (a warm test: in a process of its own)
  bool handled;
  V r = effYield(v, &handled);  // a handler answers in place; otherwise this code must be allowed to yield
  if (handled) return r;
  Fiber* f = fiberCur;
  if (!f) ERR("@fiber yield outside a fiber");
  budgetYieldCheck();
  if (txnOpenIn(f)) ERR("@atomic yield inside atomic { }: other code would run while it is half done (yield after it ends)");
  f->val = v, f->state = FIB_SUSPENDED;
  fiberYield(f);
  return std::exchange(f->val, NIL);  // sent by the next resume
}
char ffiCheck(Ext* e, int i, V v) {
  char t = e->sig[i];
  if (t == 'a') return t;  // any: toJs checks what it can pass
  if (t == 'p' && is(v, K::Buf)) return 'B';  // its bytes' address
  if (t == 'p' && v == NIL) return 'N';     // NULL
  if (t == 'f' ? !is(v, K::Fn) && !is(v, K::Clo) : t == 's' ? !is(v, K::Str) : !isNum(v) || (t != 'd' && !(std::fabs(num(v)) < 9.2e18)))
    ERR("@argument %s() argument %d: expected %s, got %s", symName(e->sym).c_str(), i + 1, t == 'f' ? "a function" : t == 's' ? "a string" : "a number", typeName(v));
  return t;
}
void ffiStub(Ext* e) { ERR("@host %s", e->stub); }
static constexpr size_t NEXT = 4096;
static Ext extStore[WASM ? 1 : NEXT], *extArena = extStore;  // (wasm: where wasm.cpp's layout puts it, extArenaPlace)
static size_t extUsed;
std::pair<uintptr_t, size_t> extArenaAt() { return {(uintptr_t)extArena, NEXT * sizeof(Ext)}; }
size_t extArenaBytes() { return NEXT * sizeof(Ext); }
void extArenaPlace(void* at) { extArena = (Ext*)at; }
std::string externWhere(void* fn, const std::string& name);  // patch.cpp
void* externAt(const std::string& where);
static void externsState(StateIO& io) {  // each extern fn's record, which its thunk's code points at
  io.section("externs");
  uint64_t n = extUsed;
  io.raw(n);
  if (n > NEXT) stateFail("too many extern fns for a patch");
  for (size_t i = 0; i < n; i++) {
    Ext& e = extArena[i];
    std::string stub = e.stub ? e.stub : "";
    bool has = e.stub;
#if __wasm__
    io.bits(e.fn);
#else  // (a C function: by its library and name, which neither ASLR nor another binary moves; else bits)
    std::string where = io.loading ? "" : externWhere(e.fn, symName(e.sym));
    void* fn = where.empty() ? e.fn : nullptr;
    io.str(where), io.bits(fn);
    if (io.loading) e.fn = where.empty() ? fn : externAt(where);
#endif
    io.raw(e.n), io.raw(e.sym), io.raw(e.ret), io.raw(e.sig), io.raw(has), io.str(stub);
    if (io.loading && i >= extUsed) e.stub = has ? strdup(stub.c_str()) : nullptr;
  }
  extUsed = n;
}
std::vector<std::pair<void*, int>> externFns() {  // each extern fn's C function and name (wika bundle: the libraries an app needs)
  std::vector<std::pair<void*, int>> r;
  for (size_t i = 0; i < extUsed; i++) r.push_back({extArena[i].fn, extArena[i].sym});
  return r;
}
CodeUnit* ffiThunk(void* fn, const std::string& sig, char ret, int sym, const std::string& stub) {
  static std::unordered_map<std::string, CodeUnit*> made;  // one per function and signature, kept across reloads
  CodeUnit*& t = made[sig + ret + symName(sym) + std::to_string((uintptr_t)fn) + stub];
  if (t) return t;
  // From a static arena: the thunk's code holds e's address, which may depend only on what was compiled (tools/wasm-reloc)
  Ext* e = extUsed < NEXT ? &extArena[extUsed++] : new Ext;
  *e = Ext{fn, (int)sig.size(), sym, ret, {}, stub.empty() ? nullptr : strdup(stub.c_str())};
  memcpy(e->sig, sig.data(), sig.size());
  return t = ffiCode(e);
}
static void rt_poll() {
  // (atomic: another thread sets bits, the ticker for one)
  if (isolateCancelled()) __atomic_store_n(&vm->poll, 0, __ATOMIC_RELAXED), ERR("@cancelled cancelled: this isolate's task was cancelled (t.cancel())");
  if (isolateStopped()) __atomic_store_n(&vm->poll, 0, __ATOMIC_RELAXED), ERR("@isolate stopped: the isolate that started this one ended with an error");
  u32 bits = __atomic_load_n(&vm->poll, __ATOMIC_RELAXED);
  if (bits & 256) __atomic_fetch_and(&vm->poll, ~256u, __ATOMIC_RELAXED), causalPay();  // (wika --causal: see profile.cpp)
  if (bits & ~(8u | 128u | 256u)) __atomic_fetch_add(&pollEpoch, 1u, __ATOMIC_RELAXED);  // code may run here (see wika.h)
  if (bits & 16) isolateReloadPoint();  // a reload stops this isolate
  if (bits & 8) isolateYield();         // a pool isolate's turn is up
  if (bits & 64) isolateExitPoint();     // (wasm threads) a worker thread asked the main one to end the process
  if (pollHook) pollHook();
#if !__wasm__  // last: it may set vm->osr, which the safepoint this returns to takes (gen_a64.h loopBack)
  if (bits & 128) __atomic_fetch_and(&vm->poll, ~128u, __ATOMIC_RELAXED), tierUpSampled(__builtin_return_address(0));
#endif
}

static V rt_echo(V v) {
  if (v != NIL) printf("%s\n", toStr(v, true).c_str());
  return v;
}

// ---------------- natives ----------------
static Mutex outMu;  // an isolate's workers print to its outSink too
void emitOut(std::string_view s) {
  if (outSink) { Locked l(outMu); outSink->append(s).push_back('\n'); return; }
  flockfile(stdout), fwrite(s.data(), 1, s.size(), stdout), putc_unlocked('\n', stdout), funlockfile(stdout);
}
static V n_print(V v) {
  isolatePoint();  // seeded isolates: whose line comes first is one of the choices
  std::string t;
  return emitOut(text(v, t)), NIL;
}
static V rt_printArgs(V* w, uint64_t n) {
  if (n == 1 && is(w[0], K::Str)) return w[0];
  std::string out;
  std::unordered_set<Obj*> active;
  for (uint64_t i = 0; i < n; i++) {
    if (i) out += ' ';
    render(out, w[i], false, active);
  }
  return box(newStr(out));
}
V binopValue(V a, V b, int op) { return rt_binop(a, b, op); }
// [a, ...xs, b] and f(a, ...xs, b) gather their values in a list: one value, or all of a list's (compile.cpp exprList)
static V n_spreadAdd(V l, V v, V all) {
  std::vector<V>& out = as<List>(l)->v();
  if (all == FALSE_) return out.push_back(v), l;
  if (!is(v, K::List)) ERR("@type ... spreads a list, got %s", typeName(v));
  std::vector<V> in = as<List>(v)->v();  // (a copy: v may be l)
  out.insert(out.end(), in.begin(), in.end());
  return l;
}
static V n_spreadPrint(V l) { return rt_printArgs(as<List>(l)->v().data(), as<List>(l)->v().size()); }
static V n_str(V v) { return is(v, K::Str) ? v : box(newStr(toStr(v))); }
static V n_len(V v) {
  if (is(v, K::Str)) return box((double)as<Str>(v)->len);
  if (is(v, K::List)) return box((double)as<List>(v)->size());
  if (is(v, K::Map)) return box((double)as<Map>(v)->e.size());
  if (is(v, K::Buf)) return box((double)bufLength(v));
  if (is(v, K::Vec)) return box((double)as<Vec>(v)->n());
  if (is(v, K::Mat)) return box((double)as<Mat>(v)->n());
  ERR("@argument len() of %s", typeName(v));
}
double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static V n_clock() { return box(now()); }
// Strings and lists: slice, find, split, trim, join, and parseNum. Indexes count bytes, as len() and s[i] do.
static std::string_view svArg(V v, const char* fn) {
  if (!is(v, K::Str)) ERR("@argument %s expects a string, got %s", fn, typeName(v));
  return as<Str>(v)->sv();
}
static size_t clampIx(V v, size_t n, const char* fn) {
  if (!isNum(v)) ERR("@argument %s expects numbers, got %s", fn, typeName(v));
  double d = num(v);
  if (d != std::trunc(d)) ERR("@index %s: an index must be a whole number, got %g", fn, d);
  return d < 0 ? 0 : d > (double)n ? n : (size_t)d;
}
static V s_slice(V s, V a, V b) {  // s.slice(from, to): from..to exclusive, clamped to the string
  volatile V held = s;  // on the stack while newStr allocates: v points into it
  (void)held;
  std::string_view v = as<Str>(s)->sv();
  size_t i = clampIx(a, v.size(), "slice()"), j = clampIx(b, v.size(), "slice()");
  return box(newStr(i < j ? v.substr(i, j - i) : std::string_view{}));
}
static V s_find(V s, V sub) {  // the index of the first sub, or -1
  size_t i = as<Str>(s)->sv().find(svArg(sub, "find()"));
  return box(i == std::string_view::npos ? -1.0 : (double)i);
}
static V s_split(V s, V sep) {
  volatile V held = s;  // on the stack while newStr allocates: v points into it
  (void)held;
  std::string_view v = as<Str>(s)->sv(), d = svArg(sep, "split()");
  if (d.empty()) ERR("@argument split() needs a separator that isn't empty");
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (size_t i = 0;;) {
    size_t j = v.find(d, i);
    V part = box(newStr(v.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i)));
    l->v().push_back(part);
    if (j == std::string_view::npos) break;
    i = j + d.size();
  }
  return box(l);
}
static V s_trim(V s) {
  volatile V held = s;  // on the stack while newStr allocates: v points into it
  (void)held;
  std::string_view v = as<Str>(s)->sv();
  auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
  while (!v.empty() && ws(v.front())) v.remove_prefix(1);
  while (!v.empty() && ws(v.back())) v.remove_suffix(1);
  return box(newStr(v));
}
static V l_join(V l, V sep) {  // strings as they are, other values as str() shows them
  volatile V held = l;
  (void)held;
  std::string_view d = svArg(sep, "join()");
  std::string o;
  bool first = true;
  for (V x : as<List>(l)->v()) {
    if (!first) o += d;
    first = false;
    if (is(x, K::Str)) o += as<Str>(x)->sv();
    else o += toStr(x);
  }
  return box(newStr(o));
}
static V l_slice(V l, V a, V b) {
  volatile V held = l;
  (void)held;
  auto& v = as<List>(l)->v();
  size_t i = clampIx(a, v.size(), "slice()"), j = clampIx(b, v.size(), "slice()");
  List* r = make<List>();
  if (i < j) r->v().assign(as<List>(l)->v().begin() + i, as<List>(l)->v().begin() + j);
  return box(r);
}
// Vectors, as gpu fns use them: vec2f(x, y), vec3f, vec4f are values (wika.h's Vec: immutable, == by value). v.x
// (also y z w, or r g b a) reads one; v.xy, v.zyx, ... make a vector of those. Arithmetic on vectors is elementwise,
// with a vector of the same size or a number; on f32s too (any length), which stay buffers.
static bool isF32s(V v) { return is(v, K::Buf) && bufLive(v)->et == 'f'; }  // (a dead handle raises)
V newVec(const float* c, int n, bool half) {
  float components[F32_LANES];
  for (int i = 0; i < n; i++) components[i] = c[i];
  Vec* v = make<Vec>(sizeof(float) * n);
  v->nslots = (uint16_t)n;
  if (half) v->typed = VEC_HALF;
  for (int i = 0; i < n; i++) {
    float x = components[i];
    v->c[i] = x != x ? NAN : half ? (float)roundF16(x) : x;  // compiled code reads a canonical NaN
  }
  return box(v);
}
// H_VEC2 .. H_VEC4: the optimizing tier's vector, its components numbers that are f32s already
static V rt_vec2(V x, V y) { float c[] = {(float)num(x), (float)num(y)}; return newVec(c, 2); }
static V rt_vec3(V x, V y, V z) { float c[] = {(float)num(x), (float)num(y), (float)num(z)}; return newVec(c, 3); }
static V rt_vec4(V x, V y, V z, V w) { float c[] = {(float)num(x), (float)num(y), (float)num(z), (float)num(w)}; return newVec(c, 4); }
static V rt_vec8(const V* values, uint64_t) {
  float lanes[F32_LANES];
  for (int i = 0; i < F32_LANES; ++i) lanes[i] = (float)num(values[i]);
  return newVec(lanes, F32_LANES);
}
static V vecOf(const double* xs, size_t n, bool half = false) {
  float c[F32_LANES];
  for (size_t i = 0; i < n; i++) c[i] = (float)(half ? roundF16(xs[i]) : xs[i]);
  return newVec(c, (int)n, half);
}

#if __wasm__
__attribute__((target("simd128")))
#endif
static V laneArithmetic(const Vec* x, const Vec* y, V a, V b, int op) {
  using Lanes = float __attribute__((ext_vector_type(F32_LANES)));
  Lanes p, q, result;
  if (x) memcpy(&p, x->c, sizeof p);
  else for (int i = 0; i < F32_LANES; ++i) p[i] = (float)num(a);
  if (y) memcpy(&q, y->c, sizeof q);
  else for (int i = 0; i < F32_LANES; ++i) q[i] = (float)num(b);
  switch (op) {
    case O_ADD: result = p + q; break;
    case O_SUB: result = p - q; break;
    case O_MUL: result = p * q; break;
    case O_DIV: result = p / q; break;
    default:
      for (int i = 0; i < F32_LANES; ++i) result[i] = p[i] - q[i] * std::floor(p[i] / q[i]);
      break;
  }
  float lanes[F32_LANES];
  memcpy(lanes, &result, sizeof lanes);
  return newVec(lanes, F32_LANES);
}
template <class N>
static float componentArithmetic(N p, N q, int op) {
  return (float)(op == O_ADD ? p + q : op == O_SUB ? p - q : op == O_MUL ? p * q :
                 op == O_DIV ? p / q : p - q * std::floor(p / q));
}
static V elementwise(V a, V b, int op) {
  static const char* ops[] = {"+", "-", "*", "/", "%"};
  auto f = [&](double p, double q) { return componentArithmetic(p, q, op); };
  if (is(a, K::Vec) || is(b, K::Vec)) {  // a vector's: with one of its size, or a number
    Vec *x = is(a, K::Vec) ? as<Vec>(a) : nullptr, *y = is(b, K::Vec) ? as<Vec>(b) : nullptr;
    if ((!x && !isNum(a)) || (!y && !isNum(b))) ERR("@operand bad operands for '%s': %s and %s", ops[op], typeName(a), typeName(b));
    if (x && y && x->n() != y->n()) ERR("@operand '%s' on vectors of different sizes: %s and %s", ops[op], typeName(a), typeName(b));
    if (x && y && x->half() != y->half())
      ERR("@mix '%s' on a %s and a %s: convert one (%s(v))", ops[op], typeName(a), typeName(b), typeName(a));
    int n = x ? x->n() : y->n();
    if (n == F32_LANES) return laneArithmetic(x, y, a, b, op);
    bool half = x ? x->half() : y->half();
    float c[4];
    if (half) {
      float p = x ? 0 : (float)roundF16(num(a)), q = y ? 0 : (float)roundF16(num(b));
      for (int i = 0; i < n; i++) {
        float l = x ? x->c[i] : p, r = y ? y->c[i] : q;
        c[i] = componentArithmetic(l, r, op);
      }
    } else {
      for (int i = 0; i < n; i++) c[i] = f(x ? x->c[i] : num(a), y ? y->c[i] : num(b));
    }
    return newVec(c, n, half);
  }
  Buf *x = isF32s(a) ? as<Buf>(a) : nullptr, *y = isF32s(b) ? as<Buf>(b) : nullptr;
  if ((!x && !isNum(a)) || (!y && !isNum(b))) ERR("@operand bad operands for '%s': %s and %s", ops[op], typeName(a), typeName(b));
  if (x && y && x->n != y->n) ERR("@operand '%s' on f32s of different lengths: %zu and %zu", ops[op], x->n, y->n);
  volatile V keep[] = {a, b};
  (void)keep;
  size_t n = x ? x->n : y->n;
  Buf* r = newBuf('f', n);
  float* o = (float*)r->p;
  for (size_t i = 0; i < n; i++) o[i] = f(x ? ((float*)x->p)[i] : num(a), y ? ((float*)y->p)[i] : num(b));
  return box(r);
}
static double vnum(V v, const char* f) {
  if (!isNum(v)) ERR("@argument %s() expects numbers, got %s", f, typeName(v));
  return num(v);
}
// x as the nearest f16 (ties to even): 11 significant bits, subnormal below 2^-14, past 65504 infinite (a gpu fn's f16)
double roundF16(double x) {
  if (!std::isfinite(x) || x == 0) return x;
  int e;
  std::frexp(x, &e);
  int q = std::max(e - 11, -24);
  double h = std::ldexp(std::nearbyint(std::ldexp(x, -q)), q);
  return std::fabs(h) > 65504 ? std::copysign(INFINITY, x) : h;
}
static V n_f16(V x) { return box(roundF16(vnum(x, "f16"))); }
static V n_vec2h(V x, V y) { double d[] = {vnum(x, "vec2h"), vnum(y, "vec2h")}; return vecOf(d, 2, true); }
static V n_vec3h(V x, V y, V z) { double d[] = {vnum(x, "vec3h"), vnum(y, "vec3h"), vnum(z, "vec3h")}; return vecOf(d, 3, true); }
static V n_vec4h(V x, V y, V z, V w) { double d[] = {vnum(x, "vec4h"), vnum(y, "vec4h"), vnum(z, "vec4h"), vnum(w, "vec4h")}; return vecOf(d, 4, true); }
static V n_vec2(V x, V y) { double d[] = {vnum(x, "vec2f"), vnum(y, "vec2f")}; return vecOf(d, 2); }
static V n_vec3(V x, V y, V z) { double d[] = {vnum(x, "vec3f"), vnum(y, "vec3f"), vnum(z, "vec3f")}; return vecOf(d, 3); }
static V n_vec4(V x, V y, V z, V w) { double d[] = {vnum(x, "vec4f"), vnum(y, "vec4f"), vnum(z, "vec4f"), vnum(w, "vec4f")}; return vecOf(d, 4); }
// v.x, v.rgb: the components a swizzle names (-1: not a swizzle)
static int swizzle(int s, int* at) {
  const std::string& n = symName(s);
  if (n.empty() || n.size() > 4) return -1;
  const char* sets[] = {"xyzw", "rgba"};
  for (const char* set : sets) {
    size_t k = 0;
    for (; k < n.size(); k++) {
      const char* c = strchr(set, n[k]);
      if (!c || !n[k]) break;
      at[k] = int(c - set);
    }
    if (k == n.size()) return (int)k;
  }
  return -1;
}
static V vecField(V o, uint64_t s) {
  int at[4], k = swizzle((int)s, at);
  Vec* b = as<Vec>(o);
  if (k < 0) ERR("@no-field %s has no field '%s'", typeName(o), symName(s).c_str());
  for (int i = 0; i < k; i++)
    if (at[i] >= b->n()) ERR("@no-field .%s of a %s: it has no %c", symName(s).c_str(), typeName(o), symName(s)[i]);
  if (k == 1) return box((double)b->c[at[0]]);
  float c[4];
  for (int i = 0; i < k; i++) c[i] = b->c[at[i]];
  return newVec(c, k, b->half());
}
static V bufferVectorField(V o, uint64_t s) {
  int at[4], count = swizzle((int)s, at);
  Buf* b = bufLive(o);
  if (count < 0) ERR("@no-field %s has no field '%s'", typeName(o), symName(s).c_str());
  float values[4];
  for (int i = 0; i < count; ++i) {
    if ((size_t)at[i] >= b->n)
      ERR("@no-field .%s of an f32s of %zu: it has no %c", symName(s).c_str(), b->n, symName(s)[i]);
    values[i] = reinterpret_cast<const float*>(b->p)[at[i]];
  }
  if (count == 1) return box((double)values[0]);
  Buf* result = newBuf('f', count);
  memcpy(result->p, values, count * sizeof(float));
  return box(result);
}
// v.x = e, v.zy = w: an f32s's components set in place, as v[i] = e sets one (each rounded to an f32). (A gpu fn's
// v.x = e makes a copy instead: vec@set.)
static V vecSetField(V o, uint64_t s, V v) {
  int at[4], k = swizzle((int)s, at);
  Buf* b = bufLive(o);
  if (k < 0) ERR("@no-field cannot set field '%s' on %s", symName(s).c_str(), typeName(o));
  for (int i = 0; i < k; i++) {
    if ((size_t)at[i] >= b->n) ERR("@no-field .%s of an f32s of %zu: it has no %c to set", symName(s).c_str(), b->n, symName(s)[i]);
    for (int j = 0; j < i; j++)
      if (at[j] == at[i]) ERR("@no-field .%s names %c twice: a store sets each component once", symName(s).c_str(), symName(s)[i]);
  }
  if (k == 1) return rt_seti(o, box((double)at[0]), v);
  if (!isF32s(v) || as<Buf>(v)->n != (size_t)k)
    ERR("@type .%s = expects an f32s of %d (vec%df), got %s", symName(s).c_str(), k, k, isF32s(v) ? ("an f32s of " + std::to_string(as<Buf>(v)->n)).c_str() : typeName(v));
  float t[4];
  memcpy(t, bufLive(v)->p, (size_t)k * sizeof(float));  // (first: v may be o, as in v.xy = v.yx)
  for (int i = 0; i < k; i++) rt_seti(o, box((double)at[i]), box((double)t[i]));
  return v;
}
static Vec* vecArg(V v, const char* f, int n = 0) {
  if (!is(v, K::Vec)) ERR("@argument %s() expects a vector, got %s", f, typeName(v));
  if (n && as<Vec>(v)->n() != n) ERR("@argument %s() expects a vec%df, got a %s", f, n, typeName(v));
  return as<Vec>(v);
}
static void checkVectorPair(Vec* a, Vec* b, const char* f) {
  if (a->n() != b->n()) ERR("@argument %s() on vectors of different sizes: %s and %s", f, typeName(box(a)), typeName(box(b)));
  if (a->half() != b->half())
    ERR("@mix %s() on a %s and a %s: convert one (%s(v))", f, typeName(box(a)), typeName(box(b)), typeName(box(a)));
}
static float dotF32(const float* a, const float* b, int n) {
  float sum = a[0] * b[0];
  for (int i = 1; i < n; i++) sum += a[i] * b[i];
  return sum;
}
static float vdot(Vec* a, Vec* b, const char* f) {
  checkVectorPair(a, b, f);
  return dotF32(a->c, b->c, a->n());
}
static V v_length(V v) {
  Vec* b = vecArg(v, "length");
  float d = std::sqrt(vdot(b, b, "length"));
  return box(b->half() ? roundF16(d) : d);
}
static V v_dot(V v, V w) {
  Vec* a = vecArg(v, "dot");
  float d = vdot(a, vecArg(w, "dot"), "dot");
  return box(a->half() ? roundF16(d) : d);
}
static V v_sum(V v) {
  Vec* a = vecArg(v, "sum");
  float total = a->c[0];
  for (int i = 1; i < a->n(); ++i) total += a->c[i];
  return box(a->half() ? roundF16(total) : total);
}
static V v_distance(V v, V w) {
  Vec *a = vecArg(v, "distance"), *b = vecArg(w, "distance");
  checkVectorPair(a, b, "distance");
  float d[F32_LANES];
  for (int i = 0; i < a->n(); i++) d[i] = a->c[i] - b->c[i];
  float distance = std::sqrt(dotF32(d, d, a->n()));
  return box(a->half() ? roundF16(distance) : distance);
}
static V v_normalize(V v) {
  Vec* b = vecArg(v, "normalize");
  float out[F32_LANES], length = std::sqrt(dotF32(b->c, b->c, b->n()));
  int n = b->n();
  for (int i = 0; i < n; i++) out[i] = b->c[i] / length;
  return newVec(out, n, b->half());
}
static V v_cross(V v, V w) {
  Vec* x = vecArg(v, "cross", 3);
  Vec* y = vecArg(w, "cross", 3);
  checkVectorPair(x, y, "cross");
  const float *a = x->c, *b = y->c;
  float c[] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
  return newVec(c, 3, x->half());
}
// vec3f(0), vec4f(v.xyz, 1): one number for every component, or numbers and vectors whose components add up to n
static V makeBufferVector(std::initializer_list<V> values) {
  Buf* buffer = newBuf('f', values.size());
  float* out = reinterpret_cast<float*>(buffer->p);
  for (V value : values) *out++ = (float)num(value);
  return box(buffer);
}
static V rt_bufvec2(V x, V y) { return makeBufferVector({x, y}); }
static V rt_bufvec3(V x, V y, V z) { return makeBufferVector({x, y, z}); }
static V rt_bufvec4(V x, V y, V z, V w) { return makeBufferVector({x, y, z, w}); }
static V n_f32x8(V v) {
  if (isVecOf(v, F32_LANES)) return v;
  float x = (float)vnum(v, "f32x8");
  float lanes[F32_LANES];
  std::fill_n(lanes, F32_LANES, x);
  return newVec(lanes, F32_LANES);
}
static V n_f32x8Load(V xs, V i) {
  if (!isF32s(xs)) ERR("@argument f32x8(xs, i) takes an f32s buffer and a starting index");
  Buf* b = bufLive(xs);
  size_t at = INDEX(i, (size_t)b->n);
  if (b->n - at < F32_LANES) ERR("@index f32x8 needs eight elements from index %zu in f32s of length %zu", at, b->n);
  return newVec((const float*)b->p + at, F32_LANES);
}
static V n_vecOf(V args, V size) {  // size: 2 to 4 (vec2f ...), 8 for f32x8, or 12 to 14 for vec2h ...
  int n = (int)num(size) % 10;
  bool h = num(size) > 10;
  char name[] = "vec?f";
  name[3] = char('0' + n), name[4] = h ? 'h' : 'f';
  const char* label = n == F32_LANES ? "f32x8" : name;
  const std::vector<V>& a = as<List>(args)->v();
  double d[F32_LANES];
  if (a.size() == 1 && isNum(a[0])) {
    for (int i = 0; i < n; i++) d[i] = num(a[0]);
    return vecOf(d, n, h);
  }
  int k = 0;
  for (V x : a) {
    if (isNum(x)) {
      if (k < n) d[k] = num(x);
      k++;
      continue;
    }
    if (!is(x, K::Vec)) ERR("@argument %s() takes numbers and vectors, got %s", label, typeName(x));
    Vec* b = as<Vec>(x);
    for (int i = 0; i < b->n(); i++, k++) if (k < n) d[k] = b->c[i];
  }
  if (k != n) ERR("@argument %s() takes one number for every component, or numbers and vectors of %d components in all, got %d", label, n, k);
  return vecOf(d, n, h);
}
// vec3f(x): vec@fill(x, 3), every component x; anything else as vec@of takes it (a vector of 3 itself)
static V n_vecFill(V x, V size) {
  int n = (int)num(size);
  if (isNum(x)) { double d[] = {num(x), num(x), num(x), num(x)}; return vecOf(d, n); }
  volatile V keep = x;
  (void)keep;
  List* l = make<List>();
  volatile V hold = box(l);
  (void)hold;
  l->v().push_back(x);
  return n_vecOf(box(l), size);
}
// unpack4x8unorm(x): the 4 bytes of a u32, low byte first, each as a number from 0 to 1 (WGSL's)
static V n_unpack4x8unorm(V x) {
  double v = vnum(x, "unpack4x8unorm");
  if (!(v >= 0 && v <= 4294967295.0 && v == std::floor(v))) ERR("@argument unpack4x8unorm() takes a u32, a whole number from 0 to 4294967295, got %g", v);
  uint32_t u = (uint32_t)v;
  double d[4];
  for (int i = 0; i < 4; i++) d[i] = (double)((u >> (8 * i)) & 255) / 255.0;
  return vecOf(d, 4);
}
static uint32_t u32Arg(V x, const char* name) {
  double v = vnum(x, name);
  if (!(v >= 0 && v <= 4294967295.0 && v == std::floor(v))) ERR("@argument %s() takes a u32, a whole number from 0 to 4294967295, got %g", name, v);
  return (uint32_t)v;
}
// f32Bits(x): x as an f32 (rounded), its bits as a u32; f32FromBits(u): the f32 whose bits u is (WGSL's bitcast)
static V n_f32Bits(V x) { return box((double)std::bit_cast<uint32_t>((float)vnum(x, "f32Bits"))); }
static V n_f32FromBits(V x) { return box((double)std::bit_cast<float>(u32Arg(x, "f32FromBits"))); }
// countOneBits(u), countLeadingZeros(u) (32 for 0): a u32's bits counted (WGSL's)
static V n_countOneBits(V x) { return box((double)std::popcount(u32Arg(x, "countOneBits"))); }
static V n_countLeadingZeros(V x) { return box((double)std::countl_zero(u32Arg(x, "countLeadingZeros"))); }
// v.x = e, v[i] = e on a variable: v becomes a new vector with that component changed (op: -1 for =, else O_ADD.. for
// += ..), so a vector another variable also holds never changes, as in gpu fns. k: the component's index.
static V vecWith(V v, int k, int op, V x) {
  Vec* b = as<Vec>(v);
  double old = b->c[k], val = vnum(x, "a component's assignment");
  if (b->half()) val = roundF16(val);
  float r = op < 0 ? (float)val : componentArithmetic(old, val, op);
  float c[F32_LANES];
  for (int i = 0; i < b->n(); i++) c[i] = b->c[i];
  c[k] = r;
  return newVec(c, b->n(), b->half());
}
static bool compoundComponents(float* parts, const int* indices, int count, bool half, int op, V rhs) {
  const Vec* vector = is(rhs, K::Vec) ? as<Vec>(rhs) : nullptr;
  if (vector ? (vector->n() != count || vector->half() != half) : !isNum(rhs)) return false;
  double scalar = vector ? 0 : half ? roundF16(num(rhs)) : num(rhs);
  for (int i = 0; i < count; ++i) {
    float& dst = parts[indices ? indices[i] : i];
    double value = vector ? vector->c[i] : scalar;
    dst = half ? componentArithmetic(dst, (float)value, op) : componentArithmetic((double)dst, value, op);
  }
  return true;
}
static V vecSwizzleUpdate(V v, int sym, int op, V x) {
  Vec* b = vecArg(v, "a component's assignment");
  int at[4], count = swizzle(sym, at);
  int used = 0;
  if (count < 1) ERR("@no-field a %s has no component '%s' to set", typeName(v), symName(sym).c_str());
  for (int i = 0; i < count; i++) {
    if (at[i] >= b->n()) ERR("@no-field a %s has no component '%s' to set", typeName(v), symName(sym).c_str());
    if (used & (1 << at[i])) ERR("@no-field cannot assign '.%s': a swizzle assignment sets each component once", symName(sym).c_str());
    used |= 1 << at[i];
  }
  if (count == 1) return vecWith(v, at[0], op, x);
  float c[F32_LANES];
  int n = b->n();
  bool half = b->half();
  std::copy_n(b->c, n, c);
  if (op >= 0) {
    if (compoundComponents(c, at, count, half, op, x)) return newVec(c, n, half);
    float prior[4];
    for (int i = 0; i < count; i++) prior[i] = c[at[i]];
    volatile V keep = x;
    V selected = newVec(prior, count, half);
    x = rt_binop(selected, keep, op);
  }
  if (!isVecOf(x, count))
    ERR("@type '.%s' requires a vector of %d components, got %s", symName(sym).c_str(), count, typeName(x));
  for (int i = 0; i < count; i++) c[at[i]] = as<Vec>(x)->c[i];
  return newVec(c, n, half);
}
// the same on an untyped local made a vector, which may since hold anything: an object's field or element is set
static V n_vecPut(V v, V f, V mode, V x) {
  int flags = (int)num(mode), op = vecUpdateOp(flags), sym = (int)num(f);
  if ((flags & VEC_UPDATE_STRICT) || is(v, K::Vec)) return vecSwizzleUpdate(v, sym, op, x);
  volatile V keep[] = {v, x};
  (void)keep;
  rt_setf(v, sym, op < 0 ? x : rt_binop(rt_getf(v, sym, nullptr), x, op), nullptr);
  return v;
}
static V n_vecPutAt(V v, V i, V mode, V x) {
  int flags = (int)num(mode), op = vecUpdateOp(flags);
  if (is(v, K::Mat)) return matWith(v, i, op, x);
  if (!(flags & VEC_UPDATE_STRICT) && !is(v, K::Vec)) {
    volatile V keep[] = {v, i, x};
    (void)keep;
    rt_seti(v, i, op < 0 ? x : rt_binop(rt_geti(v, i), x, op));
    return v;
  }
  Vec* b = vecArg(v, "a component's assignment");
  double k = vnum(i, "a component's index");
  if (k != std::trunc(k) || k < 0 || k >= (double)b->n()) ERR("@index a %s has no component %s", typeName(v), toStr(i, true).c_str());
  return vecWith(v, (int)k, op, x);
}
V newMat(const float* c, int n) {
  float components[16]{};
  std::copy_n(c, n * n, components);
  Mat* m = make<Mat>();
  m->nslots = (uint16_t)n;
  std::copy_n(components, 16, m->c);
  return box(m);
}
bool matColumns(V v, int n, float* out) {
  if (is(v, K::Mat)) {
    const Mat* m = as<Mat>(v);
    if (m->n() != n) return false;
    if (out) std::copy_n(m->c, n * n, out);
    return true;
  }
  if (!is(v, K::List)) return false;
  auto& columns = as<List>(v)->v();
  if (columns.size() != (size_t)n) return false;
  for (int i = 0; i < n; i++) {
    if (!isVecOf(columns[i], n)) return false;
    if (out) std::copy_n(as<Vec>(columns[i])->c, n, out + i * n);
  }
  return true;
}
static V matWith(V a, V i, int op, V v) {
  const Mat* m = as<Mat>(a);
  int n = m->n(), col = (int)INDEX(i, (size_t)n);
  float c[16];
  std::copy_n(m->c, n * n, c);
  if (op >= 0) {
    if (compoundComponents(c + col * n, nullptr, n, false, op, v)) return newMat(c, n);
    volatile V keep[] = {a, v};
    V old = newVec(c + col * n, n);
    v = rt_binop(old, keep[1], op);
  }
  if (!isVecOf(v, n)) ERR("@type a %s column must be a vec%df, got %s", typeName(a), n, typeName(v));
  std::copy_n(as<Vec>(v)->c, n, c + col * n);
  return newMat(c, n);
}
// The terms and the running sum both round to f32. The GPU evaluator uses the same order.
void matProduct(const float* a, const float* b, float* out, int n, bool leftMat, bool rightMat, bool scalar) {
  if (scalar) {
    const float* m = leftMat ? a : b;
    float s = leftMat ? *b : *a;
    for (int i = 0; i < n * n; i++) out[i] = m[i] * s;
    return;
  }
  for (int col = 0; col < (rightMat && leftMat ? n : 1); col++) {
    for (int row = 0; row < n; row++) {
      int aStart = leftMat ? row : 0, aStep = leftMat ? n : 1;
      int bStart = rightMat ? (leftMat ? col : row) * n : 0;
      float sum = a[aStart] * b[bStart];
      for (int k = 1; k < n; k++) sum += a[aStart + k * aStep] * b[bStart + k];
      out[col * n + row] = sum;
    }
  }
}
// Plain lists of columns retain their existing multiplication behavior.
static int matSize(V v) {
  if (is(v, K::Mat)) return as<Mat>(v)->n();
  if (!is(v, K::List)) return 0;
  size_t n = as<List>(v)->size();
  return n >= 2 && n <= 4 && matColumns(v, (int)n) ? (int)n : 0;
}
static double matAt(V m, int col, int row) { return as<Vec>(as<List>(m)->v()[(size_t)col])->c[row]; }
static V matOf(const double* d, int n) {  // its columns, one after another
  List* l = make<List>();
  volatile V keep[] = {box(l)};
  (void)keep;
  for (int c = 0; c < n; c++) {
    V col = vecOf(d + c * n, (size_t)n);
    l->v().push_back(col);
  }
  return box(l);
}
static V matMul(V a, V b, int ma, int mb) {
  if (is(a, K::Mat) || is(b, K::Mat)) {
    if (ma && mb && ma != mb) ERR("@operand '*' on matrices of different sizes: %dx%d and %dx%d", ma, ma, mb, mb);
    int n = ma ? ma : mb;
    V other = ma ? b : a;
    bool scalar = isNum(other);
    if (!(ma && mb) && !scalar && !isVecOf(other, n))
      ERR("@operand '*' multiplies a %dx%d matrix by a vector of %d, a matrix of its size or a number, not %s", n, n, n, typeName(other));
    float x[16], y[16], out[16];
    if (ma) matColumns(a, n, x);
    else if (scalar) x[0] = (float)num(a);
    else std::copy_n(as<Vec>(a)->c, n, x);
    if (mb) matColumns(b, n, y);
    else if (scalar) y[0] = (float)num(b);
    else std::copy_n(as<Vec>(b)->c, n, y);
    matProduct(x, y, out, n, ma, mb, scalar);
    return (ma && mb) || scalar ? newMat(out, n) : newVec(out, n);
  }
  double d[16];
  if (ma && mb) {
    if (ma != mb) ERR("@operand '*' on matrices of different sizes: %dx%d and %dx%d", ma, ma, mb, mb);
    for (int c = 0; c < ma; c++)
      for (int r = 0; r < ma; r++) {
        double t = 0;
        for (int k = 0; k < ma; k++) t += matAt(a, k, r) * matAt(b, c, k);
        d[c * ma + r] = t;
      }
    return matOf(d, ma);
  }
  int n = ma ? ma : mb;
  V m = ma ? a : b, o = ma ? b : a;
  if (isNum(o)) {
    for (int c = 0; c < n; c++) for (int r = 0; r < n; r++) d[c * n + r] = matAt(m, c, r) * num(o);
    return matOf(d, n);
  }
  if (!isVecOf(o, n))
    ERR("@operand '*' multiplies a %dx%d matrix by a vector of %d, a matrix of its size or a number, not %s", n, n, n, typeName(o));
  const float* v = as<Vec>(o)->c;
  for (int i = 0; i < n; i++) {
    double t = 0;
    for (int j = 0; j < n; j++) t += ma ? matAt(m, j, i) * v[j] : v[j] * matAt(m, i, j);  // m * v, or v * m: v . column i
    d[i] = t;
  }
  return vecOf(d, (size_t)n);
}
static V matMake(std::initializer_list<V> cols, const char* f) {
  size_t n = cols.size();
  float values[16];
  size_t i = 0;
  for (V c : cols) {
    if (!isVecOf(c, (int)n)) ERR("@argument %s() takes its %zu columns, each a vector of %zu, got %s", f, n, n, typeName(c));
    std::copy_n(as<Vec>(c)->c, n, values + i);
    i += n;
  }
  return newMat(values, (int)n);
}
static V n_mat2(V a, V b) { return matMake({a, b}, "mat2x2f"); }
static V n_mat3(V a, V b, V c) { return matMake({a, b, c}, "mat3x3f"); }
static V n_mat4(V a, V b, V c, V d) { return matMake({a, b, c, d}, "mat4x4f"); }
static V n_slice(V v, V a, V b) {
  if (is(v, K::Str)) return s_slice(v, a, b);
  if (is(v, K::List)) return l_slice(v, a, b);
  ERR("@index cannot slice %s; use a string or list", typeName(v));
}
static V n_pow(V a, V b) {
  if (!isNum(a) || !isNum(b)) ERR("@operand '**' expects numbers, got %s and %s", typeName(a), typeName(b));
#if __wasm__
  return box(host_pow(num(a), num(b)));
#else
  return box(std::pow(num(a), num(b)));
#endif
}
static V s_byte(V s, V i) {  // s.byte(i): the byte at index i, 0 to 255 (indexes count bytes, as s[i] does)
  std::string_view v = as<Str>(s)->sv();
  if (!isNum(i)) ERR("@argument byte() expects an index, got %s", typeName(i));
  double d = num(i);
  if (d != std::trunc(d)) ERR("@index byte(): an index must be a whole number, got %g", d);
  if (d < 0 || d >= (double)v.size()) ERR("@index index %g out of range (len %zu)", d, v.size());
  return box((double)(unsigned char)v[(size_t)d]);
}
static V n_char(V n) {  // char(code): the text of one Unicode code point, as UTF-8 (char(65) == "A")
  if (!isNum(n)) ERR("@argument char() expects a code point, got %s", typeName(n));
  double d = num(n);
  if (d != std::trunc(d) || d < 0 || d > 0x10FFFF || (d >= 0xD800 && d <= 0xDFFF))
    ERR("@argument char(): %g isn't a Unicode code point (0 to 0x10FFFF, not 0xD800 to 0xDFFF)", d);
  uint32_t c = (uint32_t)d;
  char b[4];
  size_t k = 0;
  if (c < 0x80) b[k++] = (char)c;
  else if (c < 0x800) b[k++] = (char)(0xC0 | c >> 6), b[k++] = (char)(0x80 | (c & 63));
  else if (c < 0x10000) b[k++] = (char)(0xE0 | c >> 12), b[k++] = (char)(0x80 | (c >> 6 & 63)), b[k++] = (char)(0x80 | (c & 63));
  else b[k++] = (char)(0xF0 | c >> 18), b[k++] = (char)(0x80 | (c >> 12 & 63)), b[k++] = (char)(0x80 | (c >> 6 & 63)), b[k++] = (char)(0x80 | (c & 63));
  return box(newStr(std::string_view(b, k)));
}
static V n_parseNum(V s) {  // the number a string spells (surrounding spaces allowed), or nil
  std::string t(svArg(s, "parseNum()"));
  const char* p = t.c_str();
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  if (!*p) return NIL;
  char* end;
  double d = strtod(p, &end);
  if (end == p) return NIL;
  while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
  return *end ? NIL : box(d);
}
std::string_view strViewArg(V v, const char* fn, const char* what) {
  if (!is(v, K::Str)) ERR("@argument %s(): %s must be a string, got %s", fn, what, typeName(v));
  return as<Str>(v)->sv();
}
std::string_view bytesViewArg(V v, const char* fn, const char* what) {  // a str's bytes, or a u8s's
  if (is(v, K::Buf) && as<Buf>(v)->et == 'b') return {(const char*)bufBytes(v), bufLength(v)};
  if (!is(v, K::Str)) ERR("@argument %s(): %s must be a string or a u8s, got %s", fn, what, typeName(v));
  return as<Str>(v)->sv();
}
double numArg(V v, const char* fn, const char* what) {
  if (!isNum(v) || num(v) <= 0) ERR("@argument %s(): %s must be a positive number", fn, what);
  return num(v);
}
FetchRequest fetchRequest(V v, const char* fn) {
  FetchRequest r;
  if (is(v, K::Str)) return r.url = strViewArg(v, fn, "the url"), r;
  if (!is(v, K::Map)) ERR("@argument %s() expects a url or {url, method, headers, body, timeout, idleTimeout}, got %s", fn, typeName(v));
  for (auto& [k, x] : as<Map>(v)->e) {
    std::string_view key = strViewArg(k, fn, "an option name");
    if (key == "url") r.url = strViewArg(x, fn, "url");
    else if (key == "method") r.method = strViewArg(x, fn, "method");
    else if (key == "body") r.body = bytesViewArg(x, fn, "body");
    else if (key == "timeout") r.timeout = numArg(x, fn, "timeout");
    else if (key == "idleTimeout") r.idleTimeout = numArg(x, fn, "idleTimeout");
    else if (key == "headers") {
      if (!is(x, K::Map)) ERR("@argument %s(): headers must be a map of strings", fn);
      r.headers = as<Map>(x);
      for (auto& [hk, hv] : r.headers->e) strViewArg(hk, fn, "a header name"), strViewArg(hv, fn, "a header value");
    } else ERR("@argument %s(): unknown option '%s' (url, method, headers, body, timeout, idleTimeout)", fn, key.data());
  }
  if (r.url.empty()) ERR("@argument %s(): no url", fn);
  return r;
}
std::vector<std::string> programArgs;
static V strList(const std::vector<std::string>& ss) {
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (auto& s : ss) l->v().push_back(box(newStr(s)));
  return box(l);
}
static V n_args() { return strList(programArgs); }  // the command line after the program's file
static V n_listDir(V path) {  // a directory's entries, sorted; nil if it isn't one
  std::vector<std::string> names;
  return listDir(std::string(svArg(path, "listDir()")), names) ? strList(names) : NIL;
}
static V n_arity(V f) {  // [least, most]: how many arguments f takes (optional parameters make them differ; ...rest: most is nil)
  Fn* fn = is(f, K::Clo) ? as<Clo>(f)->fn : is(f, K::Fn) ? as<Fn>(f) : nullptr;
  if (!fn) ERR("@argument arity() expects a function, got %s", typeName(f));
  int most = fn->arity - is(f, K::Clo) - fn->rest;
  List* l = make<List>();
  l->v().push_back(box((double)(most - fn->opt))), l->v().push_back(fn->rest ? NIL : box((double)most));
  return box(l);
}
static V n_time() {  // seconds since 1970
  timespec t;
  clock_gettime(CLOCK_REALTIME, &t);
  return box(t.tv_sec + t.tv_nsec / 1e9);
}
static V n_json(V v) { return box(newStr(toJs(v, false))); }
static V n_parseJson(V s) {
  if (!is(s, K::Str)) ERR("@argument parseJson() expects a string, got %s", typeName(s));
  return fromJs(std::string(as<Str>(s)->sv()), false);
}
// explainCode(code) -> {code, rule, fix} | nil: an error or warning code's (wika explain's), for tools written in wika
static V n_explainCode(V c) {
  if (!is(c, K::Str)) ERR("@argument explainCode() expects a string, got %s", typeName(c));
  std::string code(as<Str>(c)->sv());
  const char* rule = codeRule(code);
  if (!*rule) return NIL;
  Map* m = make<Map>();
  mapPut(m, "code", box(newStr(code))), mapPut(m, "rule", box(newStr(rule))), mapPut(m, "fix", box(newStr(codeFix(code))));
  return box(m);
}
static V n_sleep(V v) { return sleepFor(NUMARG(v, "sleep")), NIL; }
// floor and sqrt of a number, or of each of a vector's (an f32s') numbers, as WGSL's
template <double (*F)(double)> static V eachOf(V v, const char* f) {
  if (isNum(v)) return box(F(num(v)));
  if (is(v, K::Vec)) {
    float c[F32_LANES];
    for (int i = 0; i < as<Vec>(v)->n(); i++) c[i] = (float)F(as<Vec>(v)->c[i]);
    return newVec(c, as<Vec>(v)->n(), as<Vec>(v)->half());
  }
  if (!is(v, K::Buf) || !isF32s(v)) ERR("@argument %s() expects a number or a vector, got %s", f, typeName(v));
  Buf* b = as<Buf>(v);
  volatile V keep = v;
  (void)keep;
  Buf* r = newBuf('f', b->n);
  for (size_t i = 0; i < b->n; i++) ((float*)r->p)[i] = (float)F(((float*)b->p)[i]);
  return box(r);
}
static double floorOf(double x) { return std::floor(x); }
static double sqrtOf(double x) { return std::sqrt(x); }
static V n_floor(V v) { return eachOf<floorOf>(v, "floor"); }
static V n_sqrt(V v) { return eachOf<sqrtOf>(v, "sqrt"); }
static V l_push(V l, V v) {
  if (obj(l)->typed & FRESH) obj(l)->typed &= ~FRESH;  // (a list pushed onto is in use: no longer a literal's)
  if (obj(l)->typed & 1) v = typeWrite(obj(l), NIL, v, RA());
  touch(obj(l));
  List* o = as<List>(l);
  // true or false onto an empty list with no room: it holds bytes while it holds only those (List)
  if ((v == TRUE_ || v == FALSE_) && !(obj(l)->typed & 1) && (o->compact() || o->vals.capacity() == 0)) o->bits.push_back(v == TRUE_);
  else o->v().push_back(v);
  return l;
}
static V l_pop(V l) {
  if (List* o = as<List>(l); o->compact() && !o->bits.empty() && (touch(obj(l)), o->compact())) {
    V x = o->bits.back() ? TRUE_ : FALSE_;
    return o->bits.pop_back(), x;
  }
  auto& v = as<List>(l)->v();
  if (v.empty()) ERR("@index pop() from empty list");
  touch(obj(l));
  V x = v.back();
  return v.pop_back(), x;
}
static V m_has(V m, V k) { return boxb(mapFind(as<Map>(m), k) >= 0); }
static V m_remove(V m, V k) {  // the last entry moves into the hole
  Map* p = as<Map>(m);
  long i = mapFind(p, k);
  if (i < 0) return NIL;
  touch(p);
  V v = p->e[i].second;
  *mapSlot(p, k) = ~0u;
  if (i + 1 != (long)p->e.size()) p->e[i] = p->e.back(), *mapSlot(p, p->e[i].first) = (u32)i + 1;
  return p->e.pop_back(), v;
}
static V mapList(V m, bool keys) {
  List* l = make<List>();
  for (auto& [k, v] : as<Map>(m)->e) l->v().push_back(keys ? k : v);
  return box(l);
}

std::vector<void*> nativeCodes;  // each native's C++ function, in the order bound (patch.cpp: a patch names one so)
static Fn* nativeFn(const char* name, void* f, int arity, int optional = 0) {
  nativeCodes.push_back(f);
  Fn* o = make<Fn>();
  o->code = f, o->arity = arity, o->name = intern(name), o->opt = optional;
  return o;
}
void native(const char* name, void* f, int arity) {
  Global& g = global(intern(name));
  g.kind = 'n';
  vm->globals[g.slot] = box(g.o = nativeFn(name, f, arity));
}
void method(K k, int sym, void* f, int arity, int optional) {
  if (optional) padWiden(arity + 1);
  consts.push_back(box(growAt(builtins[(int)k], sym) = nativeFn(symName(sym).c_str(), f, arity, optional)));
}

void rtInit() {
  {  // the list fast paths in JIT code read a std::vector directly (see LIST_V)
    List l;
    l.vals.reserve(8), l.vals.push_back(1), l.vals.push_back(2);
    V* const* p = (V* const*)((char*)&l + LIST_V);
    V* d = l.vals.data();
    vecCount = (uintptr_t)p[1] == 2;
    if (p[0] != d || p[1] != (vecCount ? (V*)2 : d + 2) || p[2] != (vecCount ? (V*)8 : d + 8))
      fputs("internal: unexpected std::vector layout\n", stderr), abort();
    l.bits.reserve(8), l.bits.push_back(1), l.bits.push_back(0);
    uint8_t* const* b = (uint8_t* const*)((char*)&l + LIST_B);
    uint8_t* e = l.bits.data();
    if (b[0] != e || b[1] != (vecCount ? (uint8_t*)2 : e + 2) || b[2] != (vecCount ? (uint8_t*)8 : e + 8))
      fputs("internal: unexpected std::vector layout\n", stderr), abort();
  }
  static const char* syms[] = {KEYWORDS(SYM_STR) EXTRA_SYMS(SYM_STR)};
  for (const char* s : syms) intern(s);
  // and now, not where a run first asks for it (an unknown method's call does): a symbol a run interns isn't the
  // compiler's, so a server, which only compiles, would give its number to another name (tools/wasm-reloc)
  invariantSym();
  vm = vmNew();  // the main isolate's
  gcInit();
  heapUse(heapNew(vm->runs));
  ImageScope image;  // the natives, and what the runtime keeps for good
  void* h[NH] = {(void*)rt_poll, (void*)rt_stack, (void*)rt_binop, (void*)rt_getf, (void*)rt_setf, (void*)rt_geti,
                 (void*)rt_seti, (void*)rt_prep, (void*)rt_list, (void*)rt_iter, (void*)rt_numchk, (void*)rt_undef,
                 (void*)rt_map, (void*)rt_closure, (void*)rt_stale, (void*)rt_echo, nullptr, (void*)rt_yield, nullptr, (void*)rt_throw};
  h[H_PRINTARGS] = (void*)rt_printArgs;
  h[H_FILL] = (void*)rt_fill, h[H_STRESS] = (void*)rt_stress, h[H_WIDE] = (void*)rt_wide, h[H_WDIV] = (void*)rt_wdiv;
  h[H_VEC2] = (void*)rt_vec2, h[H_VEC3] = (void*)rt_vec3, h[H_VEC4] = (void*)rt_vec4;
  h[H_GPUMATH] = (void*)rt_gpumath;
  h[H_VEC8] = (void*)rt_vec8;
  h[H_GPUTEX] = (void*)rt_gpuTexture;
  h[H_GPUDERIV] = (void*)rt_gpuDerivative;
  h[H_GPUSYNC] = (void*)rt_gpuSync;
  h[H_GPUVALUE] = (void*)rt_gpuValue;
  h[H_STACK_ONLY] = (void*)rt_stack_only;
  h[H_SUM32] = (void*)rt_sum32;
#if __wasm__
  h[H_BUFFERLOOP] = (void*)rt_bufferLoop;
#endif
  h[H_NEWINST] = (void*)rt_newinst;
  h[H_BUFVEC2] = (void*)rt_bufvec2, h[H_BUFVEC3] = (void*)rt_bufvec3, h[H_BUFVEC4] = (void*)rt_bufvec4;
  memcpy(vm->helpers, h, sizeof h);  // H_FFI and H_HOT: platformInit
  vm->helpers[H_FORMAT] = (void*)rt_format;
  profileInit();
  identCode = callable<+[](V self) { return self; }>();
  platformInit();
  txnInit();
  typesInit();
  native<n_print>("print"), native<n_str>("str"), native<n_len>("len"), native<n_clock>("clock"), native<n_sleep>("sleep");
  native<+[](V v) {
    if (is(v, K::Str)) ERR("@argument int() expects a number; use parseNum(s) to parse a string");
    return box(std::trunc(NUMARG(v, "int")));
  }>("int");
  native<n_slice>("slice@"), native<n_pow>("pow@");
  // u32(x), i32(x): a number to that type as WGSL converts: a float truncated toward zero and saturated (NaN: 0); the
  // @wrap forms, for a value the compiler knows is whole (a u32, an i32, a literal), wrapped mod 2^32
  // (a u64 or i64: num() its nearest double, f32() its nearest f32, u32() and i32() its low 32 bits)
  native<+[](V v) { return box(is(v, K::Wide) ? wideNum(as<Wide>(v)) : NUMARG(v, "num")); }>("num");
  native<+[](V v) {  // rounded to the nearest f32
    if (is(v, K::Wide)) return box((double)(as<Wide>(v)->sign() ? (float)(int64_t)as<Wide>(v)->v : (float)as<Wide>(v)->v));
    return box((double)(float)NUMARG(v, "f32"));
  }>("f32");
  native<+[](V v) { return box(is(v, K::Wide) ? (double)(uint32_t)as<Wide>(v)->v : toInt32(NUMARG(v, "u32"), false, false)); }>("u32");
  native<+[](V v) { return box(is(v, K::Wide) ? (double)(int32_t)as<Wide>(v)->v : toInt32(NUMARG(v, "i32"), true, false)); }>("i32");
  native<+[](V v) { return box(is(v, K::Wide) ? (double)(uint32_t)as<Wide>(v)->v : toInt32(NUMARG(v, "u32"), false, true)); }>("u32@wrap");
  native<+[](V v) { return box(is(v, K::Wide) ? (double)(int32_t)as<Wide>(v)->v : toInt32(NUMARG(v, "i32"), true, true)); }>("i32@wrap");
  wideInit();
  native<n_floor>("floor"), native<n_sqrt>("sqrt"), native<newFiber>("fiber");
  native<n_time>("time"), native<n_json>("json"), native<n_parseJson>("parseJson"), native<n_explainCode>("explainCode"), native<+[]() -> V { return box(newStr(canonicalPath(mainFile))); }>("programPath");
  native<n_args>("args"), native<n_listDir>("listDir"); native<n_arity>("arity"), native<n_spreadCall>("call@spread"), native<n_spreadAdd>("spread@add"), native<n_spreadPrint>("spread@print");
  method<+[](V f) { return fiberResume(f, NIL); }>(K::Fiber, S_resume), method<fiberResume>(K::Fiber, S_send);
  method<+[](V f) { return boxb(as<Fiber>(f)->state == FIB_DONE); }>(K::Fiber, S_done);
  method<l_push>(K::List, S_push), method<l_pop>(K::List, S_pop), method<n_len>(K::List, S_len);
  method<n_len>(K::Str, S_len), method<n_len>(K::Map, S_len), method<n_len>(K::Buf, S_len);
  native<n_vec2>("vec2f"), native<n_vec3>("vec3f"), native<n_vec4>("vec4f");
  native<n_vecPut>("vec@put"), native<n_vecPutAt>("vec@putAt");
  native<n_vecFill>("vec@fill");
  native<n_vecOf>("vec@of"), native<n_unpack4x8unorm>("unpack4x8unorm");
  native<n_f32Bits>("f32Bits"), native<n_f32FromBits>("f32FromBits"), native<n_countOneBits>("countOneBits"), native<n_countLeadingZeros>("countLeadingZeros");
  native<n_vec2h>("vec2h"), native<n_vec3h>("vec3h"), native<n_vec4h>("vec4h"), native<n_f16>("f16");
  native<n_f32x8>("f32x8"), native<n_f32x8Load>("f32x8@load"), method<v_sum>(K::Vec, intern("sum"));
  native<n_mat2>("mat2x2f"), native<n_mat3>("mat3x3f"), native<n_mat4>("mat4x4f");
  method<n_len>(K::Mat, S_len);
  method<v_length>(K::Vec, intern("length")), method<v_dot>(K::Vec, intern("dot")), method<v_distance>(K::Vec, intern("distance"));
  method<v_normalize>(K::Vec, intern("normalize")), method<v_cross>(K::Vec, intern("cross")), method<n_len>(K::Vec, S_len);
  gfxInit();
  gpuInit();
  method<m_has>(K::Map, S_has), method<m_remove>(K::Map, S_remove);
  method<+[](V s, V sub) {  // str.has(part): does it contain part?
    if (!is(sub, K::Str)) ERR("@argument has() on a string expects a string, got %s", typeName(sub));
    return boxb(as<Str>(s)->sv().find(as<Str>(sub)->sv()) != std::string_view::npos);
  }>(K::Str, S_has);
  method<s_slice>(K::Str, intern("slice")), method<s_find>(K::Str, intern("find")), method<s_split>(K::Str, intern("split"));
  method<s_trim>(K::Str, intern("trim")), method<l_join>(K::List, intern("join")), method<l_slice>(K::List, intern("slice"));
  native<n_parseNum>("parseNum");
  native<n_char>("char"), method<s_byte>(K::Str, intern("byte"));
  native<+[](V v) { return box(newStr(typeName(v))); }>("typeOf");  // "number", "string", "list", "map", "function", "js value", ...
  // match: is@(value, variant class) tests an arm; match@fail(value, enum) is reached when no arm takes the value
  native<+[](V v, V c) { return boxb(is(v, K::Inst) && is(c, K::Class) && as<Inst>(v)->cls->name == as<Class>(c)->name); }>("is@");
  native<+[](V v, V c) {  // C or a subclass of it, by name as match does: an instance made before a reload is still one
    if (!is(c, K::Class)) ERR("@argument isa(v, C) expects a class as C, got %s", typeName(c));
    if (is(v, K::Inst))
      for (Class* k = as<Inst>(v)->cls; k; k = k->super)
        if (k->name == as<Class>(c)->name) return TRUE_;
    return FALSE_;
  }>("isa");
  native<+[](V v, V e) {
    ERR("@match match on %s got %s, which is not one of its variants", symName(as<Class>(e)->name).c_str(), toStr(v, true).c_str());
    return NIL;
  }>("match@fail");
  fmathInit();
  fuelInit();
  method<+[](V m) { return mapList(m, true); }>(K::Map, S_keys);
  method<+[](V m) { return mapList(m, false); }>(K::Map, S_values);
  testInit();
  sysInit();
  isolatesInit(), bufInit(), freezeInit();
  effectsInit();  // after the natives it marks as operations
}
