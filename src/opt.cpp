// The optimizing tier: compile.cpp's parser again, over gen_ir.h, in a namespace of its own (docs/optimizing-tier.md).
// tierUp tries it first (unless FUT_OPT=0); a function it can't compile yet goes to tier 2 as before.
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
  if (stepsOn) return false;  // (counting steps: not here yet)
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

// t compiled again to be entered at loop `loop` from a tier-1 frame running it (Loop::ord): its stub, or nullptr.
// No entry guard (the frame's values are whatever they are): each loop's speculation checks what it assumes.
u32* optOSR(Tier& t, int loop) {
  static opt::Compiler* c;
  if (stepsOn || loop < 0 || loop >= (int)t.loopSigs.size()) return nullptr;
  std::set<int> notNum;
  for (bool assume : {true, false})
    for (int again = 0;; again++) {
      struct { Tier* t; int loop; bool assume, ok; std::set<int>* notNum; } job{&t, loop, assume, false, &notNum};
      std::string err;
      bool done = guardCompile([](void* v) {
        auto& j = *(decltype(job)*)v;
        delete c, c = new opt::Compiler;
        c->osrLoop = j.loop, c->osrSig = j.t->loopSigs[j.loop], c->osrPairs = j.t->pairs, c->osrFpairs = j.t->fpairs;
        j.ok = c->tier2(*j.t, 0, j.assume, *j.notNum);
      }, &job, &err);
      if (!done && c->violated >= 0 && again < 32) { notNum.insert(c->violated); continue; }
      if (!done) {
        if (verbose) fprintf(stderr, "[fut] opt: no OSR into %s (%s)\n", t.name.c_str(), err.c_str());
        return nullptr;
      }
      if (job.ok) {
        if (verbose) fprintf(stderr, "[fut] opt: OSR into %s, loop %d\n", t.name.c_str(), loop);
        return c->osrCode;
      }
      break;
    }
  return nullptr;
}
#endif
