// fut-run.wasm: fut.wasm without its compiler (compile.cpp, api.cpp, pkg.cpp, testcache.cpp), for a client that
// only applies patches a server made (tools/wasm-reloc): a Cloudflare Worker, a page. What the runtime calls of
// those files, where a compile would have happened: each says there is no compiler, or does nothing.
#include "fut.h"

std::string stdRoot;
std::vector<std::string> modulesPending;
static const char* NONE = "this fut.wasm runs patches and has no compiler (build/fut-run.wasm): compile with build/fut.wasm";
Compiled compile(const std::string&, bool, bool, const std::string*, bool) { fprintf(stderr, "fut: %s\n", NONE); return {}; }
void tierUp(void*, u32) {}  // (no tier 2: a patched client runs with it off)
std::string sourcesHash() { return ""; }
void rollbackReload(const std::vector<int>&) { txnAbort(), fprintf(stderr, "[fut] reload rolled back its data; %s\n", NONE); }
bool revertReload(const std::vector<int>&, std::string* err) { return *err = NONE, false; }
std::vector<ApiIssue> checkInterfaces(const Compiled&) { return {}; }
int reportInterfaces(const std::vector<ApiIssue>&, bool, const std::string&) { return 0; }
int writeInterfaces(const Compiled&, const std::string&) { return fprintf(stderr, "fut: %s\n", NONE), 1; }
int printMap(const Compiled&, bool, bool, const std::string&, const std::string&, long) { return fprintf(stderr, "fut: %s\n", NONE), 1; }
// fut test --changed's traces (testcache.cpp): none, so every test runs
void traceLookup(int64_t, int) {}
void traceImpure() {}
void traceCalled(int) {}
void traceBegin(const TestRun&) {}
bool traceCached(const TestCase&) { return false; }
void traceStart(const TestCase&) {}
std::string traceReport(const TestCase&) { return ""; }
void traceResult(char, const std::string&) {}
void traceEnd() {}
