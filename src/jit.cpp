// The native runtime's portable half: executable memory, stack traces and try, fibers, C calls and process
// reaping. What depends on the machine's code (switching stacks, branches, the runtime's own trampolines) is
// arch.h's; what depends on the OS (making code writable and visible to instruction fetch, a thread's stack) is here.
#include "arch.h"
#include <errno.h>
#include <algorithm>
#include <set>
#include <cmath>
#include <dirent.h>
#include <dlfcn.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <map>
#include <set>
#if __APPLE__
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#endif
#include <climits>
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
static_assert(offsetof(VM, helpers) == HOFF(0) && offsetof(VM, globals) == GOFF(0) && GOFF(MAXG) < (1 << 24));
static_assert(offsetof(VM, ics) == IOFF(0) && IOFF(MAXIC) < (1 << 24) && IOFF(0) % 16 == 0);
static_assert(offsetof(VM, osr) == OSROFF && offsetof(VM, osrBuf) == OSROFF + 8);
static_assert(offsetof(VM, runs) == ROFF(0) && ROFF(NCLS + 1) <= 504);  // ldp reaches every run from x28
static_assert(offsetof(VM, allowed) == EOFF && offsetof(VM, hstack) == EOFF + 8 && offsetof(VM, who) == EOFF + 16 && offsetof(VM, inv) == EOFF + 24 && offsetof(VM, invObj) == EOFF + 32 && offsetof(VM, budgets) == EOFF + 20 && offsetof(VM, fuel) == FOFF && offsetof(VM, epoch) == POFF);
static_assert(INST_SLOTS == 16 && sizeof(Inst) == 24 && CLO_ENV == 24 && CLS_IHDR == 8 && CLS_IRUN == 16);  // as JIT code assumes

// ---------------- line tables, stack traces, errors ----------------
struct LineTab { CodeUnit* hi; std::string name, file; std::vector<std::pair<int, int>> lines; std::vector<InlineSite> inl; };
static std::map<CodeUnit*, LineTab> lineTabs;  // keyed by code start
// "  at f (file:line)\n" for the code holding return address ra; code inlined there gives a frame per function, the
// innermost first (as the calls it stands for would have)
static std::string frameDesc(uintptr_t ra) {
  if (ra < 4096) return "";
  CodeUnit* pc = (CodeUnit*)ra - 1;  // the call instruction
  auto it = lineTabs.upper_bound(pc);
  if (it == lineTabs.begin() || pc >= (--it)->second.hi || it->second.file.empty()) return "";
  int line = 0;
  for (auto [i, l] : it->second.lines) if (it->first + i <= pc) line = l;
  std::string out;
  for (int n = 0; line >> INL_SHIFT && n < 64; n++) {
    const InlineSite& s = it->second.inl.at(size_t(line >> INL_SHIFT) - 1);
    out += "  at " + s.name + " (" + s.file + ":" + std::to_string(line & ((1 << INL_SHIFT) - 1)) + ")\n";
    line = s.callLine;
  }
  return out + "  at " + it->second.name + " (" + it->second.file + ":" + std::to_string(line) + ")\n";
}
static void eachFrame(const std::string& d, std::vector<std::string>& fr) {  // (frameDesc's lines, one per frame)
  for (size_t at = 0, nl; at < d.size(); at = nl + 1) nl = d.find('\n', at), fr.push_back(d.substr(at, nl + 1 - at));
}
// The wika frames at instruction pc (codeMu held), innermost first (code inlined there gives one per function): how
// many, up to max. For the sampler (profile.cpp), which records pcs in a signal handler and names them here later.
int codeFrames(uintptr_t pc, CodeFrame* out, int max) {
  auto it = lineTabs.upper_bound((CodeUnit*)pc);
  if (it == lineTabs.begin() || (CodeUnit*)pc >= (--it)->second.hi || it->second.file.empty() || max <= 0) return 0;
  int line = 0, n = 0;
  for (auto [i, l] : it->second.lines) if (it->first + i <= (CodeUnit*)pc) line = l;
  for (; line >> INL_SHIFT && n < 64 && n + 1 < max; n++) {
    const InlineSite& s = it->second.inl.at(size_t(line >> INL_SHIFT) - 1);
    out[n] = {&s.name, &s.file, line & ((1 << INL_SHIFT) - 1)};
    line = s.callLine;
  }
  out[n++] = {&it->second.name, &it->second.file, line};
  return n;
}
CodeUnit* codeStartOf(void* pc) {  // the start of the compiled code holding pc, or nullptr (codeMu held)
  auto it = lineTabs.upper_bound((CodeUnit*)pc);
  if (it == lineTabs.begin() || (CodeUnit*)pc >= (--it)->second.hi) return nullptr;
  return it->first;
}
std::string codeWhere(void* ra) {  // frameDesc's "  at f (file:line)\n", as "f (file:line)"
  Locked code(codeMu);
  std::string d = frameDesc((uintptr_t)ra);
  d = d.substr(0, d.find('\n') + 1);  // (the innermost frame)
  return d.size() > 6 ? d.substr(5, d.size() - 6) : d;
}
template <class F> static void eachReturnAddress(F f, uintptr_t* fp = (uintptr_t*)__builtin_frame_address(0), uintptr_t* top = stackTop) {
  for (; fp && fp < top; fp = (uintptr_t*)fp[0]) {
    f(fp[1]);
    if ((uintptr_t*)fp[0] <= fp) break;
  }
}
#if __has_feature(address_sanitizer)
// JIT code appends to a list's std::vector in place (listPush), inside capacity libc++ has marked unused; ASan's
// container annotations can't see that, so they would report the vector's next reallocation.
extern "C" const char* __asan_default_options() { return "detect_container_overflow=0"; }
extern "C" void __asan_handle_no_return();  // the frames we jump past must not stay poisoned
extern "C" void __sanitizer_start_switch_fiber(void** fakeStackSave, const void* bottom, size_t size);
extern "C" void __sanitizer_finish_switch_fiber(void* fakeStackSave, const void** bottomOld, size_t* sizeOld);
#define FIBER_ASAN 1
#else
static void __asan_handle_no_return() {}
#endif
static TLS std::string fiberTrace;  // frames of a fiber that ended with an error, printed if nothing catches it
ISO_LOCAL(fiberTrace);
void traceAdd(const std::string& frames) { fiberTrace += frames; }
// profileSite(): the nearest wika frame in another file than the innermost one's (a library's caller), "file:line"
std::string callSite() {
  std::vector<std::string> fr;
  {
    Locked code(codeMu);
    eachReturnAddress([&](uintptr_t r) { if (auto d = frameDesc(r); !d.empty()) eachFrame(d, fr); });
  }
  auto at = [](const std::string& l) {  // "  at f (file:line)\n" -> file:line
    size_t a = l.rfind('('), b = l.rfind(')');
    return a == std::string::npos || b == std::string::npos || b < a ? std::string() : l.substr(a + 1, b - a - 1);
  };
  auto fileOf = [](const std::string& fl) { return fl.substr(0, fl.rfind(':')); };
  if (fr.empty()) return "";
  std::string first = fileOf(at(fr[0]));
  for (auto& l : fr) if (std::string fl = at(l); !fl.empty() && fileOf(fl) != first) return fl;
  return "";
}
[[noreturn]] void throwValue(V v, void* ra) {
  if (auto* h = (Handler*)vm->handler)  // the transactions opened inside the try roll back before its handler runs
    vm->handler = h->prev, txnUnwind((u32)h->txn), budgetUnwind(u32(h->who >> 32)), effLoad({h->allowed, h->hstack, (u32)h->who, h->inv}), fiberTrace.clear(), __asan_handle_no_return(), arch::enterHandler(h, v, vm);
  // Uncaught: the site that failed, then every JIT frame found by walking the frame-pointer chain.
  std::vector<std::string> fr;
  {
    Locked code(codeMu);  // the line tables, which another isolate's compile may be adding to (and no longjmp inside)
    if (auto d = frameDesc((uintptr_t)ra); !d.empty()) eachFrame(d, fr);
    bool seen = fr.empty();
    eachReturnAddress([&](uintptr_t r) {
      if (!seen && r == (uintptr_t)ra) seen = true;
      else if (auto d = frameDesc(r); !d.empty()) eachFrame(d, fr);
    });
  }
  std::string trace;
  for (size_t i = 0; i < fr.size(); i++) {
    if (fr.size() > 16 && i == 10) trace += "  ... " + std::to_string(fr.size() - 15) + " more frames\n", i = fr.size() - 5;
    trace += fr[i];
  }
  fiberTrace += trace;
  if (fiberCur) fiberCur->val = v, longjmp(*errJmp, 1);  // ends the fiber; fiberResume throws v in its resumer
  if (errValue) *errValue = v, *errSink = fiberTrace;  // an isolate's: its task keeps both (isolate.cpp)
  else if (errSink) *errSink = errorLine(v) + "\n" + fiberTrace;
  else fflush(stdout), fprintf(stderr, "runtime error: %s\n%s", errorLine(v).c_str(), fiberTrace.c_str());
  fiberTrace.clear();
  if (errJmp) longjmp(*errJmp, 1);
  exit(1);
}

// ---------------- C functions (extern fn): the machine's thunk (ffiCode) gets here with the arguments ----------------
V ffiCall(Ext* e, const volatile V* a) {  // (a: on the caller's stack, so string arguments stay alive)
  if (e->stub) ffiStub(e);
  if (enterNativeTest) enterNativeTest();  // including an extern declared pure
  int64_t x[8] = {};
  double d[8] = {};
  for (int i = 0, nx = 0, nd = 0; i < e->n; i++) {
    V v = a[i];
    char t = ffiCheck(e, i, v);
    if (t == 'd') d[nd++] = num(v);
    else x[nx++] = t == 's' ? (int64_t)as<Str>(v)->s() : t == 'B' ? (int64_t)bufBytes(v) : t == 'N' ? 0 : (int64_t)num(v);
  }
  // Integer and floating-point arguments go their separate ways (arm64: x0..x7 and d0..d7; x86_64: rdi..r9, then the
  // stack in order, and xmm0..xmm7), so passing all 16 calls any non-variadic C function correctly: it reads the
  // ones it declares.
#define FFI_CALL(R) ((R(*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, double, double, double, \
                         double, double, double, double, double))e->fn)(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7],  \
                                                                        d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7])
  if (e->ret == 'd') return box(FFI_CALL(double));
  int64_t r = FFI_CALL(int64_t);
  if (e->ret == 's') return r ? box(newStr((const char*)r)) : NIL;
  return e->ret == 'v' ? NIL : box(e->ret == 'i' ? (double)(int32_t)r : (double)r);
}

// ---------------- fibers ----------------
// Switching runs arch::swap: a new fiber's stack holds a swap frame "returning" to fiberStart.
constexpr size_t FIBER_STACK = 1 << 20;  // reserved; pages are only touched as they are used
static TLS char* mainLimit;  // the isolate's main stack, while a fiber runs
static TLS jmp_buf* mainErr;
static TLS void* mainHandler;
static TLS std::vector<Fiber*> fibers;  // every fiber not yet collected (their suspended frames count for jitCollect)
ISO_LOCAL(mainLimit);
ISO_LOCAL(mainErr);
ISO_LOCAL(mainHandler);
ISO_LOCAL(fibers);
#if FIBER_ASAN  // ASan is told which stack runs (else an exception unwinding on a fiber's stack looks like an overflow)
static TLS const void* mainBottom;  // the main stack, as ASan saw it when a fiber was first switched to from it
static TLS size_t mainSize;
static TLS bool leftMain;
ISO_LOCAL(mainBottom);
ISO_LOCAL(mainSize);
static void asanArrived(void* fake) {
  const void* b;
  size_t n;
  __sanitizer_finish_switch_fiber(fake, &b, &n);
  if (leftMain) mainBottom = b, mainSize = n, leftMain = false;
}
#endif
static void switchTo(Fiber* to) {   // from the running context to `to` (null: the main stack)
  Fiber* from = fiberCur;
  if (from) from->err = errJmp, from->handler = vm->handler;
  else fiberMainTop = stackTop, mainLimit = (char*)vm->limit, mainErr = errJmp, mainHandler = vm->handler;
  fiberCur = to, stackTop = to ? to->top : fiberMainTop, vm->limit = to ? to->limit : mainLimit, errJmp = to ? to->err : mainErr;
  vm->handler = to ? to->handler : mainHandler;
#if FIBER_ASAN
  void* fake = nullptr;
  leftMain = !from;
  __sanitizer_start_switch_fiber(from && from->state == FIB_DONE ? nullptr : &fake, to ? to->stack + (16 << 10) : mainBottom,
                                 to ? FIBER_STACK - (16 << 10) : mainSize);
#endif
  arch::swap(from ? &from->sp : &fiberMainSp, to ? to->sp : fiberMainSp);
#if FIBER_ASAN
  asanArrived(fake);
#endif
}
static void fiberStart() {  // the bottom frame of every fiber
#if FIBER_ASAN
  asanArrived(nullptr);
#endif
  Fiber* f = fiberCur;
  jmp_buf jb;
  errJmp = &jb;
  if (int r = setjmp(jb)) f->fail = r;  // an uncaught error (its value in val) or a main() restart: the resumer re-raises it
  else f->val = fiberCall(f);
  f->state = FIB_DONE, f->fn = NIL;
  switchTo(f->resumer);
  __builtin_unreachable();
}
void fiberFree(Fiber* f) {
  if (!f->stack) return;
  munmap(f->stack, FIBER_STACK), f->stack = nullptr;
  fibers[f->idx] = fibers.back(), fibers[f->idx]->idx = f->idx, fibers.pop_back();
}
void fiberStack(Fiber* b) {
  char* s = (char*)mmap(nullptr, FIBER_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (s == MAP_FAILED) ERR("@memory out of memory for fiber stacks");
  mprotect(s, 16 << 10, PROT_NONE);
  b->stack = s, b->limit = s + (64 << 10), b->top = (uintptr_t*)(s + FIBER_STACK);
  b->sp = arch::swapFrame(b->top, fiberStart), b->idx = (int)fibers.size(), fibers.push_back(b);
}
// Isolates switch contexts the same way (isolate.cpp): an isolate's stack is a swap frame while it is out.
void ctxSwap(void** save, void* to) { arch::swap(save, to); }
void* ctxFrame(uintptr_t* top, void (*entry)()) { return arch::swapFrame(top, entry); }
void fiberRun(Fiber* f, bool) { switchTo(f); }
void fiberYield(Fiber* f) { switchTo(f->resumer); }
void restartMain() { longjmp(*errJmp, 2); }
// ---------------- executable memory ----------------
static uint8_t* jit;
static size_t jitUsed;
// One region keeps every bl/b within reach (+-128MB). Its size is what a fork costs on macOS (a MAP_JIT region's
// every page, used or not: 1.7 ms at 128 MB, 0.8 at 32), so wika test, which forks, reserves less (jitReserve).
static size_t JIT_SIZE = 128 << 20;
void (*jitFull)();  // (wika test's parent) out of room: run again with all of it
void jitReserve(size_t bytes) {
  if (const char* mb = getenv("WIKA_JIT_MB"); mb && atoi(mb) > 0) bytes = std::min<size_t>(atoi(mb), 128) << 20;
  JIT_SIZE = bytes;
}
bool inJitCode(uintptr_t p) { return jit && p >= (uintptr_t)jit && p < (uintptr_t)jit + JIT_SIZE; }
// Reclaimed code, by address (to merge neighbours) and by size (to find the smallest that fits, lowest address
// first among equals: deterministic, as a patch's layout must be), each in log time.
static std::map<CodeUnit*, size_t> freeBlocks;           // address -> bytes
static std::set<std::pair<size_t, CodeUnit*>> freeSizes;  // (bytes, address), the same blocks
static size_t freeBytes;
static void freeAdd(CodeUnit* p, size_t n) { freeBlocks[p] = n, freeSizes.insert({n, p}), freeBytes += n; }
static void freeDrop(std::map<CodeUnit*, size_t>::iterator it) {
  freeSizes.erase({it->second, it->first}), freeBytes -= it->second, freeBlocks.erase(it);
}
static std::vector<CodeUnit*> retired;
static uint8_t* fixedJit;  // where the JIT's area goes, for a patch (patchLayout)
static bool keepRetired;   // retired code stays (patches: jitFixedAt)

// Apple silicon maps JIT memory (MAP_JIT) writable or executable per thread, switched by
// pthread_jit_write_protect_np; elsewhere it is both. arm64 then needs written code flushed to instruction fetch
// (x86_64 keeps the two coherent itself).
static void writable(bool on) {
#if __APPLE__ && __aarch64__
  pthread_jit_write_protect_np(!on);
#else
  (void)on;
#endif
}
static void flushCode(void* p, size_t bytes) {
#if __APPLE__ && __aarch64__
  sys_icache_invalidate(p, bytes);
#elif __aarch64__
  __builtin___clear_cache((char*)p, (char*)p + bytes);
#else
  (void)p, (void)bytes;
#endif
}
static TLS int writeDepth;  // write mode is per thread (pthread_jit_write_protect_np)
static TLS uint8_t *dirtyLo, *dirtyHi;
JitBatch::JitBatch() { if (!writeDepth++) writable(true), dirtyLo = jit + JIT_SIZE, dirtyHi = jit; }
JitBatch::~JitBatch() {
  if (--writeDepth) return;
  writable(false);
  if (dirtyLo < dirtyHi) flushCode(dirtyLo, dirtyHi - dirtyLo);
}
// A forked child (wika test runs each test in one) can start with this thread's JIT pages in write mode, so the
// first instruction fetched from them faults (about 1 fork in 25); set execute mode explicitly.
void jitForked() { writable(writeDepth); }
// Written code is made visible to instruction fetch right away, not at the end of the batch: another isolate's
// thread may follow a stub patched later in the same batch into it, and would fetch stale bytes.
void jitWrite(CodeUnit* p, const void* src, size_t n) {
  JitBatch b;
  memcpy(p, src, n * sizeof(CodeUnit));
  if (isolates > 1) flushCode(p, n * sizeof(CodeUnit));
  else dirtyLo = std::min(dirtyLo, (uint8_t*)p), dirtyHi = std::max(dirtyHi, (uint8_t*)(p + n));
}
static CodeUnit* jitAlloc(size_t n) {
  size_t bytes = (n * sizeof(CodeUnit) + 15) & ~size_t(15);
  if (auto f = freeSizes.lower_bound({bytes, nullptr}); f != freeSizes.end()) {
    auto [n, p] = *f;
    freeDrop(freeBlocks.find(p));
    if (n > bytes) freeAdd(p + bytes / sizeof(CodeUnit), n - bytes);
    return p;
  }
  if (jitUsed + bytes > JIT_SIZE) {
    if (jitFull) jitFull();
    fprintf(stderr, "wika: out of JIT memory (%zu MB; WIKA_JIT_MB=128 gives the most)\n", JIT_SIZE >> 20), exit(1);
  }
  return (CodeUnit*)(jit + (jitUsed += bytes) - bytes);
}
// Direct calls go straight to a function's body rather than through its stub (saving a taken branch per
// call). Every such site is recorded, and after each reload re-pointed at wherever its stub now leads, so it
// behaves exactly as if it still went through the stub (new body, stale-arity trap or undefined trap).
static std::map<CodeUnit*, CodeUnit*> callSites;  // site -> the stub it stands for
static void jitFree(CodeUnit* p, size_t bytes) {
  callSites.erase(callSites.lower_bound(p), callSites.lower_bound(p + bytes / sizeof(CodeUnit)));
  arch::fillTrap(p, bytes);
  auto nx = freeBlocks.lower_bound(p);
  if (nx != freeBlocks.end() && p + bytes / sizeof(CodeUnit) == nx->first) bytes += nx->second, nx = (freeDrop(nx), freeBlocks.lower_bound(p));
  if (nx != freeBlocks.begin())
    if (auto pv = std::prev(nx); pv->first + pv->second / sizeof(CodeUnit) == p) p = pv->first, bytes += pv->second, freeDrop(pv);
  freeAdd(p, bytes);
}
static void listing(const Code& k) {  // --asm: an assembler file of the code's units, with function/line labels
  if (k.file.empty()) return;
  static int uniq;
  std::string& s = *asmListing;
  int u = uniq++;
  s += "\"" + k.name + "#" + std::to_string(u) + "\":\n";
  for (size_t i = 0, li = 0; i < k.c.size(); i++) {
    for (; li < k.lines.size() && k.lines[li].first == (int)i; li++)
      s += "\"" + k.name + " line " + std::to_string(k.lines[li].second) + "#" + std::to_string(u) + "." + std::to_string(li) + "\":\n";
    char b[32];
    snprintf(b, 32, arch::UNIT, k.c[i]);
    s += b;
  }
}
// WIKA_PERF_MAP=1: each body installed, a line of /tmp/perf-<pid>.map ("start size name"), which samply, perf and
// other profilers read to name JIT code; a later line for the same range (code reused) wins, as they read it
static void perfMap(CodeUnit* p, size_t words, const std::string& name, const std::string& file) {
  static FILE* f = [] {
    const char* on = getenv("WIKA_PERF_MAP");
    if (!on || !*on || !strcmp(on, "0")) return (FILE*)nullptr;
    return fopen(("/tmp/perf-" + std::to_string(getpid()) + ".map").c_str(), "w");
  }();
  if (!f) return;
  fprintf(f, "%lx %lx %s (%s)\n", (unsigned long)(uintptr_t)p, (unsigned long)(words * sizeof(CodeUnit)), name.empty() ? "?" : name.c_str(), file.c_str());
  fflush(f);
}
CodeUnit* jitInstall(Code& k) {
  CodeUnit* p = jitAlloc(k.c.size());
  perfMap(p, k.c.size(), k.name, k.file);
  for (auto [i, t] : k.rel) callSites[p + i] = (CodeUnit*)t, arch::linkCall(&k.c[i], p + i, arch::stubTarget((CodeUnit*)t));
  jitWrite(p, k.c.data(), k.c.size());
  if (asmListing) listing(k);
  lineTabs[p] = {p + k.c.size(), std::move(k.name), std::move(k.file), std::move(k.lines), std::move(k.inl)};
  return p;
}
void jitRetire(CodeUnit* body) { retired.push_back(body); }
size_t jitLive() {
  return jitUsed - freeBytes;
}
void jitCollect() {  // free retired code that no frame on the stack will return into; relink direct calls
  std::vector<uintptr_t> ras;
  auto keep = [&](uintptr_t r) { ras.push_back(r); };
  eachReturnAddress(keep);  // this stack, then suspended ones (their frame pointer is in their swap frame)
  if (fiberCur) eachReturnAddress(keep, arch::swapFp(fiberMainSp), fiberMainTop);
  for (Fiber* f : fibers)
    if (f != fiberCur && f->stack && f->state != FIB_NEW) eachReturnAddress(keep, arch::swapFp(f->sp), f->top);
  std::erase_if(retired, [&](CodeUnit* b) {
    if (isolates > 1 || keepRetired) return false;  // only this isolate's stacks were looked at: keep it until it is alone
    auto it = lineTabs.find(b);
    if (it == lineTabs.end()) return true;
    for (uintptr_t r : ras) if ((CodeUnit*)r > b && (CodeUnit*)r <= it->second.hi) return false;
    jitFree(b, ((it->second.hi - b) * sizeof(CodeUnit) + 15) & ~size_t(15));
    lineTabs.erase(it);
    return true;
  });
  for (auto [site, stub] : callSites) arch::relinkCall(site, arch::stubTarget(stub));
}
void jitShiftLines(CodeUnit* body, int delta) {
  if (auto it = lineTabs.find(body); it != lineTabs.end()) {  // (inlined code's lines are other functions')
    for (auto& l : it->second.lines) if (!(l.second >> INL_SHIFT)) l.second += delta;
    for (auto& s : it->second.inl) if (!(s.callLine >> INL_SHIFT)) s.callLine += delta;
  }
}
static std::vector<CodeUnit*> unusedStubs;
void discardStub(CodeUnit* stub) { unusedStubs.push_back(stub); }
uintptr_t codeIn(uintptr_t a) { return a; }  // (a patch's code is where it was: patchLayout)
size_t jitRoom() { return SIZE_MAX; }
uint64_t addrOut(uintptr_t a) { return a; }  // (as code: the areas are at fixed addresses, for a patch)
uintptr_t addrIn(uint64_t a) { return (uintptr_t)a; }
static CodeUnit *pool, *poolEnd;  // stubs not yet handed out
CodeUnit* newStub() {  // stubs are packed arch::STUB units apart; only unpublished stubs can be reused
  if (!unusedStubs.empty()) {
    CodeUnit* stub = unusedStubs.back();
    return unusedStubs.pop_back(), stub;
  }
  if (pool == poolEnd) pool = jitAlloc(1024 * arch::STUB), poolEnd = pool + 1024 * arch::STUB;
  patchStub(pool, arch::trapCode);
  return std::exchange(pool, pool + arch::STUB);
}
bool readFile(const std::string& path, std::string& out) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END), out.resize(ftell(f)), rewind(f);
  out.resize(fread(out.data(), 1, out.size(), f)), fclose(f);
  return true;
}
bool listDir(const std::string& path, std::vector<std::string>& out) {
  DIR* d = opendir(path.c_str());
  if (!d) return false;
  while (dirent* e = readdir(d))
    if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) out.push_back(e->d_name);
  closedir(d), std::sort(out.begin(), out.end());
  return true;
}
bool saveFile(const std::string& path, const std::string* text) {
  if (!text) return remove(path.c_str()) == 0;
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(text->data(), 1, text->size(), f) == text->size();
  return fclose(f) == 0 && ok;
}


void compileFail(const std::string& msg, bool atEnd) { throw CompileError(msg, atEnd); }
bool guardCompile(void (*f)(void*), void* ctx, std::string* err, bool* atEnd) {
  try { f(ctx); }
  catch (CompileError& e) {
    if (err) *err = e.what();
    if (atEnd) *atEnd = e.atEnd;
    return false;
  }
  return true;
}
std::string exePath() {
  char b[4096];
#if __APPLE__
  uint32_t n = sizeof b;
  if (_NSGetExecutablePath(b, &n)) return "";
#else
  ssize_t k = readlink("/proc/self/exe", b, sizeof b - 1);
  if (k <= 0) return "";
  b[k] = 0;
#endif
  char r[PATH_MAX];
  return realpath(b, r) ? r : "";
}
std::string canonicalPath(const std::string& p) {
  char* r = realpath(p.c_str(), nullptr);
  std::string s = r ? r : p;
  return free(r), s;
}
bool deferTestLibraries, hasTestLibraries;
void (*enterNativeTest)();
void* externLookup(const std::string& lib, const std::string& name, const char** err) {
  if (deferTestLibraries) return hasTestLibraries = true, (void*)1;  // checked by the native test preflight
  void* h = lib.empty() ? RTLD_DEFAULT : dlopen(lib.c_str(), RTLD_LAZY);  // (glibc's RTLD_DEFAULT is null)
  if (!lib.empty() && !h) return *err = "cannot load", nullptr;
  return dlsym(h, name.c_str());
}
void sleepFor(double s) {
  fflush(stdout);  // live loops sleep every frame; keep piped output flowing
  timespec t{(time_t)s, (long)((s - (time_t)s) * 1e9)};
  while (nanosleep(&t, &t) == -1 && errno == EINTR) {}  // (a signal: the profiler's sampler, say)
}
void threadInit() {  // this thread's stack, for the GC and the JIT's overflow checks
  pthread_t self = pthread_self();
#if __APPLE__
  stackTop = (uintptr_t*)pthread_get_stackaddr_np(self);
  vm->limit = (char*)stackTop - pthread_get_stacksize_np(self) + (256 << 10);
#else
  pthread_attr_t a;
  void* lo = nullptr;
  size_t size = 0;
  pthread_getattr_np(self, &a), pthread_attr_getstack(&a, &lo, &size), pthread_attr_destroy(&a);
  stackTop = (uintptr_t*)((char*)lo + size);
  vm->limit = (char*)lo + (256 << 10);
#endif
}
void platformInit() {
  threadInit();
  vm->helpers[H_DEOPT] = (void*)tierDeopt;
#if __APPLE__
  int jitFlags = MAP_PRIVATE | MAP_ANON | MAP_JIT;
#else
  int jitFlags = MAP_PRIVATE | MAP_ANON | (fixedJit ? MAP_FIXED_NOREPLACE : 0);
#endif
  jit = (uint8_t*)mmap(fixedJit, JIT_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, jitFlags, -1, 0);
  if (jit == MAP_FAILED) perror("mmap"), exit(1);
  if (fixedJit && jit != fixedJit) fputs("wika: the JIT's area isn't free at its fixed address\n", stderr), exit(1);
  arch::init();
}

// ---------------- patches (patch.cpp): the code as it is, and its tables ----------------
// A patch's code is the publisher's as it is, and a client of a chain of them may still run any body a later patch
// retired (its frames, which the publisher, that runs nothing, doesn't have): so in a chain's processes retired code
// is never freed (keepRetired), and none of it is reused or overwritten. A new chain starts with a new process.
void jitFixedAt(void* at) { fixedJit = (uint8_t*)at, keepRetired = true; }  // before platformInit
static size_t initUsed;  // what rtInit wrote: the same in every run of the binary
static bool applied;     // a patch was: what follows is a reload
void patchBegin() { initUsed = jitUsed; }  // after rtInit
void jitPatchState(StateIO& io) {  // the code, as it is, and its tables
  io.section("jit");
  uint64_t init = initUsed;
  io.raw(init);
  if (io.loading && (init != initUsed || (!applied && jitUsed != initUsed))) stateFail("this binary's runtime starts otherwise");
  std::vector<uint8_t> code(jit, jit + jitUsed);
  io.bytes(code);
  if (io.loading) {  // only the words that differ, each a single aligned store: code still runs (stubs, call sites)
    if (code.size() > JIT_SIZE || code.size() < jitUsed || code.size() % 8) stateFail("code that isn't the last patch's and more");
    JitBatch b;  // (8-byte words: an x86_64 stub is one)
    uint64_t *to = (uint64_t*)jit, *from = (uint64_t*)code.data();
    for (size_t i = 0, n = code.size() / 8; i < n; i++)
      if (to[i] != from[i]) __atomic_store_n(&to[i], from[i], __ATOMIC_RELAXED), dirtyLo = std::min(dirtyLo, (uint8_t*)&to[i]), dirtyHi = std::max(dirtyHi, (uint8_t*)&to[i + 1]);
    jitUsed = code.size(), applied = true;
    if (isolates > 1) flushCode(jit, jitUsed);
  }
  std::vector<std::pair<CodeUnit*, size_t>> fb(freeBlocks.begin(), freeBlocks.end());
  std::vector<std::pair<CodeUnit*, CodeUnit*>> cs(callSites.begin(), callSites.end());
  io.pods(fb), io.pods(cs), io.pods(retired), io.pods(unusedStubs), io.raw(pool), io.raw(poolEnd);
  if (io.loading) {
    freeBlocks.clear(), freeSizes.clear(), freeBytes = 0, callSites = {cs.begin(), cs.end()};
    for (auto [p, n] : fb) freeAdd(p, n);
  }
  io.section("lines");
  std::vector<CodeUnit*> at;
  for (auto& [p, t] : lineTabs) at.push_back(p);
  io.each(at, [&](CodeUnit*& p) {
    io.raw(p);
    LineTab& t = lineTabs[p];
    io.raw(t.hi), io.str(t.name), io.str(t.file), io.pods(t.lines);
    io.each(t.inl, [&](InlineSite& s) { io.str(s.name), io.str(s.file), io.raw(s.callLine); });
  });
  if (io.loading) std::erase_if(lineTabs, [&](auto& e) { return !std::binary_search(at.begin(), at.end(), e.first); });
}
// ---------------- child processes: run(), isolated tests ----------------
// Read the child's pipes until they all close, or kill it when the timeout passes; returns its wait status.
int reap(int pid, std::vector<std::pair<int, std::string*>> pipes, double timeout, bool& timedOut, const std::atomic<bool>* cancel) {
  double end = now() + timeout;
  for (size_t open = pipes.size(); open;) {
    double left = end - now();
    if (left <= 0) { timedOut = true, kill(pid, SIGKILL); break; }
    if (cancel && cancel->load()) { kill(pid, SIGKILL); break; }  // a cancelled background call (sys.cpp)
    if (cancel && left > 0.05) left = 0.05;                       // so it looks again soon
    std::vector<pollfd> fds;
    for (auto& p : pipes) fds.push_back({p.first, POLLIN, 0});  // poll skips the closed ones (-1)
    if (poll(fds.data(), fds.size(), (int)(left * 1000) + 1) <= 0) continue;
    for (size_t i = 0; i < fds.size(); i++) {
      if (!fds[i].revents) continue;
      char b[4096];
      ssize_t k = read(fds[i].fd, b, sizeof b);
      if (k > 0) pipes[i].second->append(b, k);
      else close(fds[i].fd), pipes[i].first = -1, open--;
    }
  }
  for (auto& p : pipes) if (p.first >= 0) close(p.first);
  int st = 0;
  return waitpid(pid, &st, 0), st;
}
