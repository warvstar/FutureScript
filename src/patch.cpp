// Native patches: a compile, which a wika binary built from the same sources runs without them (wika --patch, or
// build/wika-run, which has no compiler: an app's binary, wika bundle).
// A patch (wika --save-patch) is what a compile wrote: the state the wasm patches carry (symbols, globals, the image,
// types, ...), then the JIT's code and its tables (jit.cpp: jitPatchState), then what the compile returned. Its
// header is the sources' stamp (build.py: every source file and the build's kind), so wika and wika-run, linked from
// the same objects, take each other's patches. Code holds addresses: in the heap's region (the image), the extern
// records' arena and other code. So, when a patch is made or run, those areas are at fixed addresses (patchLayout),
// the same in both. A C++ function code reaches through x28's helpers, or state holds: a native's Fn::code, as which
// native it is (rtInit binds them all, in the same order in every binary), and an extern's C function, by its
// library and name (a library of that name beside the binary first: an app ships the binary, its libraries and the
// patch; else where it was).
// No tier 2: a hot function's counter holds its Tier's address (malloc's), and nothing compiles in the patch's run.
#include "wika.h"
#include <dlfcn.h>
#if __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#else
#include <link.h>
#endif
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <set>
#include <unordered_map>

extern const char wikaStamp[];  // build.py: the stamp's own object
extern std::vector<void*> nativeCodes;  // rt.cpp: each native's C++ function, as rtInit bound them
std::vector<std::pair<void*, int>> externFns();  // rt.cpp: each extern fn's C function and name
size_t extArenaBytes();
void extArenaPlace(void* at);
size_t heapRegionBytes();
extern uint8_t* fixedRegion;
void jitFixedAt(void* at);
void jitPatchState(StateIO& io);

static constexpr uintptr_t FIXED_JIT = 0x300000000000, FIXED_HEAP = 0x310000000000, FIXED_EXT = 0x320000000000;
static const void* binary() {  // where the binary is loaded (dladdr's dli_fbase for its own code)
  static const void* base = [] { Dl_info d; return dladdr((void*)&patchLayout, &d) ? d.dli_fbase : nullptr; }();
  return base;
}
static uintptr_t binLo, binHi;  // the binary's segments, where they are in this run
#if __APPLE__
static void binaryRange() {
  if (binHi) return;
  intptr_t slide = _dyld_get_image_vmaddr_slide(0);
  binLo = UINTPTR_MAX;
  auto* h = (const mach_header_64*)binary();
  auto* lc = (const load_command*)(h + 1);
  for (u32 i = 0; i < h->ncmds; i++, lc = (const load_command*)((const char*)lc + lc->cmdsize))
    if (auto* sg = (const segment_command_64*)lc; lc->cmd == LC_SEGMENT_64 && sg->vmsize && strcmp(sg->segname, "__PAGEZERO"))
      binLo = std::min<uintptr_t>(binLo, sg->vmaddr + slide), binHi = std::max<uintptr_t>(binHi, sg->vmaddr + slide + sg->vmsize);
}
#else
static void binaryRange() {  // its PT_LOAD segments (the first object dl_iterate_phdr reports is the program)
  if (binHi) return;
  binLo = UINTPTR_MAX;
  dl_iterate_phdr([](dl_phdr_info* info, size_t, void*) {
    for (int i = 0; i < info->dlpi_phnum; i++)
      if (const auto& ph = info->dlpi_phdr[i]; ph.p_type == PT_LOAD && ph.p_memsz)
        binLo = std::min<uintptr_t>(binLo, info->dlpi_addr + ph.p_vaddr), binHi = std::max<uintptr_t>(binHi, info->dlpi_addr + ph.p_vaddr + ph.p_memsz);
    return 1;
  }, nullptr);
}
#endif
static bool inBinary(uintptr_t a) { return binaryRange(), a - binLo < binHi - binLo; }

constexpr uint64_t NATIVE = uint64_t(1) << 62;  // (no address in an area has it)
uint64_t bitsOut(uintptr_t a) {  // a native's C++ function: which one it is
  static std::unordered_map<uintptr_t, u32> which;
  if (which.size() != nativeCodes.size())
    for (u32 i = 0; i < nativeCodes.size(); i++) which.emplace((uintptr_t)nativeCodes[i], i);
  if (auto it = which.find(a); it != which.end()) return NATIVE | it->second;
  if (inBinary(a)) stateFail("state holds a C++ function that is no native's: another binary's would be elsewhere");
  return a;
}
uintptr_t bitsIn(uint64_t a) {
  if (!(a & NATIVE)) return (uintptr_t)a;
  if ((a & ~NATIVE) >= nativeCodes.size()) stateFail("a native this binary lacks");
  return (uintptr_t)nativeCodes[a & ~NATIVE];
}
// What the binary loads itself (its load commands' libraries, by file name), as every wika built from these sources
// does: a C function in one, a system library's or the binary's own, is looked up by name, as the compile did
static bool linkedLibrary(const std::string& path) {
  static std::set<std::string> linked;
  if (linked.empty()) {
#if __APPLE__
    auto* h = (const mach_header_64*)binary();
    auto* lc = (const load_command*)(h + 1);
    for (u32 i = 0; i < h->ncmds; i++, lc = (const load_command*)((const char*)lc + lc->cmdsize))
      if (lc->cmd == LC_LOAD_DYLIB || lc->cmd == LC_LOAD_WEAK_DYLIB) {
        std::string n = (const char*)lc + ((const dylib_command*)lc)->dylib.name.offset;
        linked.insert(n.substr(n.rfind('/') + 1));
      }
#else
    const char* strtab = nullptr;  // the program's DT_NEEDED entries
    for (const ElfW(Dyn)* d = _DYNAMIC; d->d_tag != DT_NULL; d++)
      if (d->d_tag == DT_STRTAB) strtab = (const char*)d->d_un.d_ptr;
    for (const ElfW(Dyn)* d = _DYNAMIC; strtab && d->d_tag != DT_NULL; d++)
      if (d->d_tag == DT_NEEDED) linked.insert(strtab + d->d_un.d_val);
#endif
  }
#if __APPLE__
  bool system = path.starts_with("/usr/lib/") || path.starts_with("/System/");
#else
  bool system = path.starts_with("/lib/") || path.starts_with("/lib64/") || path.starts_with("/usr/lib/") || path.starts_with("/usr/lib64/");
#endif
  return system || linked.count(path.substr(path.rfind('/') + 1));
}
// An extern's C function (name: the extern's, which a module's extern has after its module's: gpu/gpu.fg_error): "library\nname" (library "": looked up by name), else "" (none: a
// stub, or the runtime's own, which is in the image)
std::string externWhere(void* fn, const std::string& name) {
  Dl_info d;
  if ((uintptr_t)fn < 4096 || !dladdr(fn, &d) || !d.dli_fbase) return "";
  return (d.dli_fbase == binary() || linkedLibrary(d.dli_fname) ? "" : std::string(d.dli_fname)) + "\n" + name.substr(name.rfind('.') + 1);
}
std::vector<std::string> patchLibraries() {  // the libraries a patch's externs are in, that an app ships (wika bundle)
  std::set<std::string> libs;
  for (auto [fn, sym] : externFns())
    if (std::string w = externWhere(fn, symName(sym)), lib = w.substr(0, w.find('\n')); !lib.empty()) libs.insert(lib);
  return {libs.begin(), libs.end()};
}
void* externAt(const std::string& where) {
  size_t nl = where.find('\n');
  std::string lib = where.substr(0, nl), name = where.substr(nl + 1);
  void* h = nullptr;  // (glibc's RTLD_DEFAULT is null: whether one was found is !lib.empty() && h)
  if (std::string exe = lib.empty() ? "" : exePath(); !exe.empty()) {  // the app's own: beside the binary, first
    std::string beside = exe;
    beside = beside.substr(0, beside.rfind('/') + 1) + lib.substr(lib.rfind('/') + 1);
    if (!access(beside.c_str(), R_OK)) h = dlopen(beside.c_str(), RTLD_LAZY);
  }
  if (!lib.empty() && !h) h = dlopen(lib.c_str(), RTLD_LAZY);
  void* fn = lib.empty() ? dlsym(RTLD_DEFAULT, name.c_str()) : h ? dlsym(h, name.c_str()) : nullptr;
  if (!fn) stateFail("no C function " + name + " in " + (lib.empty() ? "this binary" : lib + " or a library of that name beside this binary"));
  return fn;
}
void patchLayout() {  // before rtInit
  jitFixedAt((void*)FIXED_JIT), fixedRegion = (uint8_t*)FIXED_HEAP, noTier = true;
  void* e = mmap((void*)FIXED_EXT, extArenaBytes(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (e != (void*)FIXED_EXT) fputs("wika: the extern records' area isn't free at its fixed address\n", stderr), exit(1);
  extArenaPlace(e);
}
static void patchWalk(StateIO& io, Compiled& c) {
  symbolsState(io), globalsState(io), imageState(io), typesState(io), effectsState(io), expectsState(io), propsState(io);
  sharedState(io), gpuState(io), jitPatchState(io);
  io.section("compiled");
  io.raw(c.chunk), io.raw(c.mainChanged), io.str(c.log), io.pods(c.newVars);
}
static std::string patchHead() { return "WIKN2 " + std::string(wikaStamp) + " " + std::to_string(heapRegionBytes() >> 20) + "\n"; }
bool patchSave(const std::string& file, Compiled& c) {
  Locked code(codeMu);
  StateIO io;
  patchWalk(io, c);
  std::string out = patchHead();
  out.append((const char*)io.b.data(), io.b.size());
  return saveFile(file, &out);
}
static Compiled patchApply(const std::string& in, const std::string& file) {  // after patchLayout, rtInit and patchBegin
  Locked code(codeMu);
  std::string head = patchHead();
  if (in.compare(0, 6, "WIKN2 ")) fprintf(stderr, "wika: %s is no patch of a native wika\n", file.c_str()), exit(1);
  if (in.compare(0, head.size(), head)) fprintf(stderr, "wika: %s was made by a wika built from other sources (or with another heap size)\n", file.c_str()), exit(1);
  StateIO io;
  io.loading = true, io.b.assign(in.begin() + head.size(), in.end());
  Compiled c;
  patchWalk(io, c);
  if (io.at != io.b.size()) stateFail("bytes left over");
  return c;
}
static int runCode(void* code) {  // 0 ok, 1 runtime error, 2 main() restarts (as main.cpp's run)
  jmp_buf jb, *outer = errJmp;
  void* handler = vm->handler;
  u32 txn = vm->txn, eff = effEnter();
  int st = 0;
  errJmp = &jb, vm->handler = nullptr;
  if (int r = setjmp(jb)) st = r, txnUnwind(txn);
  else vmCall(code);
  errJmp = outer, vm->handler = handler, effLeave(eff);
  return st;
}
// A chain (wika --publish dir file.wika): dir/chain, its id, and dir/0.patch, 1.patch, ..., each what a compile of the
// program as it was saved wrote (a failed one's too: it changes state). A client runs 0's program, and applies each
// patch after at a safepoint, as wika -w applies a compile: the new top level and reload() in a transaction, which
// puts the data back if either fails, and keeps the code (there is no compiler here to make the old code again: the
// next patch replaces it); main() restarts if it changed. A new chain (the publisher restarted) restarts the client.
static std::string chainDir, chainId;
static int nextSeq, chainNews;  // (nextSeq: the main thread's; chainNews: the watcher's flag)
static VM* chainVM;
static char** chainArgv;
static bool inMain;
static std::string chainPatch(int n) { return chainDir + "/" + std::to_string(n) + ".patch"; }
static std::string chainNow() { std::string id; return readFile(chainDir + "/chain", id), id; }
static void chainPoll() {  // pollHook
  if (vm != chainVM || !(__atomic_fetch_and(&vm->poll, ~1u, __ATOMIC_ACQUIRE) & 1)) return;
  if (vm->txn) return void(txnPollLater = true);
  if (!__atomic_exchange_n(&chainNews, 0, __ATOMIC_ACQUIRE)) return;
  if (chainNow() != chainId) {
    fflush(stdout), fputs("[wika] the publisher started a new chain: starting again\n", stderr);
    if (std::string exe = exePath(); !exe.empty()) execv(exe.c_str(), chainArgv);
    perror("wika: execv"), exit(1);
  }
  for (std::string b; readFile(chainPatch(nextSeq), b);) {
    Compiled c = patchApply(b, chainPatch(nextSeq++));
    if (!c.chunk) continue;  // (a compile that failed: its state, and no code)
    fprintf(stderr, "[wika] %s\n", c.log.c_str());
    bool stopped = isolatesStop();
    if (stopped) isolatesSync();
    txnBegin();
    int st = runCode(c.chunk);
    Global* r = fnNamed(S_reload);
    void* hook = r && ((Fn*)r->o)->arity == 0 ? r->stub : nullptr;
    if (!st && hook) st = runCode(hook);
    std::string failed;
    if (!st && stopped) failed = isolatesParts(c.chunk, hook);
    jitRetire((CodeUnit*)c.chunk);
    if (st || !failed.empty()) {
      if (!failed.empty()) fprintf(stderr, "[wika] reload failed in %s\n", failed.c_str());
      txnAbort(), fputs("[wika] reload failed: its data is as it was, and its code stays\n", stderr);
      if (stopped) isolatesSync(), isolatesVerdict(false);
      continue;
    }
    txnCommit();
    if (stopped) isolatesVerdict(true);
    if (c.mainChanged && inMain) longjmp(*errJmp, 2);  // unwind and rerun main()
  }
}
// The program in a patch (file), or a chain's (a directory): its top level, then main()
int patchRun(const std::string& file, char** argv) {
  patchLayout(), rtInit(), patchBegin();
  struct stat st;
  bool chain = !stat(file.c_str(), &st) && S_ISDIR(st.st_mode);
  std::string first = file;
  if (chain) {
    chainDir = file, chainArgv = argv;
    for (bool said = false; (chainId = chainNow()).empty() || stat(chainPatch(0).c_str(), &st); usleep(100000))
      if (!said) said = true, fprintf(stderr, "[wika] waiting for the first patch in %s (wika --publish %s file.wika)\n", file.c_str(), file.c_str());
    first = chainPatch(nextSeq++);
  }
  std::string in;
  if (!readFile(first, in)) fprintf(stderr, "wika: cannot read %s\n", first.c_str()), exit(1);
  Compiled c = patchApply(in, first);
  if (chain) {
    chainVM = vm, pollHook = chainPoll;
    pthread_t th;
    pthread_create(&th, nullptr, [](void*) -> void* {
      for (struct stat s;; usleep(100000))
        if (!stat(chainPatch(__atomic_load_n(&nextSeq, __ATOMIC_RELAXED)).c_str(), &s) || chainNow() != chainId)
          __atomic_store_n(&chainNews, 1, __ATOMIC_RELEASE), __atomic_fetch_or(&chainVM->poll, 1u, __ATOMIC_RELEASE), isolateNudge();
    }, nullptr);
    pthread_detach(th);
  }
  int r = c.chunk ? runCode(c.chunk) : 1;
  if (c.chunk) jitRetire((CodeUnit*)c.chunk);
  inMain = true;
  for (Global* m; !r && (m = fnNamed(S_main)) && (r = runCode(m->stub)) == 2; r = 0) fputs("[wika] main() changed: restarting it\n", stderr);
  inMain = false;
  std::string e = isolatesFinish(r != 0);
  if (!e.empty() && !r) fflush(stdout), fprintf(stderr, "runtime error: %s\n", e.c_str()), r = 1;
  return fflush(stdout), r ? 1 : 0;
}
