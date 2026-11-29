// The optimizing tier: compile.cpp's parser again, over gen_ir.h, in a namespace of its own (docs/optimizing-tier.md).
// tierUp tries it first when FUT_OPT is set; a function it can't compile yet goes to tier 2 as before.
#include "compile_state.h"
#if !__wasm__
#include <csetjmp>
#include "ir.h"
#include "lower_a64.h"
namespace opt {
#define FUT_OPT_TU 1
#include "compile.cpp"
#undef FUT_OPT_TU
}

// t optimized, as tier 2 would compile it (the same entry guard and loop assumptions). False: it stays for tier 2.
bool optTierUp(Tier& t, u32 numArgs) {
  static opt::Compiler* c;
  std::set<int> notNum;
  for (bool assume : {true, false})
    for (int again = 0;; again++) {
      struct { Tier* t; u32 m; bool assume, ok; std::set<int>* notNum; } job{&t, numArgs, assume, false, &notNum};
      std::string err;
      bool done = guardCompile([](void* v) {
        auto& j = *(decltype(job)*)v;
        delete c, c = new opt::Compiler, j.ok = c->tier2(*j.t, j.m, j.assume, *j.notNum);
      }, &job, &err);
      if (!done && c->violated >= 0 && again < 32) { notNum.insert(c->violated); continue; }
      if (!done) {
        if (verbose) fprintf(stderr, "[fut] opt: %s stays in tier 2 (%s)\n", t.name.c_str(), err.c_str());
        return false;
      }
      if (job.ok) {
        t.specStores = c->specStores;
        if (verbose) fprintf(stderr, "[fut] opt: %s\n", t.name.c_str());
        return true;
      }
      break;
    }
  return false;
}
#endif
