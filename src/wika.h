// wika: a tiny class-based language that JIT-compiles straight to arm64 and hot-reloads by patching machine code.
#pragma once
#include <set>
#include <atomic>
#include <bit>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

using V = uint64_t;
using u32 = uint32_t;
// CodeUnit: what machine code is counted in, and what a code address points at: an instruction on arm64 (each is 4
// bytes), a byte on x86_64. (In wasm a code address is a function-table slot, never dereferenced.)
#if __x86_64__
using CodeUnit = uint8_t;
constexpr const char* MACHINE = "x86_64";
constexpr size_t STUB_UNITS = 8;  // a stub, one branch (and the deopt branch that ends a guarded tier-2 body):
constexpr int ARG_REGS = 6;       // x86_64's jmp rel32 padded to 8 bytes, which one aligned store rewrites
#else
using CodeUnit = u32;
constexpr const char* MACHINE = "arm64";
constexpr size_t STUB_UNITS = 1;
constexpr int ARG_REGS = 8;  // the arguments a call passes in registers (System V's six on x86_64); the rest, the window
#endif
// --asm: the command that assembles base.s (the listing) and disassembles it
inline std::string disassembleCmd(const std::string& base) {
#if __APPLE__
  return std::string("clang -c -arch ") + MACHINE + " " + base + ".s -o " + base + ".o && otool -tV " + base + ".o | tail -n +2";
#else
  return std::string("clang -c --target=") + MACHINE + "-linux-gnu " + base + ".s -o " + base + ".o && objdump -d --no-show-raw-insn " + base + ".o | tail -n +7";
#endif
}
#ifdef __wasm__
constexpr bool WASM = true;  // the WebAssembly build (wasm.cpp, gen_wasm.h)
#else
constexpr bool WASM = false;
#endif
// ONE_THREAD: the plain wasm build (wika.wasm), where isolates take turns on the one thread. The threads build
// (wika-mt.wasm: wasm32-wasip1-threads, -pthread) has threads, one web worker each, over shared memory.
#if __wasm__ && !_REENTRANT
#define ONE_THREAD 1
#else
#define ONE_THREAD 0
#endif
// Isolates run on threads of their own; the little state they share (pages, code, symbols, class layouts) is
// guarded by these. One thread: nothing to guard.
// TLS: per isolate (thread). One thread: plain globals.
#if ONE_THREAD
#define TLS
struct Mutex { void lock() {} void unlock() {} };
inline int locksHeld;  // (no locks: isolates take turns on the one thread only where they switch on purpose)
using RMutex = Mutex;
#else
#define TLS thread_local
#include <pthread.h>
inline thread_local int locksHeld;  // by this thread (not isolate): an isolate holding one must not be switched out
struct Mutex {
  pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  void lock() { pthread_mutex_lock(&m), locksHeld++; }
  void unlock() { locksHeld--, pthread_mutex_unlock(&m); }
};
struct RMutex : Mutex {  // the holder may lock it again
  RMutex() {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a), pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE), pthread_mutex_init(&m, &a);
  }
};
#endif
#if __wasm__ && !ONE_THREAD
// A compile error in wasm longjmps (no C++ exceptions), past destructors: the locks taken since the setjmp are
// released where it lands (unwindLocks), as unwinding would.
struct Locked;
inline thread_local Locked* lockTop;
struct Locked {
  Mutex& m;
  Locked* prev;
  explicit Locked(Mutex& m) : m(m), prev(lockTop) { m.lock(), lockTop = this; }
  ~Locked() { lockTop = prev, m.unlock(); }
};
inline void unwindLocks(Locked* to) {
  while (lockTop != to) { Locked* l = lockTop; lockTop = l->prev, l->m.unlock(); }
}
#else
struct Locked {
  Mutex& m;
  explicit Locked(Mutex& m) : m(m) { m.lock(); }
  ~Locked() { m.unlock(); }
};
#endif
// ISO_LOCAL(var): a TLS variable that is an isolate's state, not its thread's. Isolates take turns on threads
// (isolate.cpp): switching one out swaps every such variable with its saved copy, and a new isolate starts with
// each as it was before main(). TLS that is only the thread's (JIT write mode, locksHeld) isn't registered.
struct IsoLocal {
  size_t off;
  void (*init)(void* dst, const void* from);  // construct a copy
  void (*fini)(void*);
  void (*swap)(void*);  // swap the running thread's variable with this copy
  void* def;            // the value before main()
};
std::vector<IsoLocal>& isoLocals();
size_t isoLocalPlace(size_t size, size_t align);
template <class T> struct IsoLocalOps {
  static void init(void* d, const void* f) {
    if constexpr (std::is_trivially_copyable_v<T>) memcpy(d, f, sizeof(T));
    else new (d) T(*(const T*)f);
  }
  static void fini(void* p) { if constexpr (!std::is_trivially_destructible_v<T>) ((T*)p)->~T(); }
};
template <class T> int isoLocalAdd(void (*swap)(void*), const T& var) {
  void* def = aligned_alloc(alignof(T) < 16 ? 16 : alignof(T), (sizeof(T) + 15) & ~size_t(15));
  IsoLocalOps<T>::init(def, &var);
  isoLocals().push_back({isoLocalPlace(sizeof(T), alignof(T)), IsoLocalOps<T>::init, IsoLocalOps<T>::fini, swap, def});
  return 0;
}
#define ISO_LOCAL(var)                                                                                             \
  [[maybe_unused]] static const int isoLocal_##var = isoLocalAdd<std::remove_reference_t<decltype(var)>>(        \
      +[](void* p) { std::swap(var, *(std::remove_reference_t<decltype(var)>*)p); }, var)
inline std::atomic<int> isolates{1};  // running: with more than one, code no frame of this isolate uses may be another's
struct Run;
// Compiling and the code region it writes (JIT memory, line tables, stubs, the compiler's tables): one isolate at a
// time. Reading code that is running needs no lock: installing new code is one aligned 4-byte store (a stub).
inline RMutex codeMu;

// ---- NaN-boxed values: doubles are themselves; everything else lives in the quiet-NaN space ----
constexpr V QNAN = 0x7ffc000000000000, SIGN = 1ull << 63, PTR = QNAN | SIGN, ADDR = 0xffffffffffff;
constexpr V NIL = QNAN, FALSE_ = QNAN | 1, TRUE_ = QNAN | 2, END = QNAN | 3, ABSENT = QNAN | 4;  // END/ABSENT: internal
inline bool isNum(V v) { return (v & QNAN) != QNAN; }
inline bool isObj(V v) { return (v & PTR) == PTR; }
inline bool truthy(V v) { return (v & ~1ull) != QNAN; }  // nil and false are the only falsy values
inline double num(V v) { return std::bit_cast<double>(v); }
inline V box(double d) { return std::bit_cast<V>(d); }
inline V boxb(bool b) { return b ? TRUE_ : FALSE_; }

// ---- heap objects (no vtables: JIT code reads Inst fields at fixed offsets) ----
enum class K : uint8_t { Str, List, Fn, Class, Inst, Map, Clo, Fiber, Ref, Chan, Task, Buf, Wide, Vec, Mat, Free = 0xff };
// For an Inst, `nslots` and `cid` (its class id) are in the header, so one 64-bit compare of the header checks kind,
// class and slot count together (the field inline cache). The method cache compares `cid` alone.
// Buffers share a reserved class ID because all buffer kinds use the same methods.
// `zero` stays 0 for that compare (mark bits live in the GC's side bitmap, not here).
// typed: bit 0, a list or map that has its element type (types.cpp); FROZEN, a parallel for's copy of a value from
// outside its body, which it may read and not change (touch raises). The inline stores test it along with the kind
// (and the field cache's key holds it), so a store to either goes to its helper. FRESH: a list or map a literal made
// where it meets a type (a call's argument, a typed var's value, a typed fn's result), which nothing else holds yet: a
// check may convert the numbers in it in place (an f32 rounded, a u64 or i64 made one; types.cpp). A store clears it.
struct Obj { K kind; uint8_t typed; uint16_t nslots; u32 cid; };
constexpr u32 BUFFER_METHOD_CLASS = 0x80000000u;
constexpr uint8_t FROZEN = 0x80, FRESH = 0x04;
constexpr uint64_t LIT_FRESH = 1 << 20;  // H_LIST's and H_MAP's count | this: the literal is FRESH
struct Str : Obj {
  static constexpr K KIND = K::Str;
  u32 len, hash;
  char* s() { return (char*)(this + 1); }  // bytes stored inline after the header
  std::string_view sv() { return {s(), len}; }
};
// A list's elements are vals; or, while it holds only true and false (pushed one by one onto an empty list), bits:
// a byte each (0 false, 1 true), vals then empty with no room, so that JIT code's fast paths on vals miss (wika.h's
// LIST_B). v() gives the elements as values, for good: anything but the few operations that know bits (rt.cpp) asks it.
struct List : Obj {
  static constexpr K KIND = K::List;
  std::vector<V> vals;
  uint64_t etype = 0;
  int esite = 0;
  std::vector<uint8_t> bits;
  bool compact() const { return bits.data() != nullptr; }
  size_t size() const { return vals.size() + bits.size(); }
  std::vector<V>& v() { if (compact()) expand(); return vals; }
  void expand() {
    vals.reserve(bits.size() + 1);
    for (uint8_t b : bits) vals.push_back(b ? TRUE_ : FALSE_);
    std::vector<uint8_t>().swap(bits);
  }
};
struct Fn : Obj { static constexpr K KIND = K::Fn; void* code; int arity, name, op = 0, opt = 0; bool rest = false; };  // op: an effect operation (effects.cpp); opt: how many of its last parameters are optional (`b?`); rest: the last is ...xs (counted in arity)
void* padStub(int arity);  // jit.cpp: loads x0.. (and x8 past 8) from vm->padBuf, then jumps to vm->padTo
extern void* boundCode;  // the code of o.m as a value (jit.cpp, wasm.cpp: made at init): a closure over [o, m] calls m with o as self
inline int shapeOf(const Fn* f) { return f->arity | f->opt << 16 | f->rest << 24; }  // as the compiler compares them (Span::shape)
inline void setShape(Fn* f, int s) { f->arity = s & 0xffff, f->opt = s >> 16 & 0xff, f->rest = s >> 24 & 1; }
inline bool arityFits(const Fn* f, int n) { return (f->rest || n <= f->arity) && n >= f->arity - f->rest - f->opt; }  // n arguments (closures, methods: with the first)
inline u32 classCount;
// A class's field layout: field syms, the index being the slot. Every isolate shares it. It only grows, under
// layoutMu, so a field's slot never changes (each isolate's caches stay right) and readers need no lock.
inline Mutex layoutMu;
struct Layout {
  std::atomic<int*> data{nullptr};
  std::atomic<u32> n{0};
  u32 cap = 0;
  u32 size() const { return n.load(std::memory_order_acquire); }
  int find(int s) const {
    u32 k = size();
    const int* d = data.load(std::memory_order_acquire);
    for (u32 i = 0; i < k; i++) if (d[i] == s) return (int)i;
    return -1;
  }
  u32 add(int s) {  // its slot, appending it if new (hold layoutMu). Old arrays are kept: a reader may hold one.
    if (int i = find(s); i >= 0) return (u32)i;
    u32 k = size();
    if (k == cap) {
      int* d = new int[cap = cap ? 2 * cap : 8];
      if (k) memcpy(d, data.load(std::memory_order_relaxed), k * sizeof(int));
      data.store(d, std::memory_order_release);
    }
    data.load(std::memory_order_relaxed)[k] = s;
    n.store(k + 1, std::memory_order_release);
    return k;
  }
};
struct Class : Obj {
  static constexpr K KIND = K::Class;
  // Read by JIT constructors (see reshape): a new instance's header word, the VM offset of the run its
  // size class allocates from, and its cell size.
  uint64_t ihdr = 0;
  u32 irun = 0, isize = 0;
  int64_t name;
  u32 id = ++classCount, initEpoch = 0;
  Fn* init = nullptr;  // find(S_init), cached until the next reload
  Class* super;
  std::vector<std::pair<int, Fn*>> methods;  // few per class, and looked up only on inline-cache misses
  Layout layout;                              // field syms; the index is the slot, shared by all instances
  u32 minSlots = 0;                           // room an instance is made with at least: the fields its methods name
                                              // (so the first, made before the layout has them, keeps its slots inline)
  std::vector<std::pair<int, V>> fields;      // fields declared in the class body (`var hp = 10`) and their defaults
  std::vector<std::pair<int, K>> collectionInits;  // fresh empty lists and maps, installed before init
  struct FieldType { int sym; uint64_t type; int site; };
  std::vector<FieldType> ftypes;              // declared fields with a type (`var hp: num = 10`): checked on every store
  uint8_t sum = 0;  // 1: an enum (`enum Shape { ... }`), 2: one of its variants (Shape.Circle): closed, compared by value
  Fn* find(int s) {
    for (Class* c = this; c; c = c->super)
      for (auto [m, f] : c->methods) if (m == s) return f;
    return nullptr;
  }
  // A class that declares fields, or inherits declared ones, is closed: it has exactly those fields. A field
  // never assigned reads as its default. Open classes (no declarations) get fields by assignment.
  bool closed() { for (Class* c = this; c; c = c->super) if (!c->fields.empty() || c->sum) return true; return false; }
  const FieldType* typed(int s) {
    for (Class* c = this; c; c = c->super)
      for (auto& t : c->ftypes) if (t.sym == s) return &t;
    return nullptr;
  }
  const V* declared(int s) {
    for (Class* c = this; c; c = c->super)
      for (auto& [f, d] : c->fields) if (f == s) return &d;
    return nullptr;
  }
};
// slots point at the inline area sized when constructed, or at a malloc'd one after growth, which sets INST_OUT in
// typed: so its header says which (the optimizing tier's SLOTS of a header checked inline: no load)
constexpr uint8_t INST_OUT = 0x02;
struct Inst : Obj {
  static constexpr K KIND = K::Inst;
  Class* cls;
  V* slots;
  V* inl() { return (V*)(this + 1); }
};
// Entries in insertion order, plus an open-addressing index: entry + 1, 0 empty, ~0u deleted (`used` counts both).
struct Map : Obj {
  static constexpr K KIND = K::Map;
  std::vector<std::pair<V, V>> e;
  std::vector<u32> idx;
  u32 used = 0;
  uint64_t etype = 0;
  int esite = 0;
};
struct Ref : Obj { static constexpr K KIND = K::Ref; u32 id; };  // a JavaScript value wika code holds (wasm)
// A channel or a task, as one isolate sees it: a handle on state every isolate holding it shares (isolate.cpp).
struct Shared;
struct Chan : Obj { static constexpr K KIND = K::Chan; Shared* s; };
struct Task : Obj { static constexpr K KIND = K::Task; Shared* s; };
void sharedFree(Obj*);  // the GC found a channel or task handle dead
// A buffer (buffer.cpp): numbers packed as C and the GPU want them, f64s, f32s, u32s, i32s, u8s (et: 'd', 'f', 'u',
// 'i', 'b'), of fixed length, in memory outside every heap (BufData, refcounted), which an isolate reaches through a
// handle (a Buf, in its heap). p and n are the handle's view of it, which JIT code indexes; a dead handle's are
// null and 0. Its bytes (never moved) are what a `ptr` argument of an extern fn receives.
struct BufData;
struct Buf : Obj {
  static constexpr K KIND = K::Buf;
  char et;
  uint8_t gone;
  bool frozenView;
  size_t n;
  uint8_t* p;
  BufData* s;
  Buf* next;
  Buf** previous;
  size_t lentLength;
  u32 hash;
};
inline size_t bufElem(char et) { return et == 'd' ? 8 : et == 'b' ? 1 : 4; }
const char* bufName(char et);  // "f32s"
V bufGet(const Buf* b, size_t i);  // (i < n)
Buf* newBuf(char et, size_t n);    // zeroed
V borrowHostBytes(uint8_t* bytes, size_t n);  // caller owns the bytes until releaseHostBytes
void releaseHostBytes(V borrowed);           // invalidates the buffer and its views
V bufIndex(V b, V i);              // b[i], and b[i] = v (rt_geti, rt_seti)
V bufStore(V b, V i, V v);
size_t bufLength(V b);             // len(): raises if it was sent
Buf* bufLive(V b);                 // b, if it reaches its numbers here; else raises
uint8_t* bufBytes(V b);            // an extern's ptr argument
void bufFree(Obj*);                // the GC found a handle dead
// Messages retain each view's shape and a reference to its backing allocation.
struct BufRef { BufData* data; size_t offset, length; char et; uint8_t access = 0; uint64_t move = 0; };
BufRef bufTake(Obj*);
void bufSent(Obj*);
V bufGive(BufRef);
V bufElsewhere();
void bufRelease(BufData*);
bool bufEqual(const Buf* a, const Buf* b);
// A parallel for lends views without transferring ownership. Workers can only reach a written view at [i].
BufRef bufView(V);
BufRef bufShare(Obj*, const std::vector<BufRef>& writes);
bool bufParallelCompatible(BufRef a, BufRef b);
V bufLend(BufRef);
inline TLS double parAt;     // the iteration a parallel for's body runs (an isolate's: ISO_LOCAL)
inline TLS bool parBody;     // this isolate runs a parallel for's body
const void* isolateId();  // the running isolate's identity (isolate.cpp)
std::vector<V>* gcBuilding(std::vector<V>*);  // objects being built (GC roots until set back): the old list (isolate.cpp)
void freezeInit();  // freeze, thaw, isFrozen (freeze.cpp)
// A u64 or an i64 (docs/typing.md): its 64 bits exactly, immutable, compared by value (nslots: 0 a u64, 1 an i64). Every
// u64 and i64 plain code holds is one (typeOf "u64", "i64"): where such a type is stored (a typed var, parameter,
// result, field) a number converts to one, whole and in range; their arithmetic makes new ones (wide.cpp).
struct Wide : Obj { static constexpr K KIND = K::Wide; uint64_t v; bool sign() const { return nslots; } };
V newWide(uint64_t v, bool sign);
// Where u64(k) is wanted (sign: i64): v as one, a number whole and in range, or one of the other kind in range; 0
// where v is none such (a check fails)
V toWide(V v, bool sign);
bool wideBits(V v, bool sign, uint64_t* bits);
V wideBinop(V a, V b, int op, bool adapt);  // a or b a Wide (rt_binop: adapt, op | O_W64: a number side converts)
double wideNum(const Wide*);                // the nearest double
std::string wideText(const Wide*);
bool wideEqual(V a, V b);                   // a is a Wide: b the same whole number (a Wide of either kind, a number)
u32 wideHash(const Wide*);                  // as a number of its value hashes, where one holds it exactly
// Vectors are immutable values. Their inline components are f32 words, also able to represent any f16 exactly.
constexpr uint8_t VEC_HALF = 2;
constexpr int F32_LANES = 8;
struct Vec : Obj {
  static constexpr K KIND = K::Vec;
  float c[];
  int n() const { return nslots; }
  bool half() const { return typed & VEC_HALF; }
};
double roundF16(double x);
V newVec(const float* c, int n, bool half = false);
// An immutable square f32 matrix, stored in column-major order.
struct Mat : Obj {
  static constexpr K KIND = K::Mat;
  float c[16];
  int n() const { return nslots; }
  const float* column(int i) const { return c + i * n(); }
};
V newMat(const float* c, int n);
bool matColumns(V v, int n, float* out = nullptr);  // legacy matrix arguments expressed as a list of columns
void matProduct(const float* a, const float* b, float* out, int n, bool leftMat, bool rightMat, bool scalar);
void wideInit();                            // u64(x), i64(x)
struct Clo : Obj { static constexpr K KIND = K::Clo; Fn* fn; u32 n; V* env() { return (V*)(this + 1); } };
// A fiber runs a function on a stack of its own; `yield` switches back to whoever resumed it.
struct Fiber : Obj {
  static constexpr K KIND = K::Fiber;
  V fn, val;  // the function, then the value passed across the last switch
  void* sp;   // saved stack pointer while switched out
  char *stack, *limit;
  uintptr_t* top;
  jmp_buf* err;  // its error handler, while switched out
  void* handler; // its innermost try, while switched out
  Fiber* resumer;
  uint64_t allowed;  // its effect state while switched out (effects.cpp): what it may perform, who narrowed it,
  V hstack;          // and its innermost handler
  u32 who;
  uint64_t inv;      // and its innermost running method of a class with invariants (vm->inv)
  int state, fail, idx;  // fail: an error ended it (its resumer re-raises it); idx: in the live-fiber list
};
enum { FIB_NEW, FIB_SUSPENDED, FIB_RUNNING, FIB_DONE };
// Per isolate (each runs on a thread of its own): TLS, like the rest of an isolate's runtime state.
inline TLS Fiber* fiberCur;          // the running fiber (null: the main stack)
inline TLS void* fiberMainSp;        // the main stack while a fiber runs (for the GC)
inline TLS uintptr_t* fiberMainTop;
void fiberFree(Fiber*);      // release its stack (the platform half: jit.cpp / wasm.cpp, as are the next four)
void fiberStack(Fiber*);     // give a new fiber its stack
void fiberRun(Fiber*, bool start);  // switch to it; returns when it yields or ends
void fiberYield(Fiber*);     // switch from it back to its resumer; returns when it is resumed
[[noreturn]] void restartMain();    // unwind to the driver, which reruns main()
V fiberCall(Fiber*);         // call its function with the first value sent
V newFiber(V fn);
V fiberResume(V f, V v);
V rt_yield(V v);
void sleepFor(double seconds);
double now();  // seconds, monotonic
std::string jsonNumber(double d);  // a finite number as JSON writes it (shortest digits; 1e+21; -0 is 0)
// A list's std::vectors, which JIT code reads and appends to: the elements, then the end and the capacity's end as
// pointers (macOS's libc++) or as counts (wasm's). rtInit checks which. LIST_B: a compact list's bytes (List).
constexpr int LIST_V = offsetof(List, vals), LIST_B = offsetof(List, bits);
constexpr int BUF_ET = offsetof(Buf, et), BUF_N = offsetof(Buf, n), BUF_P = offsetof(Buf, p);
constexpr int VEC_C = offsetof(Vec, c);  // a vector's components (the optimizing tier's VECBASE)
inline uint64_t vecHeader(int n, bool half = false) { return (uint64_t)K::Vec | (uint64_t)n << 16 | (half ? uint64_t(VEC_HALF) << 8 : 0); }
constexpr int LIST_ETYPE = offsetof(List, etype), MAP_ETYPE = offsetof(Map, etype), INST_CLS = offsetof(Inst, cls);
inline bool vecCount;
constexpr int INST_SLOTS = offsetof(Inst, slots), CLO_ENV = sizeof(Clo), CLS_IHDR = offsetof(Class, ihdr), CLS_IRUN = offsetof(Class, irun);

inline Obj* obj(V v) { return (Obj*)(v & ADDR); }
inline V box(Obj* o) { return (V)o | PTR; }
inline bool is(V v, K k) { return isObj(v) && obj(v)->kind == k; }
inline bool isVecOf(V v, int n = 0) { return is(v, K::Vec) && (!n || (int)obj(v)->nslots == n); }  // a vector (of n)
template <class T> T* as(V v) { return (T*)obj(v); }
// Small objects are rounded up to a size class; each 64KB page holds cells of one class. Bigger ones get pages of their own.
inline constexpr u32 sizeClasses[] = {16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 4096, 8192, 16384};
constexpr int NCLS = sizeof sizeClasses / sizeof *sizeClasses;
constexpr int sizeClass(size_t bytes) { int c = 0; while (c < NCLS && sizeClasses[c] < bytes) c++; return c; }  // NCLS: large
void* gcAlloc(size_t bytes);
uint64_t gcAllocations();  // objects the program allocated so far (not counting gcUncounted)
// Each object the running isolate makes, told to the trackers on its heap (innermost first): JIT code's too, as
// they're read off the runs it bumps, so not as each is made but at gcFlushNew (and when a run is retired, as a
// collection does first). collected(): a collection marked what's reachable, gcSurvives says which.
struct GcTrack {
  GcTrack* prev = nullptr;
  virtual void made(Obj* o, size_t bytes) = 0;
  virtual void collected() {}
  virtual ~GcTrack() = default;
};
void gcTrack(GcTrack* t);    // on the running isolate's heap
void gcUntrack(GcTrack* t);  // (what was made before it goes to t first)
void gcFlushNew();
bool gcSurvives(Obj* o);     // in collected()
uint32_t allocKind(Obj* o);  // profile.cpp: its kind, an instance's class or a buffer's element type: as allocKindName says
std::string allocKindName(uint32_t k);  // "list", "P", "f32s"
extern TLS uint64_t gcUncounted;  // objects allocated for contracts' bookkeeping, which `expect allocs` doesn't count
// Heaps: one per isolate, plus the image (never collected), where what compiled code points at is allocated:
// constants, functions, classes. Allocation goes to the image while an ImageScope is alive (compiling, startup).
struct Heap;
Heap* heapNew(Run* runs);  // runs: the isolate's VM block's, which JIT code bumps too
void heapUse(Heap*);       // the current thread's isolate allocates here
void heapFree(Heap*);
struct ImageScope { ImageScope(); ~ImageScope(); ImageScope(const ImageScope&) = delete; };
// Unpublished compiler objects can all be freed together. The compile lock serializes these scopes.
struct ScratchImage {
  Heap *saved, *heap;
  ScratchImage();
  ~ScratchImage();
  ScratchImage(const ScratchImage&) = delete;
};
int imageDepth();
void imageUnwind(int depth);
bool gcWanted();           // wasm: a collection waits for the next safepoint
void gcCollect();
void isolateMark(void (*mark)(V));  // the isolate's own roots kept by the runtime (rt.cpp)
bool gcInImage(Obj*);
bool gcMaybeOld(Obj*);    // false: made since the last collection (txn.cpp: a warm test's own objects)      // compiled code's: shared by every isolate, never collected
// Frozen values (freeze(): freeze.cpp): copies in the frozen heap, which no isolate collects and every isolate reads;
// reference counted (gc.cpp). A FreezeScope sends allocations there and holds its lock: ref() counts one more
// reference on a frozen object (from one being built), hold() has the running isolate hold one.
bool gcFrozen(Obj*);
struct FreezeScope { FreezeScope(); ~FreezeScope(); void ref(Obj*); void hold(Obj*); FreezeScope(const FreezeScope&) = delete; };
void frozenRef(Obj*);      // a message or a shared var holds it
void frozenRelease(Obj*);
void frozenHold(Obj*);     // the running isolate holds it (a message's, decoded)
size_t frozenLive();
// frozenMu held while it lasts (nothing may raise inside): references on frozen values (others are ignored)
struct FrozenLock { FrozenLock(); ~FrozenLock(); void ref(V); void drop(V); void hold(V); FrozenLock(const FrozenLock&) = delete; };
V freezeValue(V);  // freeze(v) (freeze.cpp)
// shared vars (shared.cpp): process-wide cells of frozen values, changed only inside atomic { }
int sharedCell(const std::string& name);  // the cell of a `shared var`, by its qualified name (the same across reloads)
void sharedInit();
bool sharedCommit();  // the outermost atomic block ends: false if another isolate changed what it read (roll back, retry)
void sharedAbort();   // ... or it is rolled back
bool txnInParallel();  // in a parallel for's body (txn.cpp)       // frozen objects alive (tests)
void gcOwn(Obj*);  // o holds malloc'd memory: finalize it when the GC finds it dead
template <class T> T* make(size_t extra = 0) {
  T* o = new (gcAlloc(sizeof(T) + extra)) T();
  o->kind = T::KIND;
  if constexpr (T::KIND == K::Buf) o->cid = BUFFER_METHOD_CLASS;
  if constexpr (T::KIND == K::List || T::KIND == K::Map || T::KIND == K::Class || T::KIND == K::Fiber || T::KIND == K::Ref ||
                T::KIND == K::Chan || T::KIND == K::Task || T::KIND == K::Buf) gcOwn(o);
  return o;
}
void bufInit();  // f64s() .. u8s() and their methods (buffer.cpp)
Str* newStr(std::string_view, std::string_view = {});
void gcInit();
inline TLS uintptr_t* stackTop;

// ---- symbols: keywords are interned first so `sym < NKW` means keyword ----
#define KEYWORDS(X) X(var) X(fn) X(class) X(if) X(else) X(while) X(for) X(in) X(return) X(break) X(continue) \
  X(true) X(false) X(nil) X(self) X(super) X(import) X(extern) X(yield) X(try) X(catch) X(throw)
#define SYM_ENUM(k) K_##k,
#define SYM_STR(k) #k,
#define EXTRA_SYMS(X) X(init) X(main) X(push) X(pop) X(len) X(has) X(remove) X(keys) X(values) X(reload) X(resume) X(send) X(done) X(as) X(test) X(expect) X(throws) X(prints) X(pub) X(override) X(atomic) X(effect) X(handle) X(with) X(requires) X(ensures) X(invariant) X(old) X(result) X(allocs) X(grows) X(like) X(todo) X(spawn) X(type) X(enum) X(match) X(parallel) X(shared)
#define SYM_S(k) S_##k,
enum { KEYWORDS(SYM_ENUM) NKW, S_FIRST = NKW - 1, EXTRA_SYMS(SYM_S) };
int intern(std::string_view);
int symFind(std::string_view);  // -1: not interned (the host asking for a name must not add one: tools/wasm-reloc)
const std::string& symName(int);

// ---- the VM block pinned in x28; JIT code reaches helpers and globals with one ldr ----
enum Helper { H_POLL, H_STACK, H_BINOP, H_GETF, H_SETF, H_GETI, H_SETI, H_PREP, H_LIST, H_ITER, H_NUMCHK, H_UNDEF,
              H_MAP, H_CLOSURE, H_STALE, H_ECHO, H_FFI, H_YIELD, H_HOT, H_THROW, H_CAPSET, H_TXUNWIND, H_TYPECHK, H_EFFECT, H_INVENTER, H_PRINTARGS, H_FORMAT, H_FUEL, H_BUDGET, H_OSR, H_FILL, H_STRESS, H_DEOPT,
              H_WIDE, H_WDIV, H_VEC2, H_VEC3, H_VEC4, H_GPUMATH, H_SUM32, H_VEC8, H_GPUTEX, H_GPUDERIV, H_GPUSYNC, H_GPUVALUE,
              H_STACK_ONLY, H_PROFIN, H_PROFOUT, H_PROFTO, H_NEWINST, H_PROFLINE, H_BUFVEC2, H_BUFVEC3, H_BUFVEC4, H_BUFFERLOOP, NH };
V rt_gpumath(V a, V b, V c, V op);
V rt_gpuTexture(V* args, uint64_t op);
V rt_gpuDerivative(V* args, uint64_t op);
V rt_gpuSync(V* args, uint64_t op);
V rt_gpuValue(V* args, uint64_t type);
struct FormatSpec {
  static constexpr uint16_t noPrecision = UINT16_MAX, maxPrecision = 1000;
  enum { Sign = 1, Zero = 2, Group = 4 };
  uint16_t width = 0, precision = noPrecision;
  char fill = ' ', align = 0, type = 0;
  uint8_t flags = 0;
};
static_assert(sizeof(FormatSpec) == sizeof(V));
enum Op { O_ADD, O_SUB, O_MUL, O_DIV, O_MOD, O_EQ, O_NE, O_LT, O_LE, O_GT, O_GE, O_BAND, O_BOR, O_BXOR, O_SHL, O_SHR };
// An operator on a u32 or i32 the compiler knows (op | one of these): in rt_binop, every tier (it wraps; see rt.cpp)
constexpr int O_U32 = 32, O_I32 = 64, O_F32 = 96;  // (O_F32: an f32's, rounded to the nearest f32)
// A u64's or i64's (op | O_W64: the compiler knew one side is one): a number on the other side converts to its kind
// (whole and in range, else [type]). Without it, a u64 meeting a number raises: an untyped value adapts only where the
// compiler knows what it meets, so a local proved a number by an operator (proveOperands) stays one.
constexpr int O_W64 = 128;
constexpr int O_F16 = 256;
constexpr int O_SITE_SHIFT = 9;  // inline cache number above the operator and its type
constexpr int VEC_UPDATE_STRICT = 1 << 8;
inline int vecUpdateMode(int op, bool strict) { return (op + 1) | (strict ? VEC_UPDATE_STRICT : 0); }
inline int vecUpdateOp(int mode) { return (mode & ~VEC_UPDATE_STRICT) - 1; }
constexpr int MAXG = 1 << 16;
// Per-site inline cache. key: the receiver's header word (methods compare only its class id); val: slot or code.
struct alignas(16) IC { uint64_t key; uint64_t val; };
constexpr int MAXIC = 1 << 19;
// The free cells allocation is bumping through, per size class: JIT code allocates with cur += size while
// cur + size <= end. runs[NCLS] stays empty (0, 0): constructors of instances too big for a class point at it.
struct Run { uintptr_t cur, end; };
// handler: the innermost active `try` (a record in its JIT frame: prev, sp, fp, x26, handler pc, txn at entry).
// txn: how many transactions are open (see txn.cpp); JIT code reads it (arm64: at +4).
// allowed, who, hstack: the effects code may perform now, the declaration that narrowed them, the innermost
// handler (effects.cpp). Functions that declare effects read and write the first two; try records save all three,
// and inv: the innermost running method of a class with invariants, as a record in its frame (rt_inventer).
// invObj: an instance an outside store just changed, whose invariants the store site then checks (rt_setf).
// fuel: the steps left (fuel.cpp): every loop back-edge and function entry takes one, and below zero raises. budgets:
// how many budget() calls are open; it shares a word with who, so try records save both and a catch puts back both.
#ifdef __wasm__  // limit, then poll: one i64 load at &limit tests both on a function's entry (gen_wasm.h)
// epoch: &pollEpoch, for the optimizing tier's code (whose builds may differ from this one: a patch)
struct VM { void* limit; u32 poll; void* handler; u32 txn; Run runs[NCLS + 1]; void* helpers[NH]; uint64_t allowed; V hstack; u32 who, budgets; uint64_t inv; V invObj; int64_t fuel; V globals[MAXG]; IC ics[MAXIC]; u32* epoch; };
#else
// osr, osrBuf: on-stack replacement (compile.cpp tierUpSampled): the code a tier-1 loop's safepoint jumps to (then 0),
// and the values its stub carries over from the tier-1 frame, which the optimized code's entry reads.
constexpr int OSRMAX = 64;
// epoch: &pollEpoch (the optimizing tier's epoch checks: one load from x28, not an address built)
struct VM { u32 poll, txn; void* limit; void* handler; Run runs[NCLS + 1]; void* helpers[NH]; uint64_t allowed; V hstack; u32 who, budgets; uint64_t inv; V invObj; int64_t fuel; u32* epoch; V globals[MAXG]; IC ics[MAXIC]; void* osr; V osrBuf[OSRMAX]; void* padTo; V padBuf[64]; };  // pad*: a call that leaves optional parameters out (rt_prep, padStub)
#endif
// The running isolate's VM block (JIT code has it in x28). Each isolate has its own: its globals, inline caches,
// allocation runs and handler chain. vmNew makes one for a new isolate (helpers set, caches empty, globals nil).
inline TLS VM* vm;
VM* vmNew();
void threadInit();  // a new isolate's thread: its stack bounds (stackTop, vm->limit)
#if __wasm__
void vmSwitched();       // vm changed: JIT code reaches it through a wasm global the host holds
void codeSync();         // threads: this thread's function table catches up with the code others compiled
void ctxGone(void* ctx);  // a context switched away from for the last time: the host drops its suspended stack
// Run body(ctx), catching a wika error (a wasm exception, which C++ can't catch: the host's try_call does): true if
// one was raised, with the value raised in *err and (trace) its frames.
bool catchWika(void (*body)(void*), void* ctx, V* err, std::string* trace);
#else
inline void vmSwitched() {}  // (JIT code has it in x28, loaded on entry)
inline void codeSync() {}
inline void ctxGone(void*) {}
#endif
void ctxSwap(void** save, void* to);           // save this context's registers and sp in *save, resume `to`
void* ctxFrame(uintptr_t* top, void (*entry)());  // a context on a fresh stack that starts by calling entry
void vmFree(VM*);
void eachVM(void (*f)(VM*, void*), void* ctx);  // every isolate's (under the runtime lock)
constexpr int ROFF(int c) { return 24 + 16 * c; }  // first, so ldp reaches every run from x28
constexpr int HOFF(int h) { return ROFF(NCLS + 1) + 8 * h; }
constexpr int EOFF = HOFF(NH);  // vm->allowed; vm->hstack at +8, vm->who at +16, vm->inv at +24, vm->invObj at +32
constexpr int FOFF = EOFF + 40;  // vm->fuel
#if __wasm__
constexpr int GOFF(int g) { return EOFF + 48 + 8 * g; }
#else
constexpr int POFF = EOFF + 48;  // vm->epoch
constexpr int GOFF(int g) { return EOFF + 56 + 8 * g; }
#endif
constexpr u32 VM_HANDLER = 16;
constexpr u32 IOFF(int i) { return (GOFF(MAXG) + 15) / 16 * 16 + 16 * i; }
constexpr u32 OSROFF = IOFF(MAXIC);  // (native) vm->osr; vm->osrBuf just after it
constexpr u32 PADOFF = OSROFF + 8 + 8 * 64;  // (native) vm->padTo; vm->padBuf just after it
uint8_t valueShape(V v);  // 1 a number, 2..4 an f32s of that many, 15 anything else (arithmetic feedback)
void noteShape(uint8_t* s, int which, V v);  // operand which's nibble in s: v's shape (15 once it was two)
uint8_t arithShapes(int ic);  // an arithmetic site's operand shapes, as rt_binop noted them in its cache's byte
bool fieldDefault(int ic, uint64_t header, V* out);  // the default a field read there returned for instances with that header
uint8_t fieldSaw(int ic);  // what a field read's slow path has seen there: 1 an instance, 2 a map, 4 a vector, 8 else
int newIC(bool set = false);  // set: a field store's, which must miss while a transaction is open
std::vector<IC> polyIC(int i);  // the (header, val) pairs a polymorphic cache has held (2 to 4), or none
int vecSlot(uint64_t key, u32 slot);  // a class's slot (its instances' header, the slot) declared a vector of n: n, else 0
void discardICs(int first);  // an unpublished compile's slots, under codeMu
extern u32 icEpoch;  // bumped whenever method tables may have changed
void clearICs();
void icLogReset();  // the warm test runner: empty the caches filled since the last call (all, the first time)
void reshape(Class*);  // after its layout grew: what JIT constructors allocate for it

struct Global { int slot = -1, cell = -1; char kind = 'v'; CodeUnit* stub = nullptr; Obj* o = nullptr; bool inited = false; uint64_t type = 0; int typeSite = -1; };  // kind: v f c n(ative); type: a var's declared type
extern std::deque<Global> globals;  // by symbol (slot -1: not declared); a deque, so references survive growth
extern std::vector<V> consts;       // GC roots forever
Global& global(int sym);
Global* findGlobal(int sym);
Global* fnNamed(int sym);
template <class C> auto& growAt(C& v, size_t i) { return v.size() <= i ? v.resize(i + 1), v[i] : v[i]; }  // v[i], growing v to fit

// ---- the runtime state that compiling writes (tools/wasm-reloc) ----
// One walk per table, which saves it as bytes or loads it from them, so that a server that has the sources can
// send a client that has none what a compile changed. Two instances that compiled the same things must save the
// same bytes, whatever their programs did meanwhile. A section's name comes first, so a difference can be named.
// State holds an address as where it is in its area: the image (in the heap's region) or a static arena (cells,
// extern records), which sit elsewhere in another build, or with a heap that starts elsewhere (addrOut: the area in
// bits 40-42, then the offset; anything else as it is). Loading puts it back where that area is here (addrIn). So
// the state is the same wherever an instance's areas are, and a patch's delta of it applies (tools/wasm-reloc).
uint64_t addrOut(uintptr_t a);
uintptr_t addrIn(uint64_t a);
uint64_t bitsOut(uintptr_t a);  // natively, a native's C++ function as which native it is (patch.cpp); else a
uintptr_t bitsIn(uint64_t a);
inline V valOut(V v) { return isObj(v) ? (v & ~ADDR) | addrOut(v & ADDR) : v; }
inline V valIn(V v) { return isObj(v) ? (v & ~ADDR) | addrIn(v & ADDR) : v; }
struct StateIO {
  bool loading = false;
  std::vector<uint8_t> b;
  size_t at = 0;
  template <class T> void raw(T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (loading) memcpy(&v, b.data() + at, sizeof v), at += sizeof v;
    else b.insert(b.end(), (const uint8_t*)&v, (const uint8_t*)&v + sizeof v);
  }
  template <class T> void raw(T*& p) { uint64_t a = loading ? 0 : addrOut((uintptr_t)p); raw(a); if (loading) p = (T*)addrIn(a); }  // (addrOut)
  // a pointer that is no address in an area: a slot (wasm), or natively a C++ function's (bitsOut)
  template <class T> void bits(T& v) { uint64_t u = loading ? 0 : bitsOut((uintptr_t)v); raw(u); if (loading) v = (T)bitsIn(u); }
  void val(V& v) { V a = loading ? 0 : valOut(v); raw(a); if (loading) v = valIn(a); }  // a value, which may point into the image
  void vals(std::vector<V>& v) { each(v, [&](V& x) { val(x); }); }
  template <class A, class B> void raw(std::pair<A, B>& p) { raw(p.first), raw(p.second); }
  template <class T> void put(T v) { raw(v); }  // save only
  void str(std::string& s) {
    u32 n = (u32)s.size();
    raw(n);
    if (loading) s.assign((const char*)b.data() + at, n), at += n;
    else b.insert(b.end(), s.begin(), s.end());
  }
  template <class T, class F> void each(std::vector<T>& v, F f) {
    u32 n = (u32)v.size();
    raw(n);
    if (loading) v.resize(n);
    for (auto& x : v) f(x);
  }
  template <class T> void pods(std::vector<T>& v) { each(v, [&](T& x) { raw(x); }); }
  void bytes(std::vector<uint8_t>& v) {
    u32 n = (u32)v.size();
    raw(n);
    if (loading) v.assign(b.begin() + at, b.begin() + at + n), at += n;
    else b.insert(b.end(), v.begin(), v.end());
  }
  void section(const char* name);  // (save: written, with where it starts; load: checked)
  std::vector<std::pair<std::string, size_t>> sections;
};
[[noreturn]] void stateFail(const std::string& what);  // a client's state isn't the one the patch was made from
void symbolsState(StateIO&), globalsState(StateIO&), imageState(StateIO&), typesState(StateIO&),
    effectsState(StateIO&), expectsState(StateIO&), propsState(StateIO&), sharedState(StateIO&), gpuState(StateIO&);

// ---- JIT ----
#if __wasm__  // (Word: what a Code is built of)
using Word = uint8_t;
#else
using Word = CodeUnit;
#endif
// A function the optimizing tier inlined into a body: its frame, for stack traces. A line in Code::lines at or past
// 1 << 24 is inlined code's: (site + 1) << 24 | its line in that function; callLine is the caller's (inlined too, maybe).
struct InlineSite { std::string name, file; int callLine; };
constexpr int INL_SHIFT = 24;
struct Code { std::vector<Word> c; std::vector<std::pair<int, void*>> rel; std::vector<std::pair<int, int>> lines; std::string name, file;
             std::vector<uint8_t> wlocals, relKind; std::vector<std::pair<int, uint8_t>> hints; std::vector<InlineSite> inl;  // wasm: extra locals, rel kinds, branch hints
             std::vector<std::pair<int, int>> osrAt; };  // OSR code: each loop's way in (Loop::ord, where: natively, its stub)
CodeUnit* jitInstall(Code&);
struct JitBatch { JitBatch(); ~JitBatch(); };  // hold code writable across many writes; one icache flush at the end
void jitRetire(CodeUnit* body);     // body was replaced; free it once no frame returns into it
void jitCollect();
void jitReserve(size_t bytes);  // before rtInit: the JIT region's size (WIKA_JIT_MB overrides; at most 128 MB)
extern void (*jitFull)();       // called when it's full, before giving up
void jitForked();  // in a child after fork(): put this thread's view of JIT memory back in execute mode
size_t jitLive();  // bytes of machine code currently allocated
size_t jitRoom();  // how many more bodies the next install can take (the interpreter's trampolines), else SIZE_MAX
void jitShiftLines(CodeUnit* body, int delta);
CodeUnit* newStub();
uintptr_t codeIn(uintptr_t);  // a client applying a patch: its code address (wasm: table slot) for the server's
void discardStub(CodeUnit*);  // a stub whose code was never published
void patchStub(CodeUnit* stub, void* target);
CodeUnit* staleThunk(int sym);
void tierUp(void* tier, u32 numArgs);  // compile a hot function again (numArgs: which arguments were numbers)
CodeUnit* tierOSR(void* tier, int loop);    // wasm: the optimized code a tier-1 frame in that loop carries on in, or nullptr
void tierUpSampled(void* ra);          // a loop in the tier-1 code at ra was running when the sampler ticked
CodeUnit* codeStartOf(void* pc);            // the compiled code holding pc (codeMu held)
struct CodeFrame { const std::string *name, *file; int line; };
int codeFrames(uintptr_t pc, CodeFrame* out, int max);  // the wika frames at instruction pc, innermost first (codeMu held)
bool inJitCode(uintptr_t p);
enum { PASS_COUNTS, PASS_SAMPLES, PASS_WALL, PASS_TIME };
bool profileWants(const std::string& name);  // compile: does this function get profile hooks
void profileTime(const std::string& names);  // --pass time: the functions to time ("f,Class.m")
std::string stateFingerprint();  // the program's state by content (profile.cpp)
extern int profilePass;  // -1: not profiling
bool profileStart(int pass, double every);  // before the program compiles; false: not on this platform
// What a sampled thread is doing besides running code (--pass samples tells them apart): set for a scope.
enum { ACT_RUN, ACT_COMPILE, ACT_GC };
uint8_t* profileActivitySlot();  // this thread's, or null (not sampled)
double profileBegin(uint8_t what);  // an activity's start (now()), or -1: not profiling, or already in one of its kind
void profileEnd(uint8_t what, const char* name, double t0);  // its event for the frame it ended in (profileEvent)
// what is timed too, when profiling: a collection, a compile (name: what, "reload" for a reload's), as an event
struct ProfActivity {
  uint8_t* a;
  uint8_t old = 0, what;
  double t0;
  const char* name = nullptr;  // (a literal, or a name kept until the scope ends)
  explicit ProfActivity(uint8_t what, const char* name = nullptr, bool timed = true)
      : a(profileActivitySlot()), what(what), t0(timed && profilePass >= 0 ? profileBegin(what) : -1), name(name) {
    if (a) old = *a, *a = what;
  }
  ~ProfActivity() {
    if (a) *a = old;
    if (t0 >= 0) profileEnd(what, name, t0);
  }
};
// an event of the frame it happens in (kind: gc, compile, reload, pipeline, ...; name: what): a slow frame's record
// lists them (wika --profile's hitch records). Lock-free; past 16384 in a run, dropped.
void profileEvent(const char* kind, const char* name, double us);
void profileFrame();    // a frame ended (present(), frameMark()): the profile's per-frame series
void profileNote(const std::string& json);  // profile.cpp: a record of the profile's (when profiling)
int profileCounter(const char* name);  // profile.cpp: a per-frame counter of the profile's, -1 when not profiling
void profileAdd(int id, int64_t n);
// add n to counter name (a literal) when profiling: its id found once
#define PROFILE_COUNT(name, n) \
  do { \
    if (profilePass >= 0) { static int id_ = profileCounter(name); profileAdd(id_, (int64_t)(n)); } \
  } while (0)
// a gpu fn's runs on the CPU (gpu_eval.cpp), for the profile: invocations; of those, run in a gang of lanes, the nodes
// it evaluated, its lanes then and those live (laneFill: how much of the gang divergence leaves working); nodes it
// evaluated a lane at a time; gathers (an index into a table or local list that varies across the lanes); and
// invocations run one at a time (a workgroup that meets at barriers or subgroup operations, larger than a gang)
struct GpuStats { std::atomic<uint64_t> invocations{0}, nodes{0}, slots{0}, live{0}, byLane{0}, gathers{0}, alone{0}; };
GpuStats* profileGpu(const void* unit, const std::string& file, const std::string& name, int line);  // null unless profiling
void profileThread();  // a thread that runs isolates: the sampler samples it (wika --profile --pass samples)
// Code a server compiled (tools/wasm-reloc) names its tiers by the server's address: a client that has no such tier
// (wika-run.wasm, or wika.wasm applying patches) tells its host (tierElsewhere, wika.js opts.hot), whose server compiles
// it (tierUpFor, wika_tier_up: 1 if it did; 0 for anything not its tier, since a client sent it) into a patch.
void tierElsewhere(void* tier, u32 numArgs);
u32 tierUpFor(void* tier, u32 numArgs);
extern bool verbose;
extern bool noTier;  // no tier 2: no code compiled while the program runs (a Cloudflare Worker can't compile any)
void tierDeopt(void* tier, uint64_t code, V v, V);  // optimized code resumed its generic copy at a tick, or a check of v failed (compile.cpp)
void icPreset(int ic, uint64_t val);  // an inline cache's word (a hot counter's), in every isolate
extern std::set<std::string> seedNames;  // wika --warm run.prof: the functions the profiled run took to tier 2
std::string tierRecords();  // {"type":"tier","name"} for each function that went to tier 2 (a profile's)
unsigned tierCalls();       // the calls that take a function to tier 2 (hotCalls), or 0 where there's no tier 2
bool seedProfile(const std::string& path);
extern u32 hotAt;     // calls before a function tiers up (compile.h HOT; wika_init's flag 32 makes it 2, for tests)
extern bool optWasm, osrWasm;  // osrWasm: and OSR (flag 64 turns it off: wika.js opts.osr = false, WIKA_NO_OSR in web/run.mjs); optWasm: tiering tries the optimizing tier first (wika_init's flag 16: wika.js sets it unless opts.opt is false; natively it is on unless WIKA_OPT=0)
// an extern fn. sig/ret: d(ouble) i(nt) l(ong) p(ointer) s(tring) v(oid); stub: set for a module this build doesn't load
// (a js module natively): calling it raises this ([host]) instead
struct Ext { void* fn; int n, sym; char ret, sig[8]; const char* stub; };
CodeUnit* ffiThunk(void* fn, const std::string& sig, char ret, int sym, const std::string& stub = "");  // code calling C function fn (see extern)
[[noreturn]] void ffiStub(Ext* e);  // raises e->stub
CodeUnit* ffiCode(Ext*);            // the platform's thunk for it
char ffiCheck(Ext*, int i, V v);  // argument i's type letter; raises if v does not fit it
V vmCall(void* code, std::initializer_list<V> args = {});
V vmEnter(void* code, V* args);  // args: 8 values
extern std::string* asmListing;
extern bool inferEffectsWanted;  // wika map: the compile works out what each function does (Compiled::effects)

struct TestCase { std::string name, file, pending; int line = 0; void* code = nullptr; uint64_t hash = 0; int index = 0; };  // a `test "name" { }` block
// (hash: of its source, name included: wika test --changed)
// An interface file: the `pub` declarations of a file outside any package, or a package's surface (its root file's,
// and those it re-exports), with the package's name and version.
struct ApiUnit { std::string file, api, label; std::vector<std::string> parts; std::string pkg, version; };
// What a function that declares no effects was found to do (wika map): the effects its code and the functions it calls
// perform, the parameters it calls (what they do, it does), whether it calls a value it can't follow, and what it may
// do through a method call whose receiver's class isn't known (via: the methods' names).
struct FnEffects {
  std::string file, name;
  int line = 0;
  std::vector<std::string> does, params;
  bool unknown = false;
  std::vector<std::string> may, via;  // what it may do besides, through calls of these method names on values of unknown class
};
// A function's deep hash: of its text and the text of every function it may call, followed as wika map --effects
// follows calls (a method call: each class's method of that name it may reach). open: it (or a function it reaches)
// calls a value it can't follow or a parameter, so code the hash doesn't cover may run too. Numbers measured for it hold while its deep hash does.
struct FnDeep { std::string file, name; int line = 0, end = 0; std::string hash, deep; bool open = false; };  // hash: wika map's
// wika map --gpu: a top-level function as the GPU would take it. kind 0: a gpu fn; 1: a plain fn the GPU could run as
// it is (its untyped numbers as f32s); 2: one it couldn't, for why (at whyFile:whyLine). exact (kinds 0 and 1):
// gpuExactness's, for why exactWhy (at exactFile:exactLine).
struct GpuFit {
  std::string file, name;
  int line = 0, kind = 0;
  std::string why, whyFile;
  int whyLine = 0, exact = 0;
  std::string exactWhy, exactFile;
  int exactLine = 0;
};
extern bool gpuFitWanted;  // wika map --gpu
// wika --replay log --profile out --evidence f: each call of the plain fn f also runs as the gpu fn it could be (in f32,
// gpu_eval.cpp), its result beside f's; evidenceAs 1: the f32 result in place of f's (a run to see where the state parts)
extern std::string evidenceName;
extern int evidenceAs;
// wika --replay log --profile out --ablate f: f's body begins `if ablate@in() { return ablate@keep(f(args)) }` (ablateAs
// 0: each result kept) or `if ablate@in() { return ablate@next() }` (1: f doesn't run, the kept results come back in
// order): two runs of the replay, the time f's work costs the second doesn't (profile.cpp)
extern std::string ablateName;
extern int ablateAs;
// wika --profile out --causal f: f's body begins `if causal@in() { return causal@out(f(args)) }`, timing each call; with
// causalSpeedup s, every other thread is held up s times as long (as Coz does), so the program runs as it would if f
// were s faster, measured at its frames (profile.cpp)
extern std::string causalName;
extern double causalSpeedup;
void causalWoke();  // an isolate woken by another: it was waiting, so it owes no delay for that time
void causalPay();   // where an isolate's work reaches others (frames, channels, its end): first, the delay it owes
std::string ablateDump();                // the results kept (ablateAs 0), as text
bool ablateLoad(const std::string& s);   // and back (ablateAs 1)
void profileEvidence(double r64, double r32);  // profile.cpp: a call's two results
double profileSlowestFrame();  // the slowest frame's ms so far (0: none)
void recordDrop();  // --record's log not kept (wika --keep-if-slower: nothing slow happened)
bool mapProfile(const std::string& path);  // wika map --profile run.prof: each function's counts beside it (api.cpp)
struct Compiled {
  void* chunk = nullptr;
  bool mainChanged = false;
  std::string log;
  std::vector<std::string> files;
  std::vector<std::pair<std::string, std::string>> sources;  // each file compiled and its text
  std::vector<TestCase> tests;
  std::vector<int> rerun;    // -w: the tests to run after this reload (it changed them, or code they may call)
  std::vector<int> newVars;  // top-level vars it initialized for the first time
  std::vector<ApiUnit> apis;  // the interface files its sources have
  std::vector<std::string> packages;  // directories of the packages it uses (wika map)
  std::vector<FnEffects> effects;     // what each function that declares no effects does (wika map)
  std::vector<FnDeep> deep;           // each named function's deep hash (wika map, wika --profile)
  std::vector<GpuFit> gpuFit;         // wika map --gpu: each top-level function as the GPU would take it
};
struct CompileError : std::runtime_error {  // atEnd: the source ended too early (the REPL reads more)
  bool atEnd;
  CompileError(const std::string& m, bool end) : std::runtime_error(m), atEnd(end) {}
};
// tests: compile `test` blocks into Compiled::tests (otherwise they are skipped)
Compiled compile(const std::string& path, bool reload, bool echo, const std::string* text = nullptr, bool tests = false);
// Natively (patch.cpp): a compile as a patch, which a wika built from the same sources runs without them. Making one:
// patchLayout before rtInit, patchBegin after it, then compile and patchSave. patchRun: all of running one, or a
// chain of them (file: a directory, wika --publish's; argv: to start again, for a new chain).
void patchLayout();
void patchBegin();
bool patchSave(const std::string& file, Compiled& c);
int patchRun(const std::string& file, char** argv);
std::string sourcesHash();  // the sources of the code running now: 16 hex digits (of each path and text), then each path, a line each
bool guardCompile(void (*f)(void*), void* ctx, std::string* err = nullptr, bool* atEnd = nullptr);  // f(ctx); false if it failed with a compile error (*err)
// Undo a failed reload's transaction and restore the previous code.
void rollbackReload(const std::vector<int>& newVars);
bool revertReload(const std::vector<int>& newVars, std::string* err);  // its code half: compile the previous sources again
[[noreturn]] void compileFail(const std::string& msg, bool atEnd);  // natively throws CompileError; in wasm, longjmps
bool readFile(const std::string& path, std::string& out);
bool saveFile(const std::string& path, const std::string* text);  // null text: remove the file
bool listDir(const std::string& path, std::vector<std::string>& out);  // a directory's entries, sorted (false: not one)
extern std::vector<std::string> programArgs;  // what follows the program's file on the command line: args()
std::string canonicalPath(const std::string& path);
std::string exePath();
template <class Stat> const auto& statModified(const Stat& st) {  // a struct stat's st_mtim, as a timespec
#if __APPLE__
  return st.st_mtimespec;
#else
  return st.st_mtim;
#endif
}  // the running binary's file, links resolved ("" if unknown; native only)
// wika test runs tests one after another in a warm process, each in a transaction that is always rolled back. Before
// anything a rollback can't undo (io other than print and reads, isolates, channels, fibers, shared vars, freezing,
// timing), a test there stops (testBail: to the runner, past any try) and runs again in a process of its own.
inline jmp_buf* testBailJmp;
#if __wasm__
inline void testBail() {}  // (tests share one process there, in order)
#else
inline void testBail() { if (testBailJmp) longjmp(*testBailJmp, 3); }
#endif
#if !__wasm__
extern bool deferTestLibraries, hasTestLibraries;
uint64_t& rngState();  // random()'s generator (effects.cpp): the warm runner puts it back after each test
void traceWarm(bool start);
bool traceNames(const char* name);  // (testcache.cpp) does any code compiled name the top-level name?
void sysPreload();  // (sys.cpp) libcurl, and so the Objective-C runtime, loaded now  // (testcache.cpp) start: keep the trace the top level left; else: put it back
extern void (*enterNativeTest)();  // from a clean test child, exec before the first foreign call or host I/O
#endif
void* externLookup(const std::string& lib, const std::string& name, const char** err);  // an extern's function
void rtInit();
void platformInit();  // the JIT or wasm half of rtInit (jit.cpp / wasm.cpp)
// Builtins. native<f>("name") registers a C++ function V f(V...); method<f>(kind, sym) one taking the receiver first.
// In wasm every callable takes its arguments as a window in memory, so f is wrapped to that form.
template <class R, class... A> constexpr int nargs(R (*)(A...)) { return sizeof...(A); }
void* wikaAdapter(void* cpp);  // wasm: an adapter giving a V f(V* window) the wika calling convention
template <auto f> void* callable() {
#if __wasm__
  return wikaAdapter((void*)+[](V* w) -> V { return [&]<size_t... I>(std::index_sequence<I...>) { return f(w[I]...); }(std::make_index_sequence<nargs(f)>{}); });
#else
  return (void*)f;
#endif
}
void native(const char* name, void* f, int arity);
bool replayStart(const char* path, bool record);  // replay.cpp: wika --record / --replay log (native)
void replayBegin(const std::string& log, bool record);  // the same with the log's text (wasm hosts)
std::string replayLog();
void fuelInit();   // fuel.cpp: steps, budget(n, f)
extern bool stepsOn;  // compile step counting into code when a program uses it, or the host asks
u32 budgetDepth();
// profile.cpp: wika --profile (natively; wika_init's flag 128 in wasm). With profOn, code counts its calls, loop
// iterations and allocations per function, and nothing tiers up.
extern bool profOn;
void profileInit();
u32 profileEntry(const std::string& file, const std::string& name, int line, int end, const std::string& hash);
void profileSpan(u32 id, int end, const std::string& hash);
uint64_t* profileIters(u32 id);  // the word each back-edge of the function adds 1 to
std::string profileReport();     // JSON lines: a header, then each function that ran
std::string lineHash(std::string_view src, int line, int end);
extern bool mapShowsEffects;  // wika map --effects: what each function does (without it, inference only for deep hashes)
void profileDeep(const std::vector<FnDeep>& deep);  // after a compile: the deep hashes of the functions it compiled  // wika map's "hash": FNV-1a over lines line..end
void budgetUnwind(u32 depth);
u32 budgetFiberEnter();
void budgetFiberLeave(u32 outer);
void budgetYieldCheck();
void fmathInit();  // fmath.cpp: sin, cos, exp, log, pow, ... that give the same bits on every platform
void method(K k, int sym, void* f, int arity, int optional = 0);
// wasm: rt_prep writes the parameters a call leaves out into its window, past the values the call put there, and the
// frame must hold them (frames grow down: slots past it are its caller's). A call site's window has prepRoom(values)
// slots (values: the callee or receiver and the arguments), which rt_prep is told (n's high half: see padded).
// padWide: the most any function with optional or ...rest parameters wants, of those compiled or declared so far.
constexpr int PREP_ROOM = 8;
inline int padWide = PREP_ROOM;
inline void padWiden(int slots) { if (slots > padWide) padWide = slots; }
inline int prepRoom(int values) { return std::max(values, padWide); }
bool builtinMethod(K k, int sym);   // does a k (list, str, ...) have the method sym
std::string builtinMethods(K k);    // its methods, for messages
std::string memberHint(K k, const std::string& name, bool call, const std::string& x);  // "; use x.len() ..." or ""
// (JIT code passes a builtin's arguments in registers: as many as the machine has for them)
template <auto f> void native(const char* name) { static_assert(WASM || nargs(f) <= ARG_REGS); native(name, callable<f>(), nargs(f)); }
template <auto f> void method(K k, int sym, int optional = 0) {
  static_assert(WASM || nargs(f) <= ARG_REGS);
  method(k, sym, callable<f>(), nargs(f), optional);
}
void gpuInit();  // wgsl(f): a gpu fn's translation (wgsl.cpp)
void gfxInit(), gfxPump();  // window, drawing, input (gfx.cpp)
std::string toStr(V, bool quote = false);
V variantField(Inst* in, int sym);  // an enum variant's field (nil if unset)
const char* typeName(V);
extern void (*pollHook)();
// Counts safepoints that may have run code (a reload, a typed line, a patch): optimized code assumes what it checked
// before a safepoint still holds after one that didn't (lower_a64.h, C_POLL).
extern u32 pollEpoch;
inline TLS jmp_buf* errJmp;
inline TLS std::string* outSink;  // when set, print() appends here instead of writing to stdout (a test's output)
inline TLS std::string* errSink;  // when set, an uncaught error's message and trace go here instead of to stderr
inline TLS V* errValue;           // when set, an uncaught error's value goes here, and its trace to *errSink
void traceAdd(const std::string& frames);  // frames to print after the next uncaught error's own (a failed join)
std::string codeWhere(void* ra);  // "f (file.wika:12)" for a return address in JIT code, or ""
#if __wasm__
std::string hereWhere();  // the innermost wika frame running, as codeWhere gives it (wasm has no return addresses)
int hostCores();           // the threads the host can run at once (navigator.hardwareConcurrency)
#endif
void emitOut(std::string_view line);  // print(): to outSink (locked: an isolate's workers share it) or stdout

// ---- isolates and channels (isolate.cpp): spawn, join, channel(n), copying sends ----
void isolatesInit();
void isolateRoot();          // this thread runs a program (main, a test run, one of --isolates N): its isolates' root
std::string isolatesFinish(bool failed);  // the root's program ended: wait for the isolates it started (stopping them
                                          // if it failed); what went wrong among them (a deadlock, an unjoined failure)
void isolatesMark(void (*mark)(V));
bool isolateCancelled();     // ... because its task was cancelled (t.cancel())
bool isolateStopped();       // this isolate was asked to stop (rt_poll raises)
void isolateYield();         // rt_poll: its turn on a pool thread is up (vm->poll bit 8), so others may run
void isolatePoint();         // a seeded program may switch isolates here (each channel operation, print)
// Scheduling: 0, the default, runs a program's isolates on a pool of threads, in parallel. A seed runs them all on
// the root's thread, switching at channel operations by a generator seeded with it, so a run replays exactly
// (wika test, which defaults to seed 1, and --seed n).
inline uint64_t isolateSeed;
inline int isolateThreads;  // the pool's size (--threads n; 0: cores())
void isolateExitPoint();     // (wasm threads) at a poll: end the process, if another thread asked (isolatesExit)
void isolatesExit(int code);
bool isolateMainThread();    // (wasm threads)
std::string isolateSeedNote();  // a failed test's: the seed that replays it, if its isolates were scheduled by one
// Hot reload across isolates (main.cpp's hotReload, on the root): stop the program's other isolates at safe points
// (false: there are none), copy compiled functions and classes into their globals, have each run the new top level
// and reload() in a transaction of its own ("" or the first failure), then let each commit or roll back, and go on.
bool isolatesStop();
void isolatesSync();
std::string isolatesParts(void* chunk, void* hook);
void isolatesVerdict(bool commit);
void isolateReloadPoint();  // rt_poll: vm->poll bit 16
void isolateNudge();        // a watcher thread: a root waiting on a channel or a task runs its pollHook now
V chanNext(V ch, void* ra);  // for v in ch: the next value received, or END once it is closed and drained
void txnAfter(void (*run)(void*), void (*drop)(void*), void* p);  // when the outermost transaction commits (else drop)

// ---- tests (test.cpp): `expect` sites, and the runner behind `wika test` ----
struct ExpectSite { std::string file, text, left, right; int line = 0, op = -1; bool throws = false; std::string contract; };  // op < 0: truthiness
// contract: a spec's clause (requires/ensures/invariant), checked inline; contract@fail(site, left, right) raises naming who broke it
int expectSite(ExpectSite);  // its number, passed to the expect@ native
// A spec turned into a property test (wika test): what prop@gen generates and prop@shrink shrinks. A function's
// arguments: types[0] (names[0]: the function). A class's: [init's arguments (types[0]), calls], each call
// [method i, its arguments (types[i + 1])] (names[0]: the class, then the methods). discard: how an error that
// says the generated input broke a requires starts.
// nums: the numbers written in what is under test (and each ±1), which random inputs draw on, so a boundary like
// `grams <= 500` gets tried. shape (a function's): how its arguments are made from the generated values, in order: a
// value ("", 0) takes the next one; a class (name, n) is built by its init from the next n arguments.
struct PropSite { std::string file, text, discard; int line = 0, expect = -1; bool cls = false; std::vector<std::string> names; std::vector<std::vector<uint64_t>> types; std::vector<double> nums; std::vector<std::pair<std::string, int>> shape; };
int propSite(PropSite);
void testInit();
// The strings and headers are borrowed from the request value.
struct FetchRequest { std::string_view url, method = "GET", body; Map* headers = nullptr; double timeout = 60, idleTimeout = 0; };  // idleTimeout 0: none
std::string_view strViewArg(V, const char* fn, const char* what);
std::string_view bytesViewArg(V, const char* fn, const char* what);  // a str or a u8s
double numArg(V, const char* fn, const char* what);
FetchRequest fetchRequest(V, const char* fn);
bool httpCall(const std::string& method, const std::string& url, const std::string& body,  // native: one request
              const std::vector<std::pair<std::string, std::string>>& headers, long& status, std::string& out, std::string& err);
void traceShared(const std::string& at);  // wika test: the shared cache of passes (--cache dir|url), "" for none
int traceSharedHits();                    // tests it cached
void sysInit();  // fetch, exec, files, env (Wasm has fetch and fetchAll through its host)
void gcRegion(size_t bytes);  // the heap's size, before the runtime starts (wasm reserves it all: a Worker has 128 MB)
V binopValue(V a, V b, int op);  // a op b, as the language computes it (raises on bad operands)
struct TestRun { bool json = false; std::string filter; double timeout = 10; int isolates = 0, shard = 0, shards = 0; bool changed = false; };
bool testChosen(const TestRun& o, const TestCase& t);  // --filter and --shard i/n: (index: its place in the run)
void retestBegin();  // -w: the tests a reload may affect (Compiled::rerun), and how they went
void retestResult(const TestCase& t, int st, const std::string& err);  // st: 0 ran, 1 threw, 3 left to wika test
void retestEnd();
extern std::string mainFile;  // the program's file: run() finds relative files next to it
void mapPut(Map*, std::string_view key, V v);
void mapSet(Map*, V key, V v);
std::string* outBase();  // where print() goes outside any `expect prints { }` capture (an isolate's workers print there)
struct ProcResult { int code = 0; std::string out, err; bool timedOut = false; };
// Run this wika executable with args, then file (or a temporary file holding *source); false if it could not start.
int reap(int pid, std::vector<std::pair<int, std::string*>> pipes, double timeout, bool& timedOut,
         const std::atomic<bool>* cancel = nullptr);  // native only; cancel: kill the process once it's set
// A background call (`spawn fetch(req)`: docs/isolates.md, "Background calls"): the builtin's work, on a thread of
// its own. bgJob checks and copies the arguments (raising as the builtin would) and returns nullptr for a builtin
// that has no background form (or in a build without threads: the call runs at spawn).
struct BgJob {
  std::atomic<bool> cancel{false};
  virtual ~BgJob() = default;
  virtual void work() = 0;  // on its thread: C++ data only, no wika values
  virtual V result() = 0;   // on the joiner's isolate: what the builtin returns
  virtual void stop() {}    // cancel was just set: end work() early if waiting would take long
};
BgJob* bgJob(const std::string& name, const V* args);
bool replayActive();      // wika --record / --replay: background calls run at spawn, so the log has them in order
// spawn of a builtin operation: true if a handler answered (out: its result); else checks the call is allowed here
int effSpawnOp(Fn* f, V* args, int n, V* out, void* ra);
// run(): wika (args, the file or a temporary one holding source, programArgs) with env added to this program's
// environment, in cwd, input as its stdin
struct RunSpec {
  std::vector<std::string> args, programArgs;
  std::vector<std::pair<std::string, std::string>> env;
  std::string file, source, cwd, input;
  bool hasSource = false, hasInput = false;
  double timeout = 10;
  bool extras() const { return !programArgs.empty() || !env.empty() || !cwd.empty() || hasInput; }
};
bool runProcess(const RunSpec&, ProcResult&);
void testsBegin(const TestRun&);
void* testStart(const TestCase&);                         // the code to call, or null (pending or filtered out: reported)
void testFinish(const TestCase&, bool errored, const std::string& err);  // after a call: err = message + trace
std::string testReport(const TestCase&, bool errored, const std::string& err, char& code, const std::string* output = nullptr);  // testFinish's two halves:
void testRecord(char code, const std::string& text);                                         // (an isolated test's child reports)
int testsEnd();
void testsBatched(bool on);  // reports written as they come, flushed only when the runner waits (and when off)
void reportCompileError(const std::string& msg);          // wika test: in the chosen format
void reportTopError(const std::string& msg);
// ---- wika test --changed (testcache.cpp): what each test used, so one whose inputs are unchanged need not run ----
// While tracing (wika test, natively), each function body's entry sets its owner's mark (lambdas set their enclosing
// function's), rt_prep records the method lookups it resolves, and effPrep notes io, clock and random. The compiler
// defines the hashes a trace is checked against: "f:" functions and methods, "v:" top-level vars, "t:" each file's
// other top-level code, and classes (their fields, superclass and invariants).
inline bool traceOn;
inline bool watchTests;  // -w: a file's test blocks compile too, and a save reruns those it may affect (Compiled::rerun)
uint64_t* traceMark(const std::string& owner);        // the word a body of owner sets on entry (stable)
void traceRef(const std::string& owner, int sym);     // owner's code names top-level sym ("<top>": top-level code)
void traceLookup(int64_t cls, int sym);               // a call resolved method sym on an instance of class cls
void traceImpure();                                   // something ran whose result the world can change
void traceCalled(int fn);                             // a call to top-level function fn failed before entering it
void traceDefine(const std::string& item, uint64_t hash);
void traceClass(const std::string& cls, const std::string& super, uint64_t shape);
void traceMethod(const std::string& q, const std::string& cls);
std::string traceTestRefs(uint64_t testHash);         // the owner a test body's references are recorded under
void traceBegin(const TestRun&);                      // testsBegin
int testsToRun(const std::vector<TestCase>&);         // after compiling: how many tests run (--changed: 0 skips the top level)
bool traceCached(const TestCase&);                    // testStart: its cached pass still holds (--changed)
void traceStart(const TestCase&);                     // testStart: it is about to run
std::string traceReport(const TestCase&);             // its process's trace, for the report (empty elsewhere)
void traceResult(char code, const std::string& trace);  // the report came back
void traceEnd();                                      // testsEnd: write the cache
// ---- transactions (txn.cpp): atomic { } and hot reloads ----
void txnInit();
void txnBegin();
void txnBeginTest();       // a warm test's (main.cpp): what it made itself isn't saved, and it always rolls back
void txnCommit();
void txnAbort();                // roll back the innermost
void txnUnwind(u32 depth);      // roll back until depth are open
void txnTouch(Obj*);            // o is about to change: save it, unless the innermost transaction has already
void touchSlow(Obj*);          // (raises for a FROZEN o)
inline void touch(Obj* o) { if (vm->txn || (o->typed & FROZEN)) touchSlow(o); }
bool txnOpenIn(Fiber*);         // does f have a transaction open? (it may not yield)
bool txnAtomic();               // is an atomic block open? (io can't be undone there)
void txnMark(void (*mark)(V));  // GC roots: what rollbacks would put back
inline TLS bool txnPollLater;      // a reload or typed line waits for the transactions to end
int globalCount();              // global slots in use

// ---- contracts: a class's invariants compile to a hidden method inv@(who); calling it on anything without one
// returns the receiver (rt_prep) ----
int invariantSym();
constexpr uint64_t SETF_OUTSIDE = 1ull << 40;  // with a field's symbol (rt_setf): the store is not on self

// ---- types (types.cpp): optional annotations, checked at run time where they are written ----
// A type is a kind, TY_OPT if nil is allowed too (`str?`), and for a class its symbol (bits 8..).
// TY_EXT: a compound type, its TypeDesc's index in bits 8..; TY_NAMED: a `type Name = ...`, its symbol in bits 8...
enum : uint64_t { TY_ANY = 1, TY_NUM, TY_STR, TY_BOOL, TY_LIST, TY_MAP, TY_FN, TY_CLS, TY_EXT, TY_NAMED, TY_BUF, TY_OPT = 16 };  // TY_BUF: its element type in bits 8..
constexpr uint64_t tyClass(int sym) { return TY_CLS | uint64_t(sym) << 8; }
// A compound type: k is 'u' (a union of alts), 'l' (a literal: str s, num n, or the value v: true false nil),
// 's' (a shape: fields, each name's type; other keys are allowed), 'L' (list<elem>), 'M' (map<key, elem>).
struct TypeDesc {
  char k = 0, lit = 0;  // lit: 's' str, 'n' num, 'v' value
  std::vector<uint64_t> alts;
  std::string s;
  double n = 0;
  V v = 0;
  std::vector<std::pair<int, uint64_t>> fields;
  uint64_t key = 0, elem = 0;
};
uint64_t typeIntern(const std::string& text, TypeDesc d);  // one code per distinct type text
std::string typeText(uint64_t t);                          // a type as written, from its code
const TypeDesc* typeDesc(uint64_t t);                     // its description, if t is compound (after ? and names)
uint64_t typeResolve(uint64_t t);
inline char wholeType(uint64_t t) {  // u32 'w', i32 'j', u64 'Q', i64 'J' (not optional, not by a name); else 0
  const TypeDesc* d = (t & 15) == TY_EXT && !(t & TY_OPT) ? typeDesc(t) : nullptr;
  return d && (d->k == 'w' || d->k == 'j' || d->k == 'Q' || d->k == 'J') ? d->k : 0;
}
inline bool convertingType(uint64_t t) {  // a check can give another value (typeConvert)
  t = typeResolve(t) & ~TY_OPT;
  if ((t & 15) == TY_BUF && (t >> 16 & 255)) return true;
  const TypeDesc* d = typeDesc(t);
  return d && (d->k == 'g' || d->k == 'h' || d->k == 'Q' || d->k == 'J' || d->k == 'X');
}
inline bool f32Type(uint64_t t) {  // f32 (not optional, not by a name): a number, rounded to the nearest f32 where it is stored
  const TypeDesc* d = (t & 15) == TY_EXT && !(t & TY_OPT) ? typeDesc(t) : nullptr;
  return d && d->k == 'g';
}
inline bool f16Type(uint64_t t) {
  const TypeDesc* d = (t & 15) == TY_EXT && !(t & TY_OPT) ? typeDesc(t) : nullptr;
  return d && d->k == 'h';
}
// A check of type t that compiled code makes inline (not optional): a buffer of these numbers, any length (et >= 0), or
// a list or map that passed t before and keeps it (byte of flags 1, its etype at off: types.cpp's accepts). kind 0:
// none such (the helper). Where the inline check fails, the helper decides.
// Or an instance of the class itself (cls: the Class, which a reload keeps, changing it in place; a subclass's
// instance asks the helper).
struct ObjCheck { int kind = 0, et = -1, off = 0; uint64_t etype = 0; uintptr_t cls = 0; };
inline ObjCheck objCheck(uint64_t t) {
  uint64_t r = typeResolve(t);
  if (r & TY_OPT) return {};
  if ((r & 15) == TY_CLS)
    if (Global* g = findGlobal(int(r >> 8)); g && g->kind == 'c' && g->o && g->o->kind == K::Class) return {(int)K::Inst, -1, 0, 0, (uintptr_t)g->o};
  if ((r & 15) == TY_BUF && !(r >> 16 & 255)) return {(int)K::Buf, int(r >> 8 & 255)};
  if (const TypeDesc* d = (r & 15) == TY_EXT ? typeDesc(r) : nullptr; d && (d->k == 'L' || d->k == 'M'))
    return {int(d->k == 'L' ? K::List : K::Map), -1, d->k == 'L' ? LIST_ETYPE : MAP_ETYPE, r};
  return {};
}                          // a named type's definition (TY_OPT kept); else t
V* mapField(Map* m, int sym);                               // m's value under the key named sym, if any (rt.cpp)
bool fieldOf(V o, int sym, V* out, bool* method);          // o's field or key named sym, or its method (rt.cpp)
bool typeAccepts(uint64_t type, V v, int site = -1);  // site: a check at run time, which gives the lists and maps it passes their element type
// v, which passed type t, as t stores it: an f32 rounded to the nearest f32, a u64 or i64 made a Wide (a number, or the
// other kind's); else v itself
V typeConvert(uint64_t t, V v);
V typeWrite(Obj* o, V key, V v, void* ra);  // a store into a list or map that has its element type: v as it stores it
int typeSite(const std::string& what, const std::string& type);  // what a check names when it fails: its number
const std::string& typeSiteWhat(int site);                        // ... and back: "argument 'n' of half()"
[[noreturn]] void typeFail(int site, V v, void* ra, uint64_t type = 0);  // type: to say which part failed
void typesInit();

// ---- effects (effects.cpp): declared effect sets (`fn f() ! io, clock`), checked at run time, and handlers ----
// vm->allowed holds the effects code may perform now in its low 44 bits (all set: unchecked) and, above them, a
// level that each narrowing (a declared function, an atomic block) raises by one. vm->who names the narrowing.
constexpr int EFF_LEVEL = 44;
constexpr uint64_t EFF_IO = 1, EFF_CLOCK = 2, EFF_RANDOM = 4, EFF_YIELD = 8, EFF_SPAWN = 16, EFF_CHAN = 32, EFF_BITS = (1ull << EFF_LEVEL) - 1;
constexpr int EFF_BUILTIN = 6;  // io, clock, random, yield, spawn, chan: user effects get the bits after them
constexpr u32 WHO_ATOMIC = ~0u;  // vm->who inside an atomic block (it takes io away)
constexpr u32 WHO_PARALLEL = ~0u - 1;  // in a parallel for's body (no effects)
enum { OP_YIELD = 1, OP_EXTERN = 2 };  // operations with fixed ids; builtins and user effects' get theirs at startup / compile time
int effSite(const std::string& fn, uint64_t mask, const std::string& text);  // a declaring function: what errors name
uint64_t effBit(int sym, int* probe = nullptr);  // 0: too many effects; probe tracks provisional bits without reserving them
int effOpId(const std::string& qualified);    // "Log.log" -> its operation id, kept for good
Fn* effOpFn(int op);                          // the Fn a perform calls (rt_prep resolves it, see effPrep)
struct EffOpDef { int op, arity; std::vector<uint64_t> ptypes; uint64_t rtype; std::vector<int> psites; int rsite; };
void effDefine(int sym, const std::string& name, const std::vector<EffOpDef>& ops);  // at commit: an `effect` and its operations
int effOpArity(int op);                       // -1: not an operation
uint64_t effOpEffect(int op);
const std::string& effOpName(int op);
int effBuiltinOp(int sym);                    // print, clock, ...: the builtin's operation id, else 0
void* effPrep(Fn* f, V* w, uint64_t n);       // rt_prep, calling an operation: a handler, the builtin, or an error
V effYield(V v, bool* handled);               // `yield`: a handler's answer (handled), else checks it may yield
struct EffState { uint64_t allowed; V hstack; u32 who; uint64_t inv = 0; };
EffState effSave();
void effLoad(const EffState&);
u32 effEnter();             // a driver runs code (top level, main, REPL line, reload): unchecked, no handlers
void effLeave(u32 depth);   // and back
void effMark(void (*mark)(V));
void effRequire(uint64_t effect, const char* what, void* ra);  // raises unless this code may perform it (no handlers)
void effectsInit();

// ---- packages (pkg.cpp): a directory with a wika.pkg manifest ----
struct ForeignMod { std::string kind, name, target; int line; bool main = false; };  // kind: js, wasm or c; target: its file or library;
// main: (js) its functions run on the host's main thread (a page's: the DOM), whichever thread calls them
struct PackageDep { std::string name, dir; int line; };
struct Package {
  std::string dir, manifest, name, version, root;  // root: the file whose pub names are the package's interface
  std::vector<PackageDep> deps;
  std::vector<ForeignMod> mods;
  const ForeignMod* module(const std::string& name, bool native) const;  // the one for this target, else any, else null
};
extern std::vector<std::string> modulesPending;  // wasm: modules ("js:/path") a compile waits for the host to load
const Package* packageOf(const std::string& file);  // the nearest wika.pkg at or above the file's directory, or null
const Package* packageAt(const std::string& dir);   // dir's own wika.pkg, or null
void packagesReset();                               // each compile reads the manifests again
bool parseVersion(const std::string& v, int out[3]);
// The standard library: packages in stdRoot (std/ beside build/, or $WIKA_STD), imported as "std/<name>" with no dep.
extern std::string stdRoot;
bool inStd(const std::string& path);

// ---- public interfaces (api.cpp): `pub` declarations, kept in .api files ----
struct ApiIssue {
  std::string file, api, status;           // status: "missing" (no .api yet), "changed", "stale" (nothing is pub
                                           // now), "breaking" (declarations went or a contract was strengthened, and the version did not move)
  std::vector<std::string> removed, added;  // declarations, one per line
  std::string want;                         // the .api text it should have
  std::string version, needs;               // breaking: the version, and the least it must become
};
std::string interfaceOf(const std::string& path, const std::string& text);  // "" if it declares nothing pub
std::string apiPath(const std::string& file);                               // geom.wika -> geom.api
std::vector<ApiIssue> checkInterfaces(const Compiled&);
int reportInterfaces(const std::vector<ApiIssue>&, bool json, const std::string& program);  // wika test; the number
int writeInterfaces(const Compiled&, const std::string& program);                           // wika api; the number
// wika map: query is names (packages, files, declarations; parts and globs too); budget is in tokens (0: no limit)
int printMap(const Compiled&, bool pubOnly, bool json, const std::string& query, const std::string& program, long budget);
// The token scan shared by wika map, wika api and the language server.
struct Decl {
  std::string kind, name, sig, owner, mod;
  bool pub;
  int line, end;
  std::string doc;
  std::vector<std::string> clauses;
  size_t start, stop, nameAt;  // byte offsets into the original source
  std::string alias;           // explicit import alias
};
std::vector<Decl> declsOf(const std::string& text);

// ---- values crossing into JavaScript (jsval.cpp): JSON text, lists and maps copied; a function wika code passes
// is pinned (an id JavaScript calls it by); a JavaScript value that is not data comes back as a Ref (by its id) ----
std::string quoteJson(std::string_view s, bool shortTab = false);
std::string toJs(V v, bool references = true);                // raises for what can't cross (an instance, a map with non-string keys, ...)
V fromJs(const std::string& json, bool references = true);
V jsRef(u32 id);                      // JavaScript value id's Ref: what an extern's any argument or result crosses as, unencoded
V jsPinned(int id);                   // the function pinned as id (nil if none)
int jsPin(V f);                       // pin f for JavaScript: its id
void jsUnpin(int id);                 // JavaScript dropped it
void jsMark(void (*mark)(V));         // GC roots: what JavaScript holds, and what fromJs is building
void refFree(Ref*);                   // the GC found a Ref dead: JavaScript may let the value go
extern void (*refRelease)(u32 id);    // the host's side of that (wasm)

[[noreturn]] void throwValue(V v, void* ra);  // to the innermost try, else report it (ra: where, for the trace)
[[noreturn]] void rtError(void* ra, const char* fmt, ...);
// set on a thread that runs no wika code (gpuDispatch's workers): rtError calls it with the error's code (or null) and
// text, in place of raising; it must not return (it throws)
extern TLS void (*rtErrorTrap)(const char* code, const char* msg);
#if __wasm__
#define RA() nullptr  // wasm traces come from the engine's stack, not return addresses
#else
#define RA() __builtin_return_address(0)
#endif
#define ERR(...) rtError(RA(), __VA_ARGS__)
// Error codes (errors.cpp): a format string may start with @ and a code, then a space; takeCode strips it and returns the code.
const char* takeCode(const char*& fmt);
void noteRaised(V msg, const std::string& text, const char* code);  // rtError: this message value carries this code
const char* raisedCode(V v);          // the code of a runtime error's message value, or null (a value the program threw)
std::string errorLine(V v);           // its text, then " [code]" if it has one
std::string splitCode(std::string& line);  // takes a trailing " [code]" off a message line: the code, or ""
const char* codeRule(std::string_view code);  // errors.cpp: a code's rule, its fix ("": no such code)
const char* codeFix(std::string_view code);
int explain(const char* code);        // wika explain [code]
std::string errorExplanation(std::string_view code);

// ---- arm64 encoders (checked against the system assembler) ----
namespace a64 {
constexpr u32 SP = 31, EQ = 0, NE = 1, HS = 2, LO = 3, MI = 4, PL = 5, VS = 6, VC = 7, HI = 8, LS = 9, GE = 10, LT = 11, GT = 12, LE = 13;
constexpr u32 ldr(u32 t, u32 n, u32 off) { return 0xf9400000 | (off / 8) << 10 | n << 5 | t; }
constexpr u32 str(u32 t, u32 n, u32 off) { return 0xf9000000 | (off / 8) << 10 | n << 5 | t; }
constexpr u32 ldrw(u32 t, u32 n, u32 off) { return 0xb9400000 | (off / 4) << 10 | n << 5 | t; }
constexpr u32 ldrb(u32 t, u32 n) { return 0x39400000 | n << 5 | t; }
constexpr u32 ldrh(u32 t, u32 n) { return 0x79400000 | n << 5 | t; }
constexpr u32 ldrbo(u32 t, u32 n, u32 off) { return 0x39400000 | off << 10 | n << 5 | t; }  // ldrb t, [n, #off]
constexpr u32 ldrsreg(u32 t, u32 n, u32 m) { return 0xbc607800 | m << 16 | n << 5 | t; }  // ldr s<t>, [n, m, lsl #2]
constexpr u32 strsreg(u32 t, u32 n, u32 m) { return 0xbc207800 | m << 16 | n << 5 | t; }  // str s<t>, [n, m, lsl #2]
constexpr u32 fcvtds(u32 d, u32 n) { return 0x1e22c000 | n << 5 | d; }  // d<d> = (double) s<n>
constexpr u32 fcvtsd(u32 d, u32 n) { return 0x1e624000 | n << 5 | d; }  // s<d> = (float) d<n>
constexpr u32 ldrreg(u32 t, u32 n, u32 m) { return 0xf8607800 | m << 16 | n << 5 | t; }  // ldr t, [n, m, lsl #3]
constexpr u32 strreg(u32 t, u32 n, u32 m) { return 0xf8207800 | m << 16 | n << 5 | t; }
constexpr u32 strregw(u32 t, u32 n, u32 m) { return 0xf8205800 | m << 16 | n << 5 | t; }  // str t, [n, w(m), uxtw #3]
constexpr u32 tbz32(u32 t, u32 skip) { return 0xb6000000 | skip << 5 | t; }  // tbz x<t>, #32
constexpr u32 tbz33(u32 t, u32 skip) { return 0xb6080000 | skip << 5 | t; }  // tbz x<t>, #33              // tbz t, #32, +skip instructions
constexpr u32 strpost(u32 t, u32 n, u32 imm) { return 0xf8000400 | (imm & 0x1ff) << 12 | n << 5 | t; }  // str t, [n], #imm
constexpr u32 addxw(u32 d, u32 n, u32 m) { return 0x8b204000 | m << 16 | n << 5 | d; }                 // add d, n, w(m), uxtw
constexpr u32 addlsr(u32 d, u32 n, u32 m, u32 sh) { return 0x8b400000 | m << 16 | sh << 10 | n << 5 | d; }  // add d, n, m, lsr #sh
constexpr u32 orrptr(u32 d, u32 n) { return 0xb24e3400 | n << 5 | d; }                                 // orr d, n, #PTR
constexpr u32 stp_off(u32 a, u32 b, u32 n, int off) { return 0xa9000000 | u32((off / 8) & 0x7f) << 15 | b << 10 | n << 5 | a; }
constexpr u32 ldp_off(u32 a, u32 b, u32 n, int off) { return 0xa9400000 | u32((off / 8) & 0x7f) << 15 | b << 10 | n << 5 | a; }
constexpr u32 mov(u32 d, u32 m) { return 0xaa0003e0 | m << 16 | d; }
constexpr u32 addi(u32 d, u32 n, u32 imm) { return 0x91000000 | imm << 10 | n << 5 | d; }
constexpr u32 addhi(u32 d, u32 n, u32 imm) { return 0x91400000 | imm << 10 | n << 5 | d; }  // add d, n, #imm, lsl #12
constexpr u32 subi(u32 d, u32 n, u32 imm) { return 0xd1000000 | imm << 10 | n << 5 | d; }
constexpr u32 addsi(u32 d, u32 n, u32 imm) { return 0xb1000000 | imm << 10 | n << 5 | d; }  // adds, setting flags
constexpr u32 subsi(u32 d, u32 n, u32 imm) { return 0xf1000000 | imm << 10 | n << 5 | d; }  // subs, setting flags
constexpr u32 subhi(u32 d, u32 n, u32 imm) { return 0xd1400000 | imm << 10 | n << 5 | d; }
constexpr u32 movz(u32 d, u32 imm, u32 hw) { return 0xd2800000 | hw << 21 | imm << 5 | d; }
constexpr u32 movk(u32 d, u32 imm, u32 hw) { return 0xf2800000 | hw << 21 | imm << 5 | d; }
constexpr u32 stp_pre(u32 a, u32 b) { return 0xa9bf0000 | b << 10 | SP << 5 | a; }   // stp a, b, [sp, #-16]!
constexpr u32 ldp_post(u32 a, u32 b) { return 0xa8c10000 | b << 10 | SP << 5 | a; }  // ldp a, b, [sp], #16
constexpr u32 ADR = 0x10000000;  // adr x, label (patched like a conditional branch)
constexpr u32 blr(u32 n) { return 0xd63f0000 | n << 5; }
constexpr u32 br(u32 n) { return 0xd61f0000 | n << 5; }
constexpr u32 RET = 0xd65f03c0, B = 0x14000000, BL = 0x94000000, BRK = 0xd4200000, NOP = 0xd503201f;
constexpr u32 bcond(u32 c) { return 0x54000000 | c; }
constexpr u32 cbzw(u32 t) { return 0x34000000 | t; }
constexpr u32 cbzx(u32 t) { return 0xb4000000 | t; }
constexpr u32 cbnzx(u32 t) { return 0xb5000000 | t; }
constexpr u32 tbzhi(u32 t, u32 bit) { return 0xb6000000 | (bit - 32) << 19 | t; }  // tbz t, #bit (32..63)
constexpr u32 cmp(u32 n, u32 m) { return 0xeb00001f | m << 16 | n << 5; }
constexpr u32 cmpw(u32 n, u32 m) { return 0x6b00001f | m << 16 | n << 5; }
constexpr u32 cmpi(u32 n, u32 imm) { return 0xf100001f | imm << 10 | n << 5; }
constexpr u32 cmpwi(u32 n, u32 imm) { return 0x7100001f | imm << 10 | n << 5; }
constexpr u32 cmpsp(u32 m) { return 0xeb2063ff | m << 16; }
constexpr u32 andnot1(u32 d, u32 n) { return 0x927ff800 | n << 5 | d; }  // and d, n, #~1
constexpr u32 andaddr(u32 d, u32 n) { return 0x9240bc00 | n << 5 | d; } // and d, n, #0xffffffffffff
constexpr u32 strw(u32 t, u32 n, u32 off) { return 0xb9000000 | (off / 4) << 10 | n << 5 | t; }
constexpr u32 bicsz(u32 n, u32 m) { return 0xea20001f | m << 16 | n << 5; }                      // bics xzr, n, m (n & ~m)
constexpr u32 asri(u32 d, u32 n, u32 sh) { return 0x9340fc00 | sh << 16 | n << 5 | d; }          // asr d, n, #sh
constexpr u32 lsri(u32 d, u32 n, u32 sh) { return 0xd340fc00 | sh << 16 | n << 5 | d; }          // lsr d, n, #sh
constexpr u32 orrlsl(u32 d, u32 n, u32 m, u32 sh) { return 0xaa000000 | m << 16 | sh << 10 | n << 5 | d; }  // orr d, n, m, lsl #sh
constexpr u32 mvn(u32 d, u32 m) { return 0xaa2003e0 | m << 16 | d; }
constexpr u32 tstq(u32 n) { return 0xf24e301f | n << 5; }    // tst n, #QNAN
constexpr u32 tstptr(u32 n) { return 0xf24e341f | n << 5; }  // tst n, #PTR
constexpr u32 cinc(u32 d, u32 n, u32 c) { return 0x9a800400 | n << 16 | (c ^ 1) << 12 | n << 5 | d; }
constexpr u32 fmovdx(u32 d, u32 n) { return 0x9e670000 | n << 5 | d; }
constexpr u32 fmovxd(u32 d, u32 n) { return 0x9e660000 | n << 5 | d; }
constexpr u32 fcmp(u32 n, u32 m) { return 0x1e602000 | m << 16 | n << 5; }
constexpr u32 fccmp(u32 n, u32 m, u32 nzcv, u32 c) { return 0x1e600400 | m << 16 | c << 12 | n << 5 | nzcv; }  // c ? fcmp n, m : flags = nzcv
constexpr u32 fcmpz(u32 n) { return 0x1e602008 | n << 5; }                            // fcmp d, #0.0
constexpr u32 fcvtzu(u32 d, u32 n) { return 0x9e790000 | n << 5 | d; }                // x = (uint64) d, truncating
constexpr u32 scvtf(u32 d, u32 n) { return 0x9e620000 | n << 5 | d; }                 // d = (double) x, signed
constexpr u32 fcvtzs(u32 d, u32 n) { return 0x9e780000 | n << 5 | d; }                // x = (int64) d, truncating
constexpr u32 ldrswreg(u32 t, u32 n, u32 m) { return 0xb8a07800 | m << 16 | n << 5 | t; }  // ldrsw t, [n, m, lsl #2]
constexpr u32 ldrwreg(u32 t, u32 n, u32 m) { return 0xb8607800 | m << 16 | n << 5 | t; }   // ldr w(t), [n, m, lsl #2]
constexpr u32 ldrbreg(u32 t, u32 n, u32 m) { return 0x38606800 | m << 16 | n << 5 | t; }   // ldrb t, [n, m]
constexpr u32 strwreg(u32 t, u32 n, u32 m) { return 0xb8207800 | m << 16 | n << 5 | t; }   // str w(t), [n, m, lsl #2]
constexpr u32 strbreg(u32 t, u32 n, u32 m) { return 0x38206800 | m << 16 | n << 5 | t; }   // strb w(t), [n, m]
constexpr u32 cmpsxtw(u32 n, u32 m) { return 0xeb20c01f | m << 16 | n << 5; }            // cmp n, w(m), sxtw
constexpr u32 ucvtf(u32 d, u32 n) { return 0x9e630000 | n << 5 | d; }                 // d = (double) x, unsigned
constexpr u32 sub(u32 d, u32 n, u32 m) { return 0xcb000000 | m << 16 | n << 5 | d; }
constexpr u32 addr(u32 d, u32 n, u32 m) { return 0x8b000000 | m << 16 | n << 5 | d; }  // add d, n, m
constexpr u32 mulr(u32 d, u32 n, u32 m) { return 0x9b007c00 | m << 16 | n << 5 | d; }  // mul d, n, m (madd, xzr)
constexpr u32 sxtw(u32 d, u32 n) { return 0x93407c00 | n << 5 | d; }                   // d = n's low 32 bits, sign-extended
constexpr u32 uxtw(u32 d, u32 n) { return 0x2a0003e0 | n << 16 | d; }                  // mov w(d), w(n): its low 32 bits
constexpr u32 andr(u32 d, u32 n, u32 m) { return 0x8a000000 | m << 16 | n << 5 | d; }  // and d, n, m
constexpr u32 orr(u32 d, u32 n, u32 m) { return 0xaa000000 | m << 16 | n << 5 | d; }
constexpr u32 eor(u32 d, u32 n, u32 m) { return 0xca000000 | m << 16 | n << 5 | d; }
constexpr u32 lslv(u32 d, u32 n, u32 m) { return 0x9ac02000 | m << 16 | n << 5 | d; }  // d = n << (m & 63)
constexpr u32 asrv(u32 d, u32 n, u32 m) { return 0x9ac02800 | m << 16 | n << 5 | d; }  // d = n >> (m & 63), signed
constexpr u32 lsrv(u32 d, u32 n, u32 m) { return 0x9ac02400 | m << 16 | n << 5 | d; }  // d = n >> (m & 63), unsigned
constexpr u32 frintm(u32 d, u32 n) { return 0x1e654000 | n << 5 | d; }                 // d = floor(n)
constexpr u32 ldar(u32 t, u32 n) { return 0xc8dffc00 | n << 5 | t; }  // load-acquire
constexpr u32 fneg(u32 d, u32 n) { return 0x1e614000 | n << 5 | d; }
constexpr u32 fmovdd(u32 d, u32 n) { return 0x1e604000 | n << 5 | d; }
constexpr u32 fmovi(u32 d, u32 imm8) { return 0x1e601000 | imm8 << 13 | d; }  // fmov d, #imm (see fimm8)
constexpr u32 FMOV1 = fmovi(1, 0x70);                                            // fmov d1, #1.0
constexpr u32 farith(int op, u32 d, u32 n, u32 m) {  // fadd/fsub/fmul/fdiv d, n, m (op: O_ADD..O_DIV)
  const u32 o[] = {0x1e602800, 0x1e603800, 0x1e600800, 0x1e601800};
  return o[op] | m << 16 | n << 5 | d;
}
constexpr u32 stpd(u32 a, u32 b, u32 n, int off) { return 0x6d000000 | u32((off / 8) & 0x7f) << 15 | b << 10 | n << 5 | a; }
constexpr u32 ldpd(u32 a, u32 b, u32 n, int off) { return 0x6d400000 | u32((off / 8) & 0x7f) << 15 | b << 10 | n << 5 | a; }
}
