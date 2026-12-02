// build/fut-run: the native fut without its compiler (compile.cpp, api.cpp, pkg.cpp, testcache.cpp) or its driver
// (main.cpp, lsp.cpp), which runs a patch (patch.cpp) made by build/fut from the same sources: an app's binary (fut
// bundle puts it in a .app, with the patch and the libraries its externs use).
//   fut-run [app.patch | dir]   (none: the patch beside it, <binary>.patch, or in its .app, Contents/Resources/app.patch;
//   dir: a chain of patches, fut --publish's, which it follows: it reloads as each comes)
#include "fut.h"
#include <sys/stat.h>

std::string stdRoot;
// What the runtime calls of the compiler's files, which a patch's run never reaches: tier 2 is off (patchLayout),
// and fut test (its traces) is the compiler's.
void tierUp(void*, u32) { fputs("fut-run: tier 2 needs the compiler\n", stderr), abort(); }
void tierUpSampled(void*) {}
std::string tierRecords() { return ""; }  // (no tier 2 here)
unsigned tierCalls() { return 0; }
void tierDeopt(void*, uint64_t, V, V) {}  // (no optimized code runs without the compiler)
CodeUnit* tierOSR(void*, int) { return nullptr; }
namespace gpu { struct Unit; }
CodeUnit* compileGpuProfile(const gpu::Unit&) { return nullptr; }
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

int fsWatchRun(const char* dir);  // fswatch.cpp
int main(int argc, char** argv) {
  if (argc == 3 && std::string_view(argv[1]) == "--watch-files") return fsWatchRun(argv[2]);  // (watchFiles' process)
  if (argc > 2 || (argc == 2 && argv[1][0] == '-')) return fputs("usage: fut-run [app.patch | dir]\n", stderr), 2;
  std::string file = argc == 2 ? argv[1] : "";
  if (std::string self = exePath(); file.empty() && !self.empty()) {
    std::string dir = self.substr(0, self.rfind('/') + 1);
    struct stat st;
    for (std::string f : {self + ".patch", dir + "../Resources/app.patch"})
      if (!stat(f.c_str(), &st)) { file = f; break; }
  }
  if (file.empty()) return fputs("fut-run: no patch (fut-run app.patch, or app.patch beside it: fut bundle makes one)\n", stderr), 2;
  return patchRun(file, argv);
}
