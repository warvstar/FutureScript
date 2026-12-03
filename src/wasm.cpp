// The WebAssembly half of the runtime (jit.cpp is the arm64 one). wika runs inside a host (web/wika.js, in Node or a
// browser) that instantiates the modules this builds, switches fiber stacks (JSPI) and delivers file changes.
//  - Code: every function is a wasm function (V* window) -> V in the one function table that C++ function pointers
//    use too. A compile's functions go into one new module; installing it fills their table slots, and a stub is
//    just a table slot, so repointing a stub (hot reload) is one table.set.
//  - try/throw: wasm exceptions (tag `wika`, payload the value); the host prints uncaught ones with a stack trace.
//  - Fibers: each has its own shadow stack; the host suspends and resumes their wasm stacks with JSPI.
//  - Compile errors longjmp back to wika_compile (this libc++ has no C++ exceptions).
#include "wasm.h"
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <map>
#include <unordered_map>
#include <unordered_set>

#define HOST(name) __attribute__((import_module("host"), import_name(#name)))
#define EXPORT(name) extern "C" __attribute__((export_name(#name)))
extern "C" {
HOST(install) void host_install(const uint8_t* mod, u32 len, const int32_t* ops, u32 nops);  // ops: table[dst] = table[src] (src -1: null)
HOST(install_key) void host_install_key(const char* key, const int32_t* ops, u32 nops);  // install the module named key
                                                                 // (moduleKey: a patch without its bytes), then ops
HOST(grow) u32 host_grow(u32 n, u32 fill);                     // grow the table by n slots holding table[fill]
HOST(throw) [[noreturn]] void host_throw(V v);
HOST(restart) [[noreturn]] void host_restart();                // unwind to the host, which reruns main()
HOST(read) int host_read(const char* path);                    // a file's size (the host holds it), or -1
HOST(take) void host_take(char* dst);                          // copy out what the host holds
HOST(list) int host_list(const char* path);                    // a directory's entries, each ended by \0 (in take), or -1
HOST(save) int host_save(const char* path, const char* text);  // write a file (text null: remove it); 0 if it failed
HOST(extern) int host_extern(const char* lib, const char* name);  // a host function's index, -1: none, -2: no such library
HOST(ffi) double host_ffi(int fn, const char* sig, const double* args, int ret, int* failed);  // a string or any result:
HOST(ffi_now) double host_ffi_now(int fn, const char* sig, const double* args, int ret, int* failed);  // the same, not
// suspending: inside a callback JavaScript makes synchronously (wika_sync), where nothing can suspend
static TLS int syncDepth;   // wika code JavaScript called synchronously, from inside an extern call (wika_sync): this thread's
static TLS bool syncPoll;   // a host poll wanted meanwhile: it waits until that code returns
                                                                                              // its length (in take);
                                                                                              // failed: the message's
HOST(ref_gone) void host_ref_gone(u32 id);                     // no wika code holds JavaScript value id any more
HOST(resume) void host_resume(Fiber* f, int start);            // suspending: run f until it yields, returns or fails
HOST(yield) void host_yield(Fiber* f);                         // suspending: back to f's resumer
HOST(fiber_gone) void host_fiber_gone(Fiber* f);
HOST(vm) void host_vm(VM* v);                                  // the running isolate's VM block: JIT code's global 1
HOST(ctx_switch) void host_ctx_switch(void* save, void* to);   // suspending: this context waits as `save`; `to` runs
HOST(ctx_gone) void host_ctx_gone(void* ctx);
HOST(trycall) u32 host_trycall();                             // try_call's table slot (instantiated now, if need be)
HOST(last_trace) int host_last_trace();                       // the last wika error thrown: its frames' text (in take)
HOST(where) int host_where();                                 // the innermost wika frame running: "f (file:line)" (in take)
HOST(cores) int host_cores();                                 // threads the host can run at once
HOST(sleep) void host_sleep(double seconds);                   // suspending
HOST(poll) void host_poll();                                   // suspending: run typed lines, reload changed files
HOST(hot) void host_hot(u32 tier, u32 numArgs);                // a hot tier-1 body a server compiled: tierElsewhere
HOST(run) int host_run(const char* args, const char* source, double timeout, const char* extras);  // suspending: run(): the result's
                                                               // length (in take), -1: none. extras: JSON {programArgs, env, cwd, input}, or null
HOST(fetch) int host_fetch(const char* reqs);                  // suspending: HTTP requests (a JSON list), at once; their
                                                               // results' JSON length (in take), -1: the host has no fetch
}
static void* getsp() { void* p; asm volatile("global.get __stack_pointer\n\tlocal.set %0" : "=r"(p)); return p; }
static void setsp(void* p) { asm volatile("local.get %0\n\tglobal.set __stack_pointer" : : "r"(p)); }
extern char __stack_low, __stack_high;

// The interpreter (interp.cpp), for a host that can't compile code: it runs each batch's bodies instead.
extern bool interpMode;
void interpInit();
void interpSetTryCall(u32 slot);
void interpAdd(const std::vector<u32>& slots, std::vector<std::vector<uint8_t>>& bodies, std::vector<int32_t>& ops);
void interpRetire(u32 slot);
size_t interpRoom(const std::vector<u32>& retiring);
extern void* interpTop;
std::string interpTrace_(const char* (*where)(int slot, int off));

// ---------------- code: modules, table slots, line tables ----------------
JitBatch::JitBatch() {}
JitBatch::~JitBatch() {}
// Threads (the threads build): each thread has its own instance of wika.wasm and of every module the compiler
// emitted, and its own function table, which must hold what every other thread's holds, slot for slot. Every change
// to a table is made by a thread holding codeMu, which first catches up (tableSync), then logs it; the others make
// the changes they have yet to before they could reach them: whenever they switch isolates, decode a message (it may
// hold a function compiled since), or reach a safepoint (bit 32 asks them to: tier 2 code to adopt).
#if ONE_THREAD
static u32 tableInstall(const uint8_t* mod, u32 len, const int32_t* ops, u32 nops) { return host_install(mod, len, ops, nops), 0; }
static u32 tableGrow(u32 n, u32 fill) { return host_grow(n, fill); }
static u32 tableTryCall() { return host_trycall(); }
void codeSync() {}
#else
struct TableOp { int kind; std::vector<uint8_t> mod; std::vector<int32_t> ops; u32 n, fill; };  // 0 install, 1 grow, 2 try_call
static std::deque<TableOp> tableLog;  // (under codeMu)
static std::atomic<u32> tableLen;
static thread_local u32 tableAt;      // how much of it this thread's table has
// The C library has no thread exit hooks for thread_local destructors. wika's threads (a pool's, the ticker) never
// end, and the main thread's end is the process's: nothing to run.
extern "C" int __cxa_thread_atexit(void (*)(void*), void*, void*) { return 0; }
// exit(), replaced: the C library's runs the atexit handlers and closes stdio under locks, which a worker thread
// can't, as the main thread goes on (and its JavaScript can't end the process): a worker asks the main thread to
// (isolatesExit) and waits. On the main thread, output is flushed and the process ends; static objects are left as
// they are, and other threads may still be using them.
extern "C" void exit(int code) {
  fflush(stdout), fflush(stderr);
  if (!isolateMainThread()) {
    unwindLocks(nullptr);  // the main thread may need one to reach its exit check
    isolatesExit(code);
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static pthread_cond_t never = PTHREAD_COND_INITIALIZER;
    pthread_mutex_lock(&mu);
    for (;;) pthread_cond_wait(&never, &mu);
  }
  _Exit(code);
}
// malloc's memory (the C library's sbrk, replaced). A thread that grows the memory sees the new size at once, but
// V8 tells the other threads' instances (and their JavaScript) asynchronously, and until they hear, memory past the
// old end is out of bounds to them. So grow well ahead of use: what malloc hands out was grown long before. (And
// wika_init grows it to 768 MB, before any thread runs, in layout: most programs never grow it again.)
extern "C" void* sbrk(intptr_t inc) {
  constexpr size_t PAGE = 65536, AHEAD = 64 << 20;
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static size_t brk;
  pthread_mutex_lock(&mu);
  size_t have = __builtin_wasm_memory_size(0) * PAGE;
  if (!brk) brk = have;  // (malloc has had __heap_base..__heap_end, the linked initial memory)
  void* r = (void*)brk;
  if (inc < 0 || (uint64_t)brk + inc + AHEAD > (uint64_t)4 << 30) r = (void*)-1, errno = ENOMEM;  // (size_t is 32 bits)
  else if (brk + inc + AHEAD > have && __builtin_wasm_memory_grow(0, (brk + inc + AHEAD - have + PAGE - 1) / PAGE) == SIZE_MAX &&
           brk + inc > have && __builtin_wasm_memory_grow(0, (brk + inc - have + PAGE - 1) / PAGE) == SIZE_MAX)
    r = (void*)-1, errno = ENOMEM;  // (not even without the room ahead)
  else brk += inc;
  pthread_mutex_unlock(&mu);
  return r;
}
static void replay(const TableOp& o) {
  if (o.kind == 0) host_install(o.mod.empty() ? nullptr : o.mod.data(), (u32)o.mod.size(), o.ops.data(), (u32)o.ops.size() / 2);
  else if (o.kind == 1) host_grow(o.n, o.fill);
  else host_trycall();
}
static void tableSync() {  // (codeMu held)
  for (u32 n = tableLen.load(std::memory_order_acquire); tableAt < n; tableAt++) replay(tableLog[tableAt]);
}
void codeSync() {
  if (tableAt == tableLen.load(std::memory_order_acquire)) return;
  Locked code(codeMu);
  tableSync();
}
static u32 logged(TableOp&& o) {  // make the change here, then log it for the other threads
  Locked code(codeMu);
  tableSync();
  u32 r = o.kind == 0 ? (replay(o), 0) : o.kind == 1 ? host_grow(o.n, o.fill) : host_trycall();
  tableLog.push_back(std::move(o)), tableAt = tableLen.fetch_add(1, std::memory_order_release) + 1;
  eachVM([](VM* v, void*) { if (v != vm) __atomic_fetch_or(&v->poll, 32u, __ATOMIC_RELAXED); }, nullptr);
  return r;
}
static u32 tableInstall(const uint8_t* mod, u32 len, const int32_t* ops, u32 nops) {
  return logged({0, std::vector<uint8_t>(mod, mod + (mod ? len : 0)), std::vector<int32_t>(ops, ops + 2 * nops), 0, 0});
}
static u32 tableGrow(u32 n, u32 fill) { return logged({1, {}, {}, n, fill}); }
static u32 tableTryCall() { return logged({2, {}, {}, 0, 0}); }
#endif
struct Func { Code k; u32 slot; };
static bool recordInstalls;  // a server: what each jitCollect installed, for the next patch
// A patch names table slots by the server's numbers, and a client gives each its own (slotIn). relocs: where a module
// holds a slot, as offset * 2 + kind (0: a 5-byte LEB128 in code, 1: 10 decimal digits, in an export's or a
// function's name), so that a client whose slots differ can rewrite it.
// key: the module's (moduleKey); a patch made without modules' bytes names it by that alone, and the client's host
// finds the module (a Cloudflare Worker: the one uploaded).
// relocSlots: the slot at each reloc.
// addrs: where it holds an address of the image or an arena (a relocated RelKind: REL_OWN, REL_BOX, REL_ADDR), as
// offset * 2 + 1 for a 10-byte i64.const, offset * 2 for a 5-byte i32.const: a client where they sit elsewhere
// rewrites those (movedHere).
struct Install { std::vector<uint8_t> mod; std::vector<int32_t> ops; std::vector<u32> relocs, relocSlots; u32 bodies = 0; std::string key; std::vector<u32> addrs; };
// A padded signed LEB128 constant in code, 5 bytes (i32.const) or 10 (i64.const), written and read
static void putLeb(uint8_t* c, int64_t v, int n) { for (int i = 0; i < n; i++) c[i] = uint8_t((v >> (7 * i) & 0x7f) | (i < n - 1 ? 0x80 : 0)); }
static int64_t getLeb(const uint8_t* c, int n) {
  uint64_t v = 0;
  for (int i = 0; i < n; i++) v |= uint64_t(c[i] & 0x7f) << (7 * i);
  int bits = 7 * n;
  return bits < 64 && (v >> (bits - 1) & 1) ? int64_t(v | ~uint64_t(0) << bits) : (int64_t)v;
}
static std::vector<Install> installs;
static bool patchModules = true;  // a patch has the modules' bytes (wika_patch_record)
static std::string moduleKey(const std::vector<uint8_t>& b) {  // its length and FNV-1a (web/worker-runtime.js too)
  uint32_t h = 0x811c9dc5;
  for (uint8_t c : b) h = (h ^ c) * 0x01000193;
  char x[9];
  snprintf(x, sizeof x, "%08x", h);
  return std::to_string(b.size()) + "-" + x;
}
static std::string slotName(u32 s) { char b[11]; snprintf(b, sizeof b, "%010u", s); return b; }
static std::vector<Func> batch;            // installed by the next jitCollect
static std::vector<int32_t> ops;           // table copies to make after it
static std::vector<u32> freeSlots, retired;
static u32 undefSlot;
struct Mod { size_t bytes; int refs; };
static std::vector<Mod> mods;
struct LineTab { std::string name, file; std::vector<std::pair<int, int>> lines; int mod; std::vector<InlineSite> inl; };  // lines: (module offset, line)
static std::map<u32, LineTab> lineTabs;    // by body slot
static u32 tableGrown;  // times the table grew by 64 slots
static u32 tableEnd;    // its size, as far as slots go (the host's try_call slot may come before)
// A client's slots for a server's (slotIn, below)
static std::unordered_map<u32, u32> slotMap, slotBack;  // server -> client, client -> server
static std::unordered_set<u32> initFree, chunkSlots;   // free when wika_init ended; top levels not yet retired here
static u32 initEnd;
static size_t initMods;  // modules wika_init installed: their code holds C++ functions' table indices, the build's own
static bool lateAdapter;  // a native was bound after wika_init: its adapter, in a patch, would call this build's C++ index
// wika's slots start at SLOTS_FROM, past the C++ functions the linker put in the table (about 4600, fewer in
// wika-run.wasm, which has no compiler): so a patch's slot numbers are the same in every build (tools/wasm-reloc).
static constexpr u32 SLOTS_FROM = 8192;
static void grow64() {
  if (!tableGrown) {
    u32 at = tableGrow(0, 0);
    if (at > SLOTS_FROM) fputs("wika: the table holds more C++ functions than fit below SLOTS_FROM (src/wasm.cpp)\n", stderr), abort();
    if (at < SLOTS_FROM) tableGrow(SLOTS_FROM - at, undefSlot);
  }
  u32 first = tableGrow(64, undefSlot);
  tableGrown++, tableEnd = first + 64;
  for (u32 i = 64; i-- > 0;) freeSlots.push_back(first + i);
}
static u32 slot() {
  if (freeSlots.empty()) grow64();
  u32 s = freeSlots.back();
  return freeSlots.pop_back(), s;
}
CodeUnit* newStub() { return (CodeUnit*)(uintptr_t)slot(); }
void discardStub(CodeUnit* stub) { freeSlots.push_back(wa::slotOf(stub)); }
CodeUnit* jitInstall(Code& k) {
  u32 s = slot();
  batch.push_back({std::move(k), s});
  return (CodeUnit*)(uintptr_t)s;
}
// fetch and fetchAll, as in sys.cpp, but the host makes the requests (its fetch(), all at once); readFile and
// writeFile go to the host's read and save (a page: its files, or browser storage); env has no variables (nil), as
// a page has none. exec: not in this build yet.
static V fetchList(const std::string& json, const char* fn) {  // -> the list of results
  int n = host_fetch(json.c_str());
  if (n < 0) ERR("@host %s(): this host cannot make HTTP requests", fn);
  std::string r(n, 0);
  host_take(r.data());
  return fromJs(r);
}
static V n_fetch(V req) {
  fetchRequest(req, "fetch");
  return as<List>(fetchList("[" + toJs(req) + "]", "fetch"))->v().at(0);
}
static V n_fetchAll(V reqs) {
  if (!is(reqs, K::List)) ERR("@argument fetchAll() expects a list, got %s", typeName(reqs));
  for (V v : as<List>(reqs)->v()) fetchRequest(v, "fetchAll");
  return fetchList(toJs(reqs), "fetchAll");
}
// Background calls (spawn fetch(...)): here the host makes the call at spawn (isolate.cpp runs it then).
BgJob* bgJob(const std::string&, const V*) { return nullptr; }
static V n_readFile(V path) {
  std::string s;
  return readFile(std::string(strViewArg(path, "readFile", "the path")), s) ? box(newStr(s)) : NIL;
}
static V n_writeFile(V path, V text) {
  std::string p(strViewArg(path, "writeFile", "the path")), s(strViewArg(text, "writeFile", "the text"));
  if (!saveFile(p, &s)) ERR("@host writeFile(): could not write '%s'", p.c_str());
  return NIL;
}
static V n_removeFile(V path) {  // a file or an empty directory, through the host's save; false: nothing removed
  std::string p(strViewArg(path, "removeFile", "the path"));
  return boxb(saveFile(p, nullptr));
}
static V n_env(V name) { strViewArg(name, "env", "the name"); return NIL; }
static V n_environment() { return box(make<Map>()); }  // (no environment here)
static V n_wikaPath() { return NIL; }
static V n_printErr(V v) {  // as sys.cpp's: to stderr (the host's console.error, or node's stderr)
  std::string t = is(v, K::Str) ? std::string(as<Str>(v)->sv()) : toStr(v);
  t.push_back('\n');
  fflush(stdout), fwrite(t.data(), 1, t.size(), stderr), fflush(stderr);
  return NIL;
}
static V n_readLine() { return NIL; }  // (a page has no stdin: the end of input at once)
static V n_cwd() { return box(newStr("/")); }  // (a page's files are at its root)
[[noreturn]] static V n_exit(V code) {  // as sys.cpp's: the host ends the run (WASI proc_exit)
  if (!isNum(code) || num(code) != floor(num(code)) || num(code) < 0 || num(code) > 255)
    ERR("@argument exit() expects a whole number from 0 to 255, got %s", toStr(code).c_str());
  fflush(nullptr);
  exit((int)num(code));
}
// Processes and signals: a page has none (std/js's Node process names them, so they must exist)
[[noreturn]] static void noProcesses(const char* fn) { ERR("@host %s(): this build can't start processes or take signals (the native one can)", fn); }
static V n_exec(V) { noProcesses("exec"); }
static V n_execAll(V) { noProcesses("execAll"); }
static V n_startProcess(V) { noProcesses("startProcess"); }
static V n_readOutput(V) { noProcesses("readOutput"); }
static V n_writeInput(V, V) { noProcesses("writeInput"); }
static V n_closeInput(V) { noProcesses("closeInput"); }
static V n_waitProcess(V) { noProcesses("waitProcess"); }
static V n_killProcess(V, V) { noProcesses("killProcess"); }
static V n_waitSignal(V) { noProcesses("waitSignal"); }
static V n_processId() { return box(1.0); }  // (the page's one program)
// Serving HTTP and watching files: the native build's (src/serve.cpp)
[[noreturn]] static void noServing(const char* fn) { ERR("@host %s(): this build can't serve HTTP or watch files (the native one can)", fn); }
static V n_listen(V) { noServing("httpListen"); }
static V n_accept(V) { noServing("httpAccept"); }
static V n_respond(V, V) { noServing("httpRespond"); }
static V n_respondPart(V, V) { noServing("httpRespondPart"); }
static V n_closeServer(V) { noServing("httpClose"); }
static V n_watchFiles(V) { noServing("watchFiles"); }
static V n_fileChanges(V) { noServing("fileChanges"); }
static V n_unwatchFiles(V) { noServing("unwatchFiles"); }
void sysInit() {
  native<n_fetch>("fetch"), native<n_fetchAll>("fetchAll"), native<n_env>("env"); native<n_environment>("environment"), native<n_wikaPath>("wikaPath");
  native<n_readFile>("readFile"), native<n_writeFile>("writeFile"), native<n_removeFile>("removeFile");
  native<n_printErr>("printErr"), native<n_readLine>("readLine"), native<n_cwd>("cwd"), native<n_exit>("exit");
  native<n_exec>("exec"), native<n_execAll>("execAll"), native<n_startProcess>("startProcess"), native<n_readOutput>("readOutput");
  native<n_writeInput>("writeInput"), native<n_closeInput>("closeInput");
  native<n_waitProcess>("waitProcess"), native<n_killProcess>("killProcess"), native<n_waitSignal>("waitSignal"), native<n_processId>("processId");
  native<n_listen>("httpListen"), native<n_accept>("httpAccept"), native<n_respond>("httpRespond"), native<n_respondPart>("httpRespondPart");
  native<n_closeServer>("httpClose"), native<n_watchFiles>("watchFiles"), native<n_fileChanges>("fileChanges"), native<n_unwatchFiles>("unwatchFiles");
}
void patchStub(CodeUnit* stub, void* target) { ops.push_back((int32_t)wa::slotOf(stub)), ops.push_back((int32_t)wa::slotOf(target)); }
void jitRetire(CodeUnit* body) { Locked code(codeMu); retired.push_back(wa::slotOf(body)); }  // (wika_retire: the host)
void jitShiftLines(CodeUnit* body, int delta) {
  if (auto it = lineTabs.find(wa::slotOf(body)); it != lineTabs.end()) {  // (not an inlined function's lines: its own file's)
    for (auto& l : it->second.lines) if (!(l.second >> INL_SHIFT)) l.second += delta;
    for (auto& s : it->second.inl) if (!(s.callLine >> INL_SHIFT)) s.callLine += delta;
  }
}
size_t jitLive() {
  size_t n = 0;
  for (auto& m : mods) n += m.refs ? m.bytes : 0;
  return n;
}
// Direct calls: each body has a "replaced" cell (never freed: old code keeps its address), set once its stub leads
// elsewhere or it is retired, and cleared if its stub leads back to it (tier 2 retired: tier 1 again); a body whose
// cell is set sends a direct call on through its stub (Gen::finish).
static std::map<u32, u32> stubTo;           // stub slot -> the body it leads to
static std::map<u32, uint8_t*> cells;       // body slot -> its cell
// From a static arena: a cell's address goes into the code, so it may depend only on what was compiled, not on what
// malloc handed the running program (tools/wasm-reloc). A million bodies later: no longer the same on a server.
// (where layout puts it)
static constexpr size_t NCELLS = 1 << 20;
static uint8_t* cellArena;
static size_t cellsMade;
static uint8_t* newCell() { return cellsMade < NCELLS ? &cellArena[cellsMade++] : (uint8_t*)calloc(1, 1); }
static void replaced(u32 body) {
  if (auto it = cells.find(body); it != cells.end()) *it->second = 1;
}
size_t jitRoom() { return !interpMode ? SIZE_MAX : interpRoom(isolates > 1 ? std::vector<u32>{} : retired); }  // (as jitCollect frees them)
static void section(std::vector<uint8_t>& m, uint8_t id, const std::vector<uint8_t>& body) {
  m.push_back(id), wa::uleb(m, body.size()), m.insert(m.end(), body.begin(), body.end());
}
static void name(std::vector<uint8_t>& o, const std::string& s) { wa::uleb(o, s.size()), o.insert(o.end(), s.begin(), s.end()); }
void jitCollect() {  // install the batch as one module, then make the queued table changes
  using namespace wa;
  // (an interpreted body may still run on another thread, which a compiled one's module keeps alive: those wait
  // until the program is down to one isolate)
  for (u32 s : interpMode && isolates > 1 ? std::vector<u32>{} : retired) {
    ops.push_back((int32_t)s), ops.push_back(-1), freeSlots.push_back(s);
    if (interpMode) interpRetire(s);
    if (auto it = lineTabs.find(s); it != lineTabs.end()) mods[it->second.mod].refs--, lineTabs.erase(it);
  }
  if (!(interpMode && isolates > 1)) retired.clear();
  std::map<u32, u32> next = stubTo;  // where each stub leads once the queued changes are made
  for (size_t i = 0; i < ops.size(); i += 2) if (ops[i + 1] >= 0) next[ops[i]] = ops[i + 1];
  std::map<u32, u32> inBatch;        // body slot -> function index
  std::vector<u32> bodies;
  for (size_t i = 0; i < batch.size(); i++) inBatch[batch[i].slot] = (u32)i, bodies.push_back(batch[i].slot);
  std::vector<uint8_t*> fresh;       // the batch's cells (they go live after the queued changes)
  for (size_t i = 0; i < batch.size(); i++) fresh.push_back(newCell());
  std::vector<uint8_t> m{0, 'a', 's', 'm', 1, 0, 0, 0}, s;
  std::vector<u32> relocs, relocSlots, addrs;  // (Install's)
  u32 nbodies = 0;
  std::vector<std::vector<uint8_t>> interpBodies;  // interpMode: each body (locals, then code)
  if (!batch.empty()) {
    wa::uleb(s, 2 + NH), funcType(s, WIKA_SIG);
    for (int h = 0; h < NH; h++) funcType(s, HSIG[h]);
    funcType(s, "i:l");
    section(m, 1, s), s.clear();
    wa::uleb(s, 5);
    name(s, "env"), name(s, "memory"), s.insert(s.end(), {2, ONE_THREAD ? 0 : 3, 0});  // (threads: shared, as wika.wasm's)
    if (!ONE_THREAD) wa::uleb(s, 65536);
    name(s, "env"), name(s, "table"), s.insert(s.end(), {1, 0x70, 0, 0});
    name(s, "env"), name(s, "sp"), s.insert(s.end(), {3, I32, 1});
    name(s, "env"), name(s, "vm"), s.insert(s.end(), {3, I32, 1});  // global 1: the running isolate's VM block
    name(s, "env"), name(s, "tag"), s.insert(s.end(), {4, 0}), wa::uleb(s, 1 + H_THROW);
    section(m, 2, s), s.clear();
    wa::uleb(s, batch.size());
    for (size_t i = 0; i < batch.size(); i++) s.push_back(0);
    section(m, 3, s), s.clear();
    std::vector<u32> at;  // (each: where in s or sub; then in m)
    wa::uleb(s, batch.size());
    for (size_t i = 0; i < batch.size(); i++) at.push_back((u32)s.size() + 1), name(s, slotName(batch[i].slot)), s.push_back(0), wa::uleb(s, i);
    section(m, 7, s);
    for (size_t i = 0; i < at.size(); i++) relocs.push_back(u32(m.size() - s.size() + at[i]) * 2 + 1), relocSlots.push_back(batch[i].slot);
    s.clear(), at.clear();
    // Code: each body is its locals (fp; r0..r17; four temporaries; cached locals) and its instructions. Line tables record module offsets.
    // Branch hints (a custom section that must precede the code): by function, offsets within its body.
    std::vector<uint8_t> code, hints, hs;
    u32 hinted = 0;
    wa::uleb(code, batch.size());
    int mod = (int)mods.size();
    std::vector<std::tuple<size_t, int, u32>> codeRel;  // (body, offset in it, slot) of each slot in code
    std::vector<std::tuple<size_t, int, bool>> codeAddr;  // (body, offset in it, 64-bit) of each address in code
    std::vector<size_t> bodyAt;                    // where each body's instructions are in `code`
    for (size_t fi = 0; fi < batch.size(); fi++) {
      auto& f = batch[fi];
      for (size_t r = 0; r < f.k.rel.size(); r++) {  // calls to known functions (see RelKind), as padded LEB128
        auto [at, target] = f.k.rel[r];
        RelKind kind = r < f.k.relKind.size() ? (RelKind)f.k.relKind[r] : REL_SLOT;
        if (kind == REL_BOX) { putLeb(&f.k.c[at], int64_t(PTR | (uintptr_t)target), 10), codeAddr.push_back({fi, at, true}); continue; }
        if (kind == REL_ADDR) { putLeb(&f.k.c[at], (int32_t)(uintptr_t)target, 5), codeAddr.push_back({fi, at, false}); continue; }
        u32 stub = slotOf(target);
        auto body = next.find(stub);
        auto j = body == next.end() ? inBatch.end() : inBatch.find(body->second);
        auto leb = [&](int o, u32 v) { for (int i = 0; i < 5; i++) f.k.c[o + i] = uint8_t((v >> (7 * i) & 0x7f) | (i < 4 ? 0x80 : 0)); };
        switch (kind) {
          default:
          case REL_SLOT: leb(at, stub), codeRel.push_back({fi, at, stub}); break;
          case REL_OWN: putLeb(&f.k.c[at], (int32_t)slotOf(fresh[fi]), 5), codeAddr.push_back({fi, at, false}); break;
          case REL_CALL:
            if (j != inBatch.end()) f.k.c[at] = CALL, leb(at + 1, j->second), f.k.c[at + 6] = f.k.c[at + 7] = f.k.c[at + 8] = NOP;
            else f.k.c[at] = I32_CONST, leb(at + 1, stub), f.k.c[at + 6] = CALL_INDIRECT, f.k.c[at + 7] = f.k.c[at + 8] = 0, codeRel.push_back({fi, at + 1, stub});
            break;
        }
      }
      std::vector<uint8_t> runs{1, I32, NREG, I64, 4, I32}, locals;  // then the locals' caches, in runs of one type
      u32 nruns = 3;
      auto& w = f.k.wlocals;
      for (size_t i = 0, j; i < w.size(); i = j, nruns++) {
        for (j = i; j < w.size() && w[j] == w[i]; j++);
        wa::uleb(runs, j - i), runs.push_back(w[i]);
      }
      wa::uleb(locals, nruns), locals.insert(locals.end(), runs.begin(), runs.end());
      if (!f.k.hints.empty()) {
        wa::uleb(hs, fi), wa::uleb(hs, f.k.hints.size()), hinted++;
        for (auto [at, h] : f.k.hints) wa::uleb(hs, locals.size() + at), hs.push_back(1), hs.push_back(h);
      }
      wa::uleb(code, locals.size() + f.k.c.size());
      code.insert(code.end(), locals.begin(), locals.end());
      bodyAt.push_back(code.size());
      LineTab& t = lineTabs[f.slot] = {std::move(f.k.name), std::move(f.k.file), {}, mod, std::move(f.k.inl)};
      for (auto [at, line] : f.k.lines) t.lines.push_back({int((interpMode ? locals.size() : code.size()) + at), line});  // + where `code` lands, below
                                                                                                    // (interpMode: offsets in the body)
      code.insert(code.end(), f.k.c.begin(), f.k.c.end());
      if (interpMode) interpBodies.push_back(locals), interpBodies.back().insert(interpBodies.back().end(), f.k.c.begin(), f.k.c.end());
    }
    if (hinted) {
      name(hints, "metadata.code.branch_hint"), wa::uleb(hints, hinted), hints.insert(hints.end(), hs.begin(), hs.end());
      section(m, 0, hints);
    }
    size_t base = m.size() + 1 + 5;  // section id + a 5-byte size (padded below) = where `code` starts
    if (!interpMode) for (auto& f : batch) for (auto& l : lineTabs[f.slot].lines) l.first += (int)base;
    m.push_back(10);
    for (int i = 0; i < 5; i++) m.push_back(uint8_t((code.size() >> (7 * i) & 0x7f) | (i < 4 ? 0x80 : 0)));
    m.insert(m.end(), code.begin(), code.end());
    for (auto [fi, o, slot] : codeRel) relocs.push_back(u32(base + bodyAt[fi] + o) * 2), relocSlots.push_back(slot);
    for (auto [fi, o, wide] : codeAddr) addrs.push_back(u32(base + bodyAt[fi] + o) * 2 + wide);
    std::vector<uint8_t> names, sub;  // function names, for stack traces: name@slot
    name(names, "name"), wa::uleb(sub, batch.size());
    for (size_t i = 0; i < batch.size(); i++) {
      std::string n = lineTabs[batch[i].slot].name + "@" + slotName(batch[i].slot);
      wa::uleb(sub, i), wa::uleb(sub, n.size()), at.push_back(u32(sub.size() + n.size() - 10)), sub.insert(sub.end(), n.begin(), n.end());
    }
    names.push_back(1), wa::uleb(names, sub.size());
    size_t subAt = names.size();
    names.insert(names.end(), sub.begin(), sub.end());
    section(m, 0, names);
    for (size_t i = 0; i < at.size(); i++) relocs.push_back(u32(m.size() - names.size() + subAt + at[i]) * 2 + 1), relocSlots.push_back(batch[i].slot);
    nbodies = (u32)batch.size();
    mods.push_back({m.size(), (int)batch.size()});
    batch.clear();
  }
  if (interpBodies.size()) {  // no module: the bodies' slots get trampolines into the interpreter, before the queued changes
    std::vector<int32_t> all;
    interpAdd(bodies, interpBodies, all);
    all.insert(all.end(), ops.begin(), ops.end());
    tableInstall(nullptr, 0, all.data(), (u32)all.size() / 2);
    if (recordInstalls) installs.push_back({m, ops, relocs, relocSlots, nbodies, moduleKey(m), addrs});  // (a client interprets its bodies)
  } else if (m.size() > 8 || !ops.empty()) {
    tableInstall(m.size() > 8 ? m.data() : nullptr, (u32)m.size(), ops.data(), (u32)ops.size() / 2);
    if (recordInstalls) installs.push_back({m.size() > 8 ? m : std::vector<uint8_t>{}, ops, relocs, relocSlots, nbodies, m.size() > 8 ? moduleKey(m) : "", addrs});
  }
  for (size_t i = 0; i < fresh.size(); i++) cells[bodies[i]] = fresh[i];
  for (size_t i = 0; i < ops.size(); i += 2) {
    u32 dst = ops[i];
    if (ops[i + 1] < 0) { replaced(dst), cells.erase(dst), stubTo.erase(dst); continue; }  // a retired body
    auto it = stubTo.find(dst);
    if (it != stubTo.end() && it->second != (u32)ops[i + 1]) replaced(it->second);
    if (auto c = cells.find((u32)ops[i + 1]); c != cells.end()) *c->second = 0;  // (live again)
    stubTo[dst] = ops[i + 1];
  }
  ops.clear();
}
static Code thunk(std::initializer_list<uint8_t> c, const char* nm) { Code k; k.c = c, k.name = nm; return k; }
static void i32(Code& k, int32_t v) { k.c.push_back(wa::I32_CONST), wa::sleb(k.c, v); }
CodeUnit* staleThunk(int sym) {  // rt_stale(sym)
  using namespace wa;
  Code k = thunk({LOCAL_GET, SP, GLOBAL_SET, 0, I64_CONST}, "<stale>");  // C++ frames go below the caller's
  wa::sleb(k.c, sym), i32(k, 0), i32(k, (int32_t)slotOf(vm->helpers[H_STALE]));
  k.c.insert(k.c.end(), {CALL_INDIRECT, 1 + H_STALE, 0, UNREACHABLE, ENDOP});
  return jitInstall(k);
}
static V rt_ffi(V* w, Ext* e) {
  if (e->stub) ffiStub(e);
  double a[8] = {};
  std::string json[8];  // any and fn arguments, as JSON text
  for (int i = 0; i < e->n; i++) {
    V v = w[i];
    char t = ffiCheck(e, i, v);
    if (t == 'a' && is(v, K::Ref)) a[i] = -(double)as<Ref>(v)->id;  // a JavaScript value (a DOM node): its id, negated
    else if (t == 'a' || t == 'f') json[i] = toJs(v), a[i] = (double)(uintptr_t)json[i].c_str();
    else a[i] = t == 's' ? (double)(uintptr_t)as<Str>(v)->s() : t == 'B' ? (double)(uintptr_t)bufBytes(v) : t == 'N' ? 0 : num(v);  // a buffer: its address in memory
  }
  int failed = 0;
  double r = (syncDepth ? host_ffi_now : host_ffi)((int)(uintptr_t)e->fn - 1, e->sig, a, e->ret, &failed);
  if (failed) {  // it threw: a wika error here, which try can catch
    std::string m((size_t)r, 0);
    host_take(m.data());
    ERR("@js %s(): %s", symName(e->sym).c_str(), m.c_str());
  }
  if (e->ret == 'a' && r <= -2) return jsRef((u32)(-r - 2));  // a JavaScript value: its id, as -2 - id
  if (e->ret == 's' || e->ret == 'a') {
    if (r < 0) return NIL;
    std::string s((size_t)r, 0);
    host_take(s.data());
    return e->ret == 'a' ? fromJs(s) : box(newStr(s));
  }
  return e->ret == 'v' ? NIL : box(e->ret == 'i' ? (double)(int32_t)(int64_t)r : r);
}
CodeUnit* ffiCode(Ext* e) {  // rt_ffi(window, e)
  using namespace wa;
  Code k = thunk({LOCAL_GET, SP, GLOBAL_SET, 0, LOCAL_GET, W}, "<extern>");
  k.c.push_back(I32_CONST), k.relKind.resize(k.rel.size()), k.rel.push_back({(int)k.c.size(), e}), k.relKind.push_back(REL_ADDR);  // (relocated: an arena's)
  k.c.insert(k.c.end(), 5, 0), i32(k, (int32_t)slotOf(vm->helpers[H_FFI]));
  k.c.insert(k.c.end(), {CALL_INDIRECT, 1 + H_FFI, 0, ENDOP});
  return jitInstall(k);
}
// A C++ function V f(V* window) callable from wika code: a wasm adapter with the wika signature tells C++ where the
// wika stack is (the caller's sp) and passes the window on.
void* wikaAdapter(void* cpp) {
  lateAdapter |= initMods > 0;  // (a patch couldn't carry it: patchWalk refuses)
  using namespace wa;
  Code k = thunk({LOCAL_GET, SP, GLOBAL_SET, 0, LOCAL_GET, W}, "<native>");
  // (the C++ function's index, padded: another build's differs, and its line tables' offsets mustn't)
  k.c.push_back(I32_CONST), k.c.resize(k.c.size() + 5), putLeb(&k.c[k.c.size() - 5], (int32_t)slotOf(cpp), 5);
  k.c.insert(k.c.end(), {CALL_INDIRECT, 1 + NH, 0, ENDOP});
  return jitInstall(k);
}
// What each host function index names (lib, a newline, the name): a thread whose host didn't bind it (only the
// compiling thread's did) looks it up itself (wika_extern_name).
static std::vector<std::string> externNames;  // (under codeMu)
void* externLookup(const std::string& lib, const std::string& name, const char** err) {
  int i = host_extern(lib.c_str(), name.c_str());
  if (i >= 0) {
    Locked code(codeMu);
    if ((size_t)i >= externNames.size()) externNames.resize(i + 1);
    externNames[i] = lib + "\n" + name;
  }
  if (i == -2) *err = "cannot load";
  if (i == -3) *err = "pending";  // a module the host has not loaded yet
  return i < 0 ? nullptr : (void*)(uintptr_t)(i + 1);
}
// Wika code runs below this C++ frame. It lowers __stack_pointer on its way into C++ helpers and never raises it
// again, so put it back: otherwise each call from C++ starts lower, and a loop of them (expect grows) overflows.
V vmEnter(void* code, V* args) {
  void* sp = getsp();
  V r = ((V(*)(V*, void*, V, V, V, V))code)(args, sp, args[0], args[1], args[2], args[3]);
  setsp(sp);
  return r;
}

// ---------------- errors ----------------
[[noreturn]] void throwValue(V v, void*) { host_throw(v); }
void traceAdd(const std::string&) {}  // wasm traces come from the engine
std::string codeWhere(void*) { return ""; }
int hostCores() { return host_cores(); }
std::string hereWhere() {
  std::string s;
  if (int n = host_where(); n > 0) s.resize(n), host_take(s.data());
  return s;
}
static TLS jmp_buf* compileJmp;
static TLS std::string compileErr;
static TLS bool compileAtEnd;
void compileFail(const std::string& msg, bool atEnd) { compileErr = msg, compileAtEnd = atEnd, longjmp(*compileJmp, 1); }
// Where a compile error lands (no C++ exceptions: a longjmp, past destructors): close what the compile had open
// since the setjmp, as unwinding would. (The batch and queued table changes are dropped by the caller.)
struct Guard {
  jmp_buf* outer = compileJmp;
#if !ONE_THREAD
  Locked* locks = lockTop;
#endif
  int image = imageDepth();
  void landed() {
    compileJmp = outer, imageUnwind(image);
#if !ONE_THREAD
    unwindLocks(locks);
#endif
  }
};
bool guardCompile(void (*f)(void*), void* ctx, std::string* err, bool* atEnd) {  // a compile outside wika_compile (tier 2, a test body)
  jmp_buf jb;
  Guard g;
  compileJmp = &jb;
  if (setjmp(jb)) {
    g.landed();
    if (err) *err = compileErr;
    else batch.clear();
    if (atEnd) *atEnd = compileAtEnd;
    return false;
  }
  f(ctx), compileJmp = g.outer;
  return true;
}

// ---------------- fibers: the host switches wasm stacks; we switch the shadow stack, limit and GC roots ----------------
constexpr size_t FIBER_STACK = 256 << 10;
static char* mainLimit;
static std::map<Fiber*, void*> interpTops;  // interpMode: each switched-out context's innermost interpreted frame
ISO_LOCAL(mainLimit);
ISO_LOCAL(interpTops);
ISO_LOCAL(interpTop);
void fiberFree(Fiber* f) {
  if (interpMode) interpTops.erase(f);
  if (f->stack) free(f->stack), f->stack = nullptr, host_fiber_gone(f);
}
void fiberStack(Fiber* b) {
  b->stack = (char*)aligned_alloc(16, FIBER_STACK);
  if (!b->stack) ERR("@memory out of memory for fiber stacks");
  b->limit = b->stack + (16 << 10), b->top = (uintptr_t*)(b->stack + FIBER_STACK), b->sp = b->top;
}
static void use(Fiber* f) {
  fiberCur = f, stackTop = f ? f->top : fiberMainTop, vm->limit = f ? f->limit : mainLimit;
  if (interpMode) { auto it = interpTops.find(f); interpTop = it == interpTops.end() ? nullptr : it->second; }
}
static void enter(Fiber* f) { use(f), setsp(f ? f->sp : fiberMainSp); }  // f (null: main) runs again, on its shadow stack
static void leave() {  // save the running context's shadow stack
  if (interpMode) interpTops[fiberCur] = interpTop;
  if (Fiber* f = fiberCur) f->sp = getsp();
  else fiberMainSp = getsp(), fiberMainTop = stackTop, mainLimit = (char*)vm->limit;
}
__attribute__((noinline)) static void fiberBody(Fiber* f) {
  use(f), f->val = fiberCall(f);
  f->state = FIB_DONE, f->fn = NIL;
}
EXPORT(wika_fiber_start) void fiberStart(Fiber* f) { setsp(f->top), fiberBody(f); }  // no frame of its own: none on the resumer's stack
EXPORT(wika_fiber_fail) void fiberFail(Fiber* f, int kind, V v) {  // an error (1) or a main() restart (2) ended it
  f->fail = kind, f->val = kind == 3 ? box(newStr((const char*)(uintptr_t)v)) : v, f->state = FIB_DONE, f->fn = NIL;
  if (kind == 3) f->fail = 1;
}
void fiberRun(Fiber* f, bool start) {
  Fiber* from = fiberCur;
  leave(), fiberCur = f, host_resume(f, start), enter(from);
}
void fiberYield(Fiber* f) { leave(), host_yield(f), enter(f); }
void restartMain() { host_restart(); }

// ---------------- isolates' contexts (isolate.cpp): each its own wasm stack, which the host suspends and resumes ----
// A context is named by its shadow stack pointer while it waits (a fresh one by the top of its stack), which no other
// context can have.
static std::unordered_map<void*, void (*)()> freshCtx;  // made, not yet started: their entry
static Mutex ctxMu;                                     // (made on one thread, started on another)
void* ctxFrame(uintptr_t* top, void (*entry)()) { Locked l(ctxMu); return freshCtx[top] = entry, top; }
void ctxSwap(void** save, void* to) {
  void* sp = getsp();
  *save = sp, host_ctx_switch(sp, to), setsp(sp);
}
EXPORT(wika_ctx_start) void ctxStart(void* top) {  // the host starts a fresh context: on its own stack, at its entry
  setsp(top);
  void (*entry)();
  {
    Locked l(ctxMu);
    auto it = freshCtx.find(top);
    entry = it->second, freshCtx.erase(it);
  }
  entry();
}
void ctxGone(void* ctx) { host_ctx_gone(ctx); }
extern u32 tryCallSlot;  // interp.cpp
struct TryBox { int64_t payload; void (*body)(void*); void* ctx; };  // payload first: try_call stores it there
static int tryTramp(TryBox* b) { return b->body(b->ctx), 0; }
bool catchWika(void (*body)(void*), void* ctx, V* err, std::string* trace) {
  if (!__atomic_load_n(&tryCallSlot, __ATOMIC_ACQUIRE)) {
    Locked code(codeMu);
    if (!tryCallSlot) __atomic_store_n(&tryCallSlot, tableTryCall(), __ATOMIC_RELEASE);
  }
  codeSync();  // (another thread may have made it)
  TryBox b{0, body, ctx};
  if (((int (*)(u32, TryBox*))(uintptr_t)tryCallSlot)(wa::slotOf((void*)tryTramp), &b) != -1) return false;
  if (err) *err = (V)b.payload;
  if (int n; trace && (n = host_last_trace()) > 0) trace->resize(n), host_take(trace->data());
  return true;
}

// ---------------- files, paths, time ----------------
bool readFile(const std::string& path, std::string& out) {
  int n = host_read(path.c_str());
  if (n < 0) return false;
  out.resize(n), host_take(out.data());
  return true;
}
bool listDir(const std::string& path, std::vector<std::string>& out) {
  int n = host_list(path.c_str());
  if (n < 0) return false;
  std::string all(n, '\0');
  host_take(all.data());
  for (size_t b = 0, e; b < all.size(); b = e + 1) e = all.find('\0', b), out.push_back(all.substr(b, e - b));
  return std::sort(out.begin(), out.end()), true;
}
bool saveFile(const std::string& path, const std::string* text) { return host_save(path.c_str(), text ? text->c_str() : nullptr); }
std::string canonicalPath(const std::string& p) {  // resolve . and .. (the host gives absolute paths)
  std::vector<std::string> parts;
  for (size_t i = 0, j; i <= p.size(); i = j + 1) {
    j = p.find('/', i);
    if (j == std::string::npos) j = p.size();
    std::string s = p.substr(i, j - i);
    if (s == "..") { if (!parts.empty()) parts.pop_back(); }
    else if (!s.empty() && s != ".") parts.push_back(s);
  }
  std::string r;
  for (auto& s : parts) r += "/" + s;
  return r.empty() ? "/" : r;
}
void sleepFor(double s) { fflush(stdout), host_sleep(s); }
// The host runs wika in a child process (Node: web/run.mjs again). args: one per line, the file (empty: source) last.
// Its answer: "code timedOut outBytes\n" then stdout and stderr.
bool runProcess(const RunSpec& q, ProcResult& r) {
  std::string a, x;
  for (auto& s : q.args) a += s + "\n";
  if (q.extras()) {
    x = "{\"programArgs\":[";
    for (size_t i = 0; i < q.programArgs.size(); i++) x += (i ? "," : "") + quoteJson(q.programArgs[i]);
    x += "],\"env\":{";
    for (size_t i = 0; i < q.env.size(); i++) x += (i ? "," : "") + quoteJson(q.env[i].first) + ":" + quoteJson(q.env[i].second);
    x += "}";
    if (!q.cwd.empty()) x += ",\"cwd\":" + quoteJson(q.cwd);
    if (q.hasInput) x += ",\"input\":" + quoteJson(q.input);
    x += "}";
  }
  int n = host_run((a + q.file).c_str(), q.hasSource ? q.source.c_str() : nullptr, q.timeout, x.empty() ? nullptr : x.c_str());
  if (n < 0) return false;
  std::string res(n, 0);
  host_take(res.data());
  int to = 0;
  size_t outLen = 0, nl = res.find('\n');
  if (nl == std::string::npos || sscanf(res.c_str(), "%d %d %zu", &r.code, &to, &outLen) != 3) return false;
  r.timedOut = to, r.out = res.substr(nl + 1, outLen), r.err = res.substr(nl + 1 + outLen);
  return true;
}
static void safepoint() {  // rt_poll: a collection the allocator asked for, then the host's events
  u32 p = __atomic_fetch_and(&vm->poll, ~(1u | 2u | 32u), __ATOMIC_RELAXED);  // (others are set by other threads, for rt_poll)
  codeSync();
  if (gcWanted()) gcCollect();
  if (p & 1) syncDepth ? void(syncPoll = true) : vm->txn ? void(txnPollLater = true) : host_poll();  // reloads and typed lines wait for transactions to end
}
static V undefFn() { ERR("@not-callable call to undefined function"); }
static void rt_hot(void* t, V* args, int n) {  // a tier-1 body reached its call count
  u32 m = 0;
  for (int i = 0; i < n; i++) m |= u32(isNum(args[i])) << i;
  tierUp(t, m);
}
static u32 rt_osr(void* t, int loop) {  // (gen_wasm.h loopCount)
  CodeUnit* c = tierOSR(t, loop);
  if (c) codeSync();  // (threads: another thread may have compiled it, and this thread's table not have it yet)
  return c ? wa::slotOf(c) : 0;
}
void vmSwitched() { host_vm(vm), codeSync(); }
void platformInit() {
  stackTop = (uintptr_t*)&__stack_high, vm->limit = &__stack_low + (64 << 10), vmSwitched();
  vm->helpers[H_FFI] = (void*)rt_ffi, vm->helpers[H_HOT] = (void*)rt_hot, vm->helpers[H_OSR] = (void*)rt_osr;
  undefSlot = wa::slotOf(callable<undefFn>());
  jitCollect();
  for (u32 s : freeSlots) ops.push_back((int32_t)s), ops.push_back((int32_t)undefSlot);  // grown before undefFn existed
  jitCollect();
  pollHook = safepoint;
}

// ---------------- the state compiling writes (tools/wasm-reloc) ----------------
// The function table is the client's. A patch names slots by the server's numbers; slotIn gives each the client's
// own, the same number where that one is free (so a client that applied only patches has the server's: its modules
// need no rewriting, which a Cloudflare Worker, which can't compile them, relies on). The slots wika_init made are the
// same everywhere. A slot the server retired is the client's to free, except a top level's, which the client frees
// once it has run (wika_retire).
static bool initSlot(u32 s) { return s < initEnd && !initFree.count(s); }
static u32 slotIn(u32 s) {
  if (!s || initSlot(s)) return s;
  if (auto it = slotMap.find(s); it != slotMap.end()) return it->second;
  while (tableEnd <= s) grow64();
  u32 c;
  if (auto f = std::find(freeSlots.begin(), freeSlots.end(), s); f != freeSlots.end()) c = s, freeSlots.erase(f);
  else c = slot();
  return slotMap[s] = c, slotBack[c] = s, c;
}
uintptr_t codeIn(uintptr_t s) { return slotIn((u32)s); }
static void freeSlot(u32 c, std::vector<int32_t>& out) {  // the client's slot c: its code is gone
  out.push_back((int32_t)c), out.push_back(-1), freeSlots.push_back(c), chunkSlots.erase(c);
  if (interpMode) interpRetire(c);
  if (auto it = lineTabs.find(c); it != lineTabs.end()) mods[it->second.mod].refs--, lineTabs.erase(it);
  replaced(c), cells.erase(c), stubTo.erase(c);
  if (auto b = slotBack.find(c); b != slotBack.end()) slotMap.erase(b->second), slotBack.erase(b);
}
static void jitState(StateIO& io) {  // the function table's bookkeeping: its size, free slots, line tables, stubs, cells
  io.section("jit");
  u32 nb = (u32)batch.size(), no = (u32)ops.size(), grown = tableGrown, undef = undefSlot;
  io.raw(nb), io.raw(no), io.raw(undef);
  if (io.loading && (nb || no || !batch.empty() || !ops.empty())) stateFail("code waits to be installed");
  if (undef != undefSlot) stateFail("the server's wika.wasm is another build");
  // The client's own, as the server's are the server's (tools/wasm-reloc compares them between compiling twins
  // only: a client frees a top level when the server's patch does, which may be later than it did itself)
  io.section("slots");
  std::vector<u32> free = freeSlots, ret = retired;
  std::sort(free.begin(), free.end()), std::sort(ret.begin(), ret.end());
  io.raw(grown), io.pods(free), io.pods(ret);
  std::vector<Mod> ms(mods.begin() + std::min(initMods, mods.size()), mods.end());  // (not wika_init's: initMods)
  io.each(ms, [&](Mod& m) {
    uint64_t n = m.bytes;
    io.raw(n), io.raw(m.refs), m.bytes = n;
  });
  io.section("lines");  // (not wika_init's modules' bodies': each build's own, as initMods)
  auto own = [](const LineTab& t) { return (size_t)t.mod < initMods; };
  u32 n = (u32)std::count_if(lineTabs.begin(), lineTabs.end(), [&](auto& e) { return !own(e.second); });
  io.raw(n);
  auto it = lineTabs.begin();
  for (u32 i = 0; i < n; i++) {
    while (!io.loading && own(it->second)) ++it;
    u32 s = io.loading ? 0 : it->first;
    LineTab fresh;
    LineTab& t = io.loading ? fresh : it->second;
    io.raw(s), io.str(t.name), io.str(t.file), io.raw(t.mod), io.pods(t.lines);
    io.each(t.inl, [&](InlineSite& x) { io.str(x.name), io.str(x.file), io.raw(x.callLine); });
    if (io.loading) lineTabs[slotIn(s)] = std::move(fresh);
    else ++it;
  }
  // stubs and what they lead to; not those leading to a C++ function (a native's, bound by wika_init): its index is
  // the linker's, each build's own (SLOTS_FROM)
  auto cpp = [](u32 b) { return b && b < SLOTS_FROM; };
  std::vector<std::pair<u32, u32>> to;
  for (auto [a, b] : stubTo) if (!cpp(b)) to.push_back({a, b});
  io.pods(to);
  if (io.loading) {
    std::erase_if(stubTo, [&](auto& e) { return !cpp(e.second); });
    for (auto [a, b] : to) stubTo[slotIn(a)] = slotIn(b);
  }
  // cells: a body's that is no longer live was replaced (set to 1), as jitCollect does
  std::vector<std::pair<u32, uint8_t*>> live(cells.begin(), cells.end());
  io.pods(live);
  for (auto& [s, c] : live) io.raw(*c);
  if (io.loading) {
    std::map<u32, uint8_t*> next;
    for (auto [s, c] : live) next[slotIn(s)] = c;
    for (auto [s, c] : cells) if (auto f = next.find(s); (f == next.end() && !chunkSlots.count(s)) || (f != next.end() && f->second != c)) *c = 1;
    for (auto [s, c] : cells) if (!next.count(s) && chunkSlots.count(s)) next[s] = c;
    cells = std::move(next);
  }
  uint64_t made = cellsMade;
  io.raw(made), cellsMade = made;
  // what each host function index names: a client's host binds it when it is first called (wika.js, externResolve)
  io.each(externNames, [&](std::string& n) { io.str(n); });
}
// Where the image and the arenas are (tools/wasm-reloc): addrOut and addrIn, for state; for code, a patch says where
// the server's were (whereState, in its install part), and a client where one sits elsewhere rewrites each address
// in the patch's modules (Install's addrs) by as much as that area moved (movedHere). The image hangs from the top
// of the heap's region, so it moves with the top: the heap's size may differ.
std::pair<uintptr_t, size_t> heapRegion();  // gc.cpp
std::pair<uintptr_t, size_t> extArenaAt();  // rt.cpp
size_t extArenaBytes();
void extArenaPlace(void* at);
size_t heapRegionBytes();  // gc.cpp
extern uint8_t* fixedRegion;
// The address space: the cell arena, the extern records' and the heap's region (the image hangs from its top) at
// one address in every build (FIXED_AT, past the stack and data: malloc is at 9.2 MB here in wika.wasm, wika-run.wasm
// and wika-mt.wasm), so a patch's addresses in code are the same in each and its modules need no rewriting (a
// Cloudflare Worker can't compile a rewritten one). Memory past it is malloc's again. Where malloc is already past
// FIXED_AT (a build linked with a larger initial memory), they go where malloc puts them, and a patch's addresses
// are rewritten (movedHere). wika-mt.wasm then grows its memory to 768 MB, before any thread runs: see sbrk.
static constexpr uintptr_t FIXED_AT = 12 << 20, WASM_PAGE = 1 << 16;
static u32 movePages, moveCells, moveExts;  // wika_move's
static void layout() {
  auto up = [](size_t n) { return (n + WASM_PAGE - 1) / WASM_PAGE * WASM_PAGE; };
  size_t cells = up(NCELLS + 4096), exts = up(extArenaBytes() + 64 * 64), region = heapRegionBytes();
  uintptr_t at = FIXED_AT + uintptr_t(movePages) * WASM_PAGE, cur = (uintptr_t)sbrk(0);
  uint8_t* p;
  if (cur <= at && sbrk(at - cur) != (void*)-1 && (p = (uint8_t*)sbrk(cells + exts + region)) == (uint8_t*)at)
    cellArena = p, extArenaPlace(p + cells), fixedRegion = p + cells + exts;
  else cellArena = (uint8_t*)calloc(1, cells), extArenaPlace(calloc(1, exts));
  cellArena += std::min<size_t>(moveCells, 4096), extArenaPlace((uint8_t*)extArenaAt().first + std::min<size_t>(moveExts, 64) * 64);
#if _REENTRANT
  constexpr size_t RESERVE = size_t(768) << 20;  // (sbrk hands it out from where it is: growing it later is slow)
  if (size_t have = __builtin_wasm_memory_size(0) * WASM_PAGE; have < RESERVE) __builtin_wasm_memory_grow(0, (RESERVE - have) / WASM_PAGE);
#endif
}
static void areas(uintptr_t lo[3], size_t n[3]) {
  auto [hlo, hn] = heapRegion();
  auto [elo, en] = extArenaAt();
  lo[0] = hlo, n[0] = hn, lo[1] = (uintptr_t)cellArena, n[1] = NCELLS, lo[2] = elo, n[2] = en;
}
uint64_t addrOut(uintptr_t a) {
  uintptr_t lo[3];
  size_t n[3];
  areas(lo, n);
  if (a - lo[0] < n[0]) return uint64_t(1) << 40 | (lo[0] + n[0] - a);  // (the image: below the region's top)
  for (int i = 1; i < 3; i++) if (a - lo[i] < n[i]) return uint64_t(i + 1) << 40 | (a - lo[i]);
  return a;
}
uintptr_t addrIn(uint64_t a) {
  int i = int(a >> 40 & 7);
  if (!i || i > 3) return (uintptr_t)a;
  uintptr_t lo[3];
  size_t n[3];
  areas(lo, n);
  uintptr_t off = uintptr_t(a & ((uint64_t(1) << 40) - 1));
  return i == 1 ? lo[0] + n[0] - off : lo[i - 1] + off;
}
uint64_t bitsOut(uintptr_t a) { return a; }  // (a slot: slotIn, where it is a function's)
uintptr_t bitsIn(uint64_t a) { return (uintptr_t)a; }
struct Move { uintptr_t lo, n; intptr_t d; };
static std::vector<Move> moves;  // (as a patch loads: the areas that moved)
static uintptr_t movedHere(uintptr_t a) {
  for (auto& m : moves) if (a - m.lo < m.n) return a + m.d;
  char t[96];
  snprintf(t, sizeof t, "address %#lx in code is in neither the image nor an arena", (unsigned long)a);
  stateFail(t);
}
static void whereState(StateIO& io) {
  uintptr_t lo[3];
  size_t n[3];
  areas(lo, n);
  uint64_t was[6] = {lo[0], n[0], lo[1], n[1], lo[2], n[2]};
  for (auto& x : was) io.raw(x);
  if (!io.loading) return;
  moves.clear();  // (the image by its top: the heap's size may differ)
  moves.push_back({(uintptr_t)was[0], (uintptr_t)was[1], (intptr_t)((lo[0] + n[0]) - (was[0] + was[1]))});
  for (int i = 1; i < 3; i++) moves.push_back({(uintptr_t)was[2 * i], (uintptr_t)was[2 * i + 1], (intptr_t)(lo[i] - was[2 * i])});
  if (std::all_of(moves.begin(), moves.end(), [](const Move& m) { return !m.d; })) moves.clear();
}
// Before wika_init, for tools/wasm-reloc: the arenas and the heap's region start further in (`pages` 64 KB pages past
// FIXED_AT; the cells `cells` bytes and the extern records `exts` times 64 bytes into their arenas), as they would
// where malloc had them.
EXPORT(wika_move) void wikaMove(u32 pages, u32 cells, u32 exts) { movePages = pages, moveCells = cells, moveExts = exts; }
static void stateWalk(StateIO& io) {
  symbolsState(io), globalsState(io), imageState(io), typesState(io), effectsState(io), expectsState(io), propsState(io);
  sharedState(io), gpuState(io), jitState(io);
}
static Compiled last;  // the last compile (or patch applied)
static StateIO saved;
// The state as bytes, then wika_state_sections: "name offset" lines (tools/wasm-reloc/reloc.mjs compares instances')
EXPORT(wika_state) const uint8_t* wikaState(u32* len) {
  Locked code(codeMu);
  saved = {}, stateWalk(saved), *len = (u32)saved.b.size();
  return saved.b.data();
}
EXPORT(wika_state_sections) const char* wikaStateSections() {
  static std::string t;
  t.clear();
  for (auto& [n, at] : saved.sections) t += n + " " + std::to_string(at) + "\n";
  return t.c_str();
}
// A patch: what a compile changed, for a client that has no sources (and doesn't compile) to apply. The state
// after the compile, the modules it installed, and what wika_compile returns and the host then reads.
struct PatchInfo { u32 chunk; bool mainChanged; std::string log; std::vector<int> newVars; std::vector<TestCase> tests; bool tier = false; };
static bool tierPatching = false;  // the patch to make is a tier-up's: the last compile's results (its tests) stay
static void patchWalk(StateIO& io, PatchInfo& c) {
  stateWalk(io);
  io.section("install");
  if (!io.loading && lateAdapter) stateFail("a native was bound after wika_init, and its adapter's code calls a C++ function by this build's index: bind natives at wika_init");
  if (!io.loading)
    for (auto& x : installs)
      for (size_t i = 1; i < x.ops.size(); i += 2)
        if (x.ops[i] > 0 && (u32)x.ops[i] < SLOTS_FROM) stateFail("a stub leads to a C++ function, by this build's table index: a patch can't carry that");
  whereState(io);
  io.each(installs, [&](Install& x) {
    bool has = io.loading || patchModules ? !x.mod.empty() : false;
    io.str(x.key), io.raw(has);
    if (has) io.bytes(x.mod);
    io.pods(x.ops), io.pods(x.relocs), io.pods(x.relocSlots), io.raw(x.bodies), io.pods(x.addrs);
  });
  io.section("compiled");
  io.raw(c.chunk), io.raw(c.mainChanged), io.str(c.log), io.pods(c.newVars), io.raw(c.tier);
  io.each(c.tests, [&](TestCase& t) { io.str(t.name), io.str(t.file), io.str(t.pending), io.raw(t.line), io.bits(t.code), io.raw(t.hash); });
}
// a server, from now on; modules: whether its patches carry the modules' bytes (else only their keys)
EXPORT(wika_patch_record) void wikaPatchRecord(int modules) { recordInstalls = true, patchModules = modules, installs.clear(); }
// After wika_compile (chunk: what it returned, 0 after an error, which changes state too): the patch, as bytes
EXPORT(wika_patch) const uint8_t* wikaPatch(u32* len, u32 chunk) {
  Locked code(codeMu);
  PatchInfo c{chunk, chunk && last.mainChanged, chunk ? last.log : "", chunk ? last.newVars : std::vector<int>{}, chunk ? last.tests : std::vector<TestCase>{}};
  c.tier = std::exchange(tierPatching, false);
  saved = {}, patchWalk(saved, c), installs.clear(), *len = (u32)saved.b.size();
  return saved.b.data();
}
// A module's bodies (each one's locals, then its code), as the interpreter takes them: its code section's entries
static std::vector<std::vector<uint8_t>> codeBodies(const std::vector<uint8_t>& m) {
  std::vector<std::vector<uint8_t>> out;
  auto leb = [&](size_t& at) { u32 v = 0; for (int sh = 0;; sh += 7) { uint8_t b = m[at++]; v |= u32(b & 0x7f) << sh; if (!(b & 0x80)) return v; } };
  for (size_t at = 8; at < m.size();) {
    uint8_t id = m[at++];
    u32 n = leb(at);
    size_t end = at + n;
    if (id == 10) {
      for (u32 k = leb(at); k--;) { u32 len = leb(at); out.emplace_back(m.begin() + at, m.begin() + at + len), at += len; }
      return out;
    }
    at = end;
  }
  return out;
}
// A client: apply a patch, made by a server that compiled the same things this one applied before. Returns what
// wika_compile would have: the new top level's slot, 0 if that compile failed.
EXPORT(wika_patch_apply) u32 wikaPatchApply(const uint8_t* p, u32 len) {
  Locked code(codeMu);
  StateIO io;
  io.loading = true, io.b.assign(p, p + len);
  PatchInfo c;
  patchWalk(io, c);
  if (io.at != len) stateFail("bytes left over");
  for (auto& in : installs) {
    std::vector<int32_t> o;
    for (size_t i = 0; i < in.ops.size(); i += 2) {
      u32 dst = (u32)in.ops[i];
      if (in.ops[i + 1] >= 0) { o.push_back((int32_t)slotIn(dst)), o.push_back((int32_t)slotIn((u32)in.ops[i + 1])); continue; }
      auto f = slotMap.find(dst);  // retired on the server
      if (f == slotMap.end()) continue;
      u32 cs = f->second;
      auto r = std::find(retired.begin(), retired.end(), cs);
      if (!chunkSlots.count(cs)) freeSlot(cs, o);
      else if (r != retired.end()) retired.erase(r), freeSlot(cs, o);  // a top level this client has run
      else slotMap.erase(f), slotBack.erase(cs);                       // one still running: freed once it has run
    }
    for (size_t i = 0; i < in.relocs.size(); i++) {  // the client's slot numbers, where they differ
      u32 r = in.relocs[i], at = r / 2, s = in.relocSlots[i], cs = slotIn(s);
      if (cs == s) continue;
      if (in.mod.empty()) stateFail("module " + in.key + " came without its bytes, and this client's function table isn't the server's: it needs them, to give the module its own slots");
      if (r & 1) { std::string d = slotName(cs); memcpy(&in.mod[at], d.data(), 10); }
      else for (int i = 0; i < 5; i++) in.mod[at + i] = uint8_t((cs >> (7 * i) & 0x7f) | (i < 4 ? 0x80 : 0));
    }
    if (!moves.empty() && !in.addrs.empty()) {  // the client's addresses, where its image or arenas sit elsewhere
      if (in.mod.empty()) stateFail("module " + in.key + " came without its bytes, and this client's image or arenas aren't where the server's are: it needs them, to rewrite their addresses");
      for (u32 r : in.addrs) {
        uint8_t* c = &in.mod[r / 2];
        if (r & 1) { V v = (V)getLeb(c, 10); putLeb(c, int64_t((v & ~ADDR) | movedHere(v & ADDR)), 10); }
        else putLeb(c, (int32_t)movedHere((u32)getLeb(c, 5)), 5);
      }
    }
    if (!in.key.empty()) mods.push_back({(size_t)std::stoull(in.key), (int)in.bodies});  // (the key starts with its size)
    if (interpMode && !in.mod.empty()) {  // the interpreter runs the module's bodies (its code section), at their slots
      std::vector<u32> slots;  // (each export's: the first relocs)
      for (u32 i = 0; i < in.bodies; i++) slots.push_back(slotIn(in.relocSlots[i]));
      std::vector<std::vector<uint8_t>> bodies = codeBodies(in.mod);
      if (bodies.size() != slots.size()) stateFail("module " + in.key + ": its bodies aren't its exports");
      std::vector<int32_t> all;
      interpAdd(slots, bodies, all);
      all.insert(all.end(), o.begin(), o.end());
      tableInstall(nullptr, 0, all.data(), (u32)all.size() / 2);
    } else if (in.mod.empty() && !in.key.empty()) {
      if (interpMode) stateFail("module " + in.key + " came without its bytes: the interpreter needs them, to run its bodies");
#if ONE_THREAD
      host_install_key(in.key.c_str(), o.data(), (u32)o.size() / 2);
#else
      stateFail("a patch without its modules' bytes, in the threads build");
#endif
    } else tableInstall(in.mod.empty() ? nullptr : in.mod.data(), (u32)in.mod.size(), o.data(), (u32)o.size() / 2);
  }
  if (!installs.empty()) {  // (as the server frees what it retired: when it installs code)
    std::vector<int32_t> o;
    for (u32 cs : std::vector<u32>(retired)) if (!slotBack.count(cs)) std::erase(retired, cs), freeSlot(cs, o);
    if (!o.empty()) tableInstall(nullptr, 0, o.data(), (u32)o.size() / 2);
  }
  installs.clear();
  if (c.tier) return 0;  // (a tier-up's code: what the last compile returned, as its tests, stays)
  u32 chunk = slotIn(c.chunk);
  if (chunk) chunkSlots.insert(chunk);
  // A tier patch installs code while a test may still be running. Its test list
  // belongs to the source patch that scheduled it.
  if (chunk) for (auto& t : c.tests) t.code = (void*)codeIn((uintptr_t)t.code);
  else c.tests = std::move(last.tests);
  last = {};
  last.chunk = (void*)(uintptr_t)chunk, last.mainChanged = c.mainChanged, last.log = c.log, last.newVars = c.newVars;
  last.tests = std::move(c.tests);
  return chunk;
}

// A server: the client's reload failed (its top level or reload() raised). The patch that brings the old code back,
// made as rollbackReload does, by compiling the previous sources again; the client puts back the data itself.
EXPORT(wika_revert_patch) const uint8_t* wikaRevertPatch(u32* len) {
  Locked code(codeMu);
  std::string err;
  if (!revertReload(last.newVars, &err)) fprintf(stderr, "[wika] the previous code did not compile again: %s\n", err.c_str());
  PatchInfo c{0, false, "", {}};
  c.tier = std::exchange(tierPatching, false);
  saved = {}, patchWalk(saved, c), installs.clear(), *len = (u32)saved.b.size();
  return saved.b.data();
}
// A client: its reload failed. The data as it was before (txnAbort), then the old code (the server's revert patch).
EXPORT(wika_patch_revert) void wikaPatchRevert(const uint8_t* p, u32 len) {
  txnAbort();
  wikaPatchApply(p, len);
  fputs("[wika] reload rolled back: the program's data and code are as they were before it\n", stderr);
}

// ---------------- the host's entry points ----------------
static TLS std::string text;  // what the last string-returning export returned
EXPORT(wika_std) void wikaStd(const char* dir) { stdRoot = canonicalPath(dir); }  // the host says where std/ is
// flags: 1 verbose, 2 no tier 2 (nothing compiles after a program loads: a Cloudflare Worker can't compile code)
// 4 interpret the compiled code (interp.cpp) instead of installing it: a host that can't compile at all), 8 count steps,
// 16 the optimizing tier (opt.cpp, lower_wasm.h) before tier 2
// o.m as a value (rt.cpp boundMethod): a0 = the closure over [o, m]; m's code, with o as the first argument and in
// the window's first slot (a parameter's home)
static CodeUnit* boundThunk() {
  using namespace wa;
  Code k = thunk({LOCAL_GET, W}, "<method value>");
  auto envAt = [&](int i) { k.c.insert(k.c.end(), {LOCAL_GET, A0, I32_WRAP, I64_LOAD, 3}), uleb(k.c, CLO_ENV + 8 * i); };
  envAt(0), k.c.insert(k.c.end(), {I64_STORE, 3, 0});
  k.c.insert(k.c.end(), {LOCAL_GET, W, LOCAL_GET, SP}), envAt(0);
  for (u32 a = A0 + 1; a < A0 + NA; a++) k.c.insert(k.c.end(), {LOCAL_GET, (uint8_t)a});
  envAt(1), k.c.insert(k.c.end(), {I32_WRAP, I32_LOAD, 2}), uleb(k.c, offsetof(Fn, code));
  k.c.insert(k.c.end(), {CALL_INDIRECT, 0, 0, ENDOP});
  return jitInstall(k);
}
EXPORT(wika_init) void wikaInit(int flags) {  // installs the natives' adapters
  verbose = flags & 1, interpMode = flags & 4;
  const bool interpOpt = flags & 256;
  noTier = (flags & 2) || (interpMode && (!interpOpt || !(flags & 16) || !ONE_THREAD));
  stepsOn = flags & 8;  // count steps in all code, budget() or not (fuel.cpp)
  optWasm = flags & 16;
  osrWasm = !(flags & 64) && !interpMode;
  if (flags & 128) profileStart(PASS_COUNTS, 0);  // wika --profile: exact counts per function (profile.cpp), all in tier 1
  if (flags & 32) hotAt = 2;  // (testing the tiers: WIKA_HOT in web/run.mjs)
  layout();
  if (interpMode) interpInit();
  rtInit();
  boundCode = boundThunk();
  // Code calls helpers through the table. A C++ function's index there is the linker's, which another build
  // (wika-run.wasm) numbers otherwise, so each gets a slot of wika's own (copied into it), the same in every build.
  for (int h = 0; h < NH; h++)
    if (vm->helpers[h]) ops.push_back((int32_t)slot()), ops.push_back((int32_t)wa::slotOf(vm->helpers[h])), vm->helpers[h] = (void*)(uintptr_t)ops[ops.size() - 2];
  jitCollect(), refRelease = host_ref_gone;
  initEnd = tableEnd, initFree = {freeSlots.begin(), freeSlots.end()}, initMods = mods.size();  // (slotIn: these are the same everywhere)
}
EXPORT(wika_extern_name) const char* wikaExternName(int i) {  // "lib\nname" of host function i, or ""
  Locked code(codeMu);
  return (text = i >= 0 && (size_t)i < externNames.size() ? externNames[i] : ""), text.c_str();
}
EXPORT(wika_extern_count) int wikaExternCount() { Locked code(codeMu); return (int)externNames.size(); }  // host functions named
EXPORT(wika_set_trycall) void wikaSetTryCall(u32 slot) { interpSetTryCall(slot); }  // the host's try_call (see interp.cpp)
EXPORT(wika_isolates) int wikaIsolates() { return isolates; }  // running now: the program's first, and those it spawned
EXPORT(wika_seed) void wikaSeed(double seed) { isolateSeed = (uint64_t)seed; }  // --seed n
EXPORT(wika_arg) void wikaArg(const char* a) { programArgs.push_back(a); }  // what follows the file: args()
EXPORT(wika_threads) void wikaThreads(int n) { isolateThreads = n; }               // --threads n
#if !ONE_THREAD
EXPORT(wika_exit_request) void wikaExitRequest(int code) { unwindLocks(nullptr), isolatesExit(code); }  // a worker thread's exit (or trap)
#endif
EXPORT(wika_heap) void wikaHeap(u32 mb) { gcRegion(size_t(mb) << 20); }  // before wika_init
void setUntimed(bool on);  // test.cpp
EXPORT(wika_untimed) void wikaUntimed(u32 on) { setUntimed(on); }  // a host whose clock stands still while code runs
EXPORT(wika_alloc) char* wikaAlloc(u32 n) { return (char*)malloc(n); }
EXPORT(wika_free) void wikaFree(char* p) { free(p); }
// Compile a file (text null) or REPL input; returns the chunk's slot, 0 after an error (printed), -1 if input ended early,
// -2 if it needs modules the host has not loaded yet (wika_info(3) lists them).
EXPORT(wika_compile) int wikaCompile(const char* path, int reload, int echo, const char* src, int tests) {
  jmp_buf jb;
  Guard g;
  compileJmp = &jb;
  if (setjmp(jb)) {
    g.landed(), batch.clear(), ops.clear();
    if (!modulesPending.empty()) return -2;  // the host loads them (wika_info(3)) and compiles again
    if (echo && compileAtEnd) return -1;
    if (tests) return reportCompileError(compileErr), 0;
    return fflush(stdout), fprintf(stderr, "%s\n", compileErr.c_str()), 0;
  }
  std::string t = src ? src : "";
  last = compile(path, reload, echo, src ? &t : nullptr, tests);
  compileJmp = g.outer;
  return (int)wa::slotOf(last.chunk);
}
// 0: the reload log, 1: the files compiled, 2: the last compile error, 3: the modules it waits for
EXPORT(wika_info) const char* wikaInfo(int what) {
  text = what == 0 ? last.log : what == 2 ? compileErr : "";
  if (what == 1) for (auto& f : last.files) text += f + "\n";
  if (what == 3) for (auto& m : modulesPending) text += m + "\n";
  return text.c_str();
}
EXPORT(wika_main_changed) int wikaMainChanged() { return last.mainChanged; }
EXPORT(wika_sources_hash) const char* wikaSourcesHash() { static std::string h; Locked code(codeMu); return (h = sourcesHash()).c_str(); }
EXPORT(wika_fn) int wikaFn(const char* nm) {  // a top-level fn of no arguments: its stub, else 0
  int s = symFind(nm);
  Global* g = s < 0 ? nullptr : fnNamed(s);
  return g && ((Fn*)g->o)->arity == 0 ? (int)wa::slotOf(g->stub) : 0;
}
EXPORT(wika_pin_fn) int wikaPinFn(const char* nm) {  // a top-level fn, pinned for wika_apply: its id, else -1
  int s = symFind(nm);
  Global* g = s < 0 ? nullptr : fnNamed(s);
  return g ? jsPin(box(g->o)) : -1;
}
EXPORT(wika_call) V wikaCall(int slot) { return vmCall((void*)(uintptr_t)slot); }
EXPORT(wika_retire) void wikaRetire(int slot) { jitRetire((CodeUnit*)(uintptr_t)slot); }
void tierElsewhere(void* t, u32 m) { host_hot((u32)(uintptr_t)t, m); }
EXPORT(wika_tier_up) u32 wikaTierUp(u32 t, u32 m) { return tierPatching = true, tierUpFor((void*)(uintptr_t)t, m & 127); }
// n slots for a client's own code, which a server's patches know nothing of (tools/wasm-reloc: a client whose
// function table differs from the server's)
EXPORT(wika_slots_take) void wikaSlotsTake(int n) { Locked code(codeMu); while (n-- > 0) tableInstall(nullptr, 0, std::vector<int32_t>{(int32_t)slot(), (int32_t)undefSlot}.data(), 1); }
EXPORT(wika_replay_begin) void wikaReplayBegin(const char* log, int record) { replayBegin(log, record); }  // see replay.cpp
EXPORT(wika_replay_log) const char* wikaReplayLog() { return (text = replayLog()).c_str(); }
EXPORT(wika_profile_report) const char* wikaProfileReport() { return (text = profileReport()).c_str(); }  // --profile
EXPORT(wika_profile_time) void wikaProfileTime(const char* names) { profileTime(names), profileStart(PASS_TIME, 0); }  // --time f,g
EXPORT(wika_str) const char* wikaStr(V v) { return (text = toStr(v)).c_str(); }
EXPORT(wika_error_line) const char* wikaErrorLine(V v) { return (text = errorLine(v)).c_str(); }  // with its [code]
// The program ended (failed: with an error): wait for the isolates it started (stopping them if it failed). "" or
// what fails it now: a deadlock among them, or one that failed with nothing joining it. (Suspending: call it promising.)
EXPORT(wika_isolates_finish) const char* wikaIsolatesFinish(int failed) { return (text = isolatesFinish(failed)).c_str(); }
EXPORT(wika_where) const char* wikaWhere(int slot, int off) {  // "name (file:line)" for a frame at module offset off
  Locked code(codeMu);  // (another thread's compile may be adding to them)
  auto it = lineTabs.find(slot);
  if (it == lineTabs.end() || it->second.file.empty()) return "";
  int line = 0;
  for (auto [at, l] : it->second.lines) if (at <= off) line = l;
  text.clear();  // code inlined there: a frame per function, the innermost first, one per line
  for (int n = 0; line >> INL_SHIFT && n < 64; n++) {
    const InlineSite& s = it->second.inl.at(size_t(line >> INL_SHIFT) - 1);
    text += s.name + " (" + s.file + ":" + std::to_string(line & ((1 << INL_SHIFT) - 1)) + ")\n";
    line = s.callLine;
  }
  return (text += it->second.name + " (" + it->second.file + ":" + std::to_string(line) + ")").c_str();
}
// interpMode: the interpreted frames' trace (as wika_where gives them) when a wika exception is thrown; reset: the
// host caught one, so no interpreted frame is active
EXPORT(wika_interp_trace) const char* wikaInterpTraceText() { return (text = interpTrace_(wikaWhere)).c_str(); }
EXPORT(wika_interp_reset) void wikaInterpReset() { interpTop = nullptr; }
EXPORT(wika_live) u32 wikaLive() { return (u32)jitLive(); }
// wika test: the host calls the top level, then each test's code, catching errors (see test.cpp for the rest)
EXPORT(wika_tests_begin) void wikaTestsBegin(int json, const char* filter) { testsBegin({json != 0, filter}); }
EXPORT(wika_test_count) int wikaTestCount() { return (int)last.tests.size(); }
EXPORT(wika_test_name) const char* wikaTestName(int i) { return last.tests[i].name.c_str(); }
EXPORT(wika_test_start) int wikaTestStart(int i) { return (int)wa::slotOf(testStart(last.tests[i])); }
EXPORT(wika_test_finish) void wikaTestFinish(int i, int errored, const char* err) { testFinish(last.tests[i], errored, err); }
EXPORT(wika_test_top_error) void wikaTestTopError(const char* err) { reportTopError(err); }
EXPORT(wika_tests_end) int wikaTestsEnd() { return testsEnd(); }
// -w (wika.js's run with watch): test blocks compile too, and after a reload the host runs those it may affect, each
// rolled back (retest in wika.js and main.cpp)
EXPORT(wika_watch_tests) void wikaWatchTests(int on) { watchTests = on; }
EXPORT(wika_retest_count) int wikaRetestCount() { return (int)last.rerun.size(); }
EXPORT(wika_retest_begin) void wikaRetestBegin() { retestBegin(); }
EXPORT(wika_retest_start) int wikaRetestStart(int k) { return (int)wa::slotOf(testStart(last.tests[last.rerun[k]])); }
EXPORT(wika_retest_finish) void wikaRetestFinish(int k, int errored, const char* err) { retestResult(last.tests[last.rerun[k]], errored, err); }
EXPORT(wika_retest_end) void wikaRetestEnd() { retestEnd(); }
// The last compile's interfaces: mode 0 reports them as text, 1 as JSON, 2 writes them (wika api); the number
EXPORT(wika_explain) int wikaExplain(const char* code) { int r = explain(*code ? code : nullptr); return fflush(stdout), fflush(stderr), r; }
EXPORT(wika_api) int wikaApi(int mode, const char* program) {
  return mode == 2 ? writeInterfaces(last, program) : reportInterfaces(checkInterfaces(last), mode == 1, program);
}
EXPORT(wika_poll) u32* wikaPoll() { return &vm->poll; }
// wika map: the declarations of the last compile; the number shown. wika_infer_effects first: the next compiles work out
// what each function does too (Compiled::effects).
EXPORT(wika_infer_effects) void wikaInferEffects(int on) { inferEffectsWanted = on, mapShowsEffects = on & 1; }  // 1: --effects; 2: --json (deep hashes)
EXPORT(wika_map) int wikaMap(int pub, int json, const char* query, const char* program, int budget) { return printMap(last, pub, json, query, program, budget); }
// A wika function JavaScript holds (pinned as id), called with args (a JSON array): its result as JSON text. An
// error in it propagates as a wika exception. Called directly while an extern call is in progress (a callback, as
// Array.map makes), else at a safepoint, through a promising wrapper.
static TLS std::string applied;  // (a thread's: wika functions run on several at once)
EXPORT(wika_sync) void wikaSync(int d) {  // the host calls wika code synchronously (1), and it returned (-1)
  syncDepth += d;
  if (!syncDepth && syncPoll) syncPoll = false, __atomic_fetch_or(&vm->poll, 1u, __ATOMIC_RELAXED);
}
EXPORT(wika_apply) const char* wikaApply(int id, const char* args) {
  V f = jsPinned(id);
  if (f == NIL) ERR("@js a wika function called from JavaScript after it was released");
  V a = fromJs(args);
  volatile V hold = a;  // (rest below allocates)
  (void)hold;
  std::vector<V>& v = as<List>(a)->v();
  Fn* fn = is(f, K::Clo) ? as<Clo>(f)->fn : as<Fn>(f);
  int want = fn->arity - is(f, K::Clo), named = want - fn->rest;
  V rest = NIL;
  if (fn->rest) {  // ...rest: the ones past the others
    List* r = make<List>();
    if ((int)v.size() > named) r->v().assign(v.begin() + named, v.end());
    rest = box(r);
  }
  if ((int)v.size() > named) v.resize(named);  // JavaScript passes extra arguments freely (index, array, ...)
  while ((int)v.size() < named) v.push_back(NIL);
  if (fn->rest) v.push_back(rest);
  if (want > 7) ERR("@js a function called from JavaScript takes at most 7 parameters");
  V args8[8] = {};
  int k = 0;
  if (is(f, K::Clo)) args8[k++] = f;
  for (V x : v) args8[k++] = x;
  volatile V keep = a;  // the arguments stay alive while it runs
  V r = vmEnter(fn->code, args8);
  (void)keep;
  return (applied = toJs(r)).c_str();
}
// A fixed-arity numeric entry point for synchronous hosts. A plain NaN is
// canonicalized before boxing so a host cannot supply Wika's tagged bits.
EXPORT(wika_apply_numbers) double wikaApplyNumbers(int id, int count, double a, double b, double c, double d, double e, double f, double g) {
  V pinned = jsPinned(id);
  if (!is(pinned, K::Fn)) ERR("@js a numeric call needs a named Wika function");
  Fn* fn = as<Fn>(pinned);
  if (count < 0 || count > 7 || fn->arity != count || fn->rest)
    ERR("@js a numeric call needs the function's exact number of parameters (at most seven, no rest parameter)");
  const double inputs[] = {a, b, c, d, e, f, g};
  V args[8] = {};
  for (int i = 0; i < count; ++i) args[i] = std::isnan(inputs[i]) ? 0x7ff8000000000000ull : box(inputs[i]);
  V result = vmEnter(fn->code, args);
  if (!isNum(result)) ERR("@js a numeric call needs a numeric result");
  return num(result);
}
EXPORT(wika_unpin) void wikaUnpin(int id) { jsUnpin(id); }
// Transactions, for the host: a hot reload's top level and reload() hook run inside one (see hostPoll in wika.js),
// and an error that reaches the host rolls back those opened since the call began.
EXPORT(wika_txn_depth) u32 wikaTxnDepth() { return vm->txn; }
// Code the host runs (top level, main, a REPL line, a reload) is unchecked and starts with no handlers, whatever the
// code it interrupts may do; leaving puts that code's effect state back (see effEnter).
EXPORT(wika_eff_enter) u32 wikaEffEnter() { return effEnter(); }
EXPORT(wika_eff_leave) void wikaEffLeave(u32 depth) { effLeave(depth); }
EXPORT(wika_txn_begin) void wikaTxnBegin() { txnBegin(); }
EXPORT(wika_txn_commit) void wikaTxnCommit() { txnCommit(); }
EXPORT(wika_txn_unwind) void wikaTxnUnwind(u32 depth) { txnUnwind(depth); }
EXPORT(wika_reload_failed) void wikaReloadFailed() { rollbackReload(last.newVars); }
#if !ONE_THREAD
// A reload with isolates running (hostPoll in wika.js), as main.cpp's hotReload: stop the others (1 if there were
// any), patch, copy the globals to them (sync), have each run the new top level and reload() in a transaction of its
// own (parts: "" or the first error), then all commit or all roll back (verdict).
EXPORT(wika_isolates_stop) int wikaIsolatesStop() { return isolatesStop(); }
EXPORT(wika_isolates_sync) void wikaIsolatesSync() { isolatesSync(); }
EXPORT(wika_isolates_parts) const char* wikaIsolatesParts(u32 chunk, u32 hook) {
  return (text = isolatesParts((void*)(uintptr_t)chunk, hook ? (void*)(uintptr_t)hook : nullptr)).c_str();
}
EXPORT(wika_isolates_verdict) void wikaIsolatesVerdict(int commit) { isolatesVerdict(commit); }
#endif
