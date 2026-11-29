// Native patches: a compile, which a fut binary built from the same sources runs without them (fut --patch, or
// build/fut-run, which has no compiler: an app's binary, fut bundle).
// A patch (fut --save-patch) is what a compile wrote: the state the wasm patches carry (symbols, globals, the image,
// types, ...), then the JIT's code and its tables (jit.cpp: jitPatchState), then what the compile returned. Its
// header is the sources' stamp (build.py: every source file and the build's kind), so fut and fut-run, linked from
// the same objects, take each other's patches. Code holds addresses: in the heap's region (the image), the extern
// records' arena and other code. So, when a patch is made or run, those areas are at fixed addresses (patchLayout),
// the same in both. A C++ function code reaches through x28's helpers, or state holds: a native's Fn::code, as which
// native it is (rtInit binds them all, in the same order in every binary), and an extern's C function, by its
// library and name (a library of that name beside the binary first: an app ships the binary, its libraries and the
// patch; else where it was).
// No tier 2: a hot function's counter holds its Tier's address (malloc's), and nothing compiles in the patch's run.
#include "fut.h"
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sys/mman.h>
#include <unistd.h>
#include <set>
#include <unordered_map>

extern const char futStamp[];  // build.py: the stamp's own object
extern std::vector<void*> nativeCodes;  // rt.cpp: each native's C++ function, as rtInit bound them
std::vector<std::pair<void*, int>> externFns();  // rt.cpp: each extern fn's C function and name
size_t extArenaBytes();
void extArenaPlace(void* at);
size_t heapRegionBytes();
extern uint8_t* fixedRegion;
void jitFixedAt(void* at);
void jitPatchState(StateIO& io);

static constexpr uintptr_t FIXED_JIT = 0x300000000000, FIXED_HEAP = 0x310000000000, FIXED_EXT = 0x320000000000;
static const mach_header_64* binary() { return (const mach_header_64*)_dyld_get_image_header(0); }
static uintptr_t binLo, binHi;  // the binary's segments, where they are in this run
static void binaryRange() {
  if (binHi) return;
  intptr_t slide = _dyld_get_image_vmaddr_slide(0);
  binLo = UINTPTR_MAX;
  auto* lc = (const load_command*)(binary() + 1);
  for (u32 i = 0; i < binary()->ncmds; i++, lc = (const load_command*)((const char*)lc + lc->cmdsize))
    if (auto* sg = (const segment_command_64*)lc; lc->cmd == LC_SEGMENT_64 && sg->vmsize && strcmp(sg->segname, "__PAGEZERO"))
      binLo = std::min<uintptr_t>(binLo, sg->vmaddr + slide), binHi = std::max<uintptr_t>(binHi, sg->vmaddr + slide + sg->vmsize);
}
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
// What the binary loads itself (its load commands' libraries, by file name), as every fut built from these sources
// does: a C function in one, a system library's or the binary's own, is looked up by name, as the compile did
static bool linkedLibrary(const std::string& path) {
  static std::set<std::string> linked;
  if (linked.empty()) {
    auto* lc = (const load_command*)(binary() + 1);
    for (u32 i = 0; i < binary()->ncmds; i++, lc = (const load_command*)((const char*)lc + lc->cmdsize))
      if (lc->cmd == LC_LOAD_DYLIB || lc->cmd == LC_LOAD_WEAK_DYLIB) {
        std::string n = (const char*)lc + ((const dylib_command*)lc)->dylib.name.offset;
        linked.insert(n.substr(n.rfind('/') + 1));
      }
  }
  return path.starts_with("/usr/lib/") || path.starts_with("/System/") || linked.count(path.substr(path.rfind('/') + 1));
}
// An extern's C function (name: the extern's, which a module's extern has after its module's: gpu/gpu.fg_error): "library\nname" (library "": looked up by name), else "" (none: a
// stub, or the runtime's own, which is in the image)
std::string externWhere(void* fn, const std::string& name) {
  Dl_info d;
  if ((uintptr_t)fn < 4096 || !dladdr(fn, &d) || !d.dli_fbase) return "";
  return (d.dli_fbase == binary() || linkedLibrary(d.dli_fname) ? "" : std::string(d.dli_fname)) + "\n" + name.substr(name.rfind('.') + 1);
}
std::vector<std::string> patchLibraries() {  // the libraries a patch's externs are in, that an app ships (fut bundle)
  std::set<std::string> libs;
  for (auto [fn, sym] : externFns())
    if (std::string w = externWhere(fn, symName(sym)), lib = w.substr(0, w.find('\n')); !lib.empty()) libs.insert(lib);
  return {libs.begin(), libs.end()};
}
void* externAt(const std::string& where) {
  size_t nl = where.find('\n');
  std::string lib = where.substr(0, nl), name = where.substr(nl + 1);
  void* h = lib.empty() ? RTLD_DEFAULT : nullptr;
  if (char exe[4096]; !h && realpath(_dyld_get_image_name(0), exe)) {  // the app's own: beside the binary, first
    std::string beside = exe;
    beside = beside.substr(0, beside.rfind('/') + 1) + lib.substr(lib.rfind('/') + 1);
    if (!access(beside.c_str(), R_OK)) h = dlopen(beside.c_str(), RTLD_LAZY);
  }
  if (!h) h = dlopen(lib.c_str(), RTLD_LAZY);
  void* fn = h ? dlsym(h, name.c_str()) : nullptr;
  if (!fn) stateFail("no C function " + name + " in " + (lib.empty() ? "this binary" : lib + " or a library of that name beside this binary"));
  return fn;
}
void patchLayout() {  // before rtInit
  jitFixedAt((void*)FIXED_JIT), fixedRegion = (uint8_t*)FIXED_HEAP, noTier = true;
  void* e = mmap((void*)FIXED_EXT, extArenaBytes(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (e != (void*)FIXED_EXT) fputs("fut: the extern records' area isn't free at its fixed address\n", stderr), exit(1);
  extArenaPlace(e);
}
static void patchWalk(StateIO& io, Compiled& c) {
  symbolsState(io), globalsState(io), imageState(io), typesState(io), effectsState(io), expectsState(io), propsState(io);
  sharedState(io), gpuState(io), jitPatchState(io);
  io.section("compiled");
  io.raw(c.chunk), io.raw(c.mainChanged), io.str(c.log), io.pods(c.newVars);
}
static std::string patchHead() { return "FUTN2 " + std::string(futStamp) + " " + std::to_string(heapRegionBytes() >> 20) + "\n"; }
bool patchSave(const std::string& file, Compiled& c) {
  Locked code(codeMu);
  StateIO io;
  patchWalk(io, c);
  std::string out = patchHead();
  out.append((const char*)io.b.data(), io.b.size());
  return saveFile(file, &out);
}
Compiled patchLoad(const std::string& file) {  // after patchLayout, rtInit and patchBegin
  Locked code(codeMu);
  std::string in, head = patchHead();
  if (!readFile(file, in)) fprintf(stderr, "fut: cannot read %s\n", file.c_str()), exit(1);
  if (in.compare(0, 6, "FUTN2 ")) fprintf(stderr, "fut: %s is no patch of a native fut\n", file.c_str()), exit(1);
  if (in.compare(0, head.size(), head)) fprintf(stderr, "fut: %s was made by a fut built from other sources (or with another heap size)\n", file.c_str()), exit(1);
  StateIO io;
  io.loading = true, io.b.assign(in.begin() + head.size(), in.end());
  Compiled c;
  patchWalk(io, c);
  if (io.at != io.b.size()) stateFail("bytes left over");
  return c;
}
static int runCode(void* code) {  // 0 ok, 1 runtime error (as main.cpp's run)
  jmp_buf jb, *outer = errJmp;
  u32 txn = vm->txn, eff = effEnter();
  int st = 0;
  errJmp = &jb, vm->handler = nullptr;
  if (int r = setjmp(jb)) st = r, txnUnwind(txn);
  else vmCall(code);
  errJmp = outer, effLeave(eff);
  return st;
}
int patchRun(const std::string& file) {  // the program in the patch: its top level, then main()
  patchLayout(), rtInit(), patchBegin();
  Compiled c = patchLoad(file);
  int st = c.chunk ? runCode(c.chunk) : 1;
  if (c.chunk) jitRetire((u32*)c.chunk);
  if (Global* m; !st && (m = fnNamed(S_main))) st = runCode(m->stub);
  std::string r = isolatesFinish(st != 0);
  if (!r.empty() && !st) fflush(stdout), fprintf(stderr, "runtime error: %s\n", r.c_str()), st = 1;
  return fflush(stdout), st ? 1 : 0;
}
