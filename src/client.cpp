// wika-run.wasm: wika.wasm without its compiler (compile.cpp, api.cpp, pkg.cpp, testcache.cpp) or its interpreter
// (interp.cpp), for a client that only applies patches a server made (tools/wasm-reloc) and runs their modules: a
// Cloudflare Worker, a page. What the runtime calls of those files, where a compile would have happened: each says
// there is no compiler, or does nothing. (The interpreting Worker, which compiles what it is sent, runs wika.wasm.)
#include "wika.h"

std::string stdRoot;
std::vector<std::string> modulesPending;
static const char* NONE = "this wika.wasm runs patches and has no compiler (build/wika-run.wasm): compile with build/wika.wasm";
Compiled compile(const std::string&, bool, bool, const std::string*, bool) { fprintf(stderr, "wika: %s\n", NONE); return {}; }
void tierUp(void* t, u32 m) { tierElsewhere(t, m); }  // (its server compiles it: wika.js opts.hot)
u32 tierUpFor(void*, u32) { return 0; }
std::string tierRecords() { return ""; }  // (no tier 2 here)
unsigned tierCalls() { return 0; }
CodeUnit* tierOSR(void*, int) { return nullptr; }  // (its server's tiers)
std::string sourcesHash() { return ""; }
void rollbackReload(const std::vector<int>&) { txnAbort(), fprintf(stderr, "[wika] reload rolled back its data; %s\n", NONE); }
bool revertReload(const std::vector<int>&, std::string* err) { return *err = NONE, false; }
std::vector<ApiIssue> checkInterfaces(const Compiled&) { return {}; }
int reportInterfaces(const std::vector<ApiIssue>&, bool, const std::string&) { return 0; }
int writeInterfaces(const Compiled&, const std::string&) { return fprintf(stderr, "wika: %s\n", NONE), 1; }
int printMap(const Compiled&, bool, bool, const std::string&, const std::string&, long) { return fprintf(stderr, "wika: %s\n", NONE), 1; }
bool mapShowsEffects;
// wika test --changed's traces (testcache.cpp): none, so every test runs
void traceLookup(int64_t, int) {}
void traceImpure() {}
void traceCalled(int) {}
void traceBegin(const TestRun&) {}
bool traceCached(const TestCase&) { return false; }
void traceStart(const TestCase&) {}
std::string traceReport(const TestCase&) { return ""; }
void traceResult(char, const std::string&) {}
void traceEnd() {}
void traceShared(const std::string&) {}
int traceSharedHits() { return 0; }
// the interpreter (interp.cpp): never on (wika_init's flag 4 says it's missing)
bool interpMode;
void* interpTop;
u32 tryCallSlot;
void interpInit() { fprintf(stderr, "wika: this wika.wasm (wika-run.wasm) doesn't interpret: interpret with build/wika.wasm\n"), abort(); }
void interpSetTryCall(u32 slot) { tryCallSlot = slot; }
void interpAdd(const std::vector<u32>&, std::vector<std::vector<uint8_t>>&, std::vector<int32_t>&) { interpInit(); }
void interpRetire(u32) {}
size_t interpRoom(const std::vector<u32>&) { return SIZE_MAX; }
std::string interpTrace_(const char* (*)(int, int)) { return ""; }
