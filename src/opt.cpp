// The optimizing tier: compile.cpp's parser again, over gen_ir.h, in a namespace of its own (docs/optimizing-tier.md).
// tierUp tries it first (unless WIKA_OPT=0); a function it can't compile yet goes to tier 2 as before.
#include "compile_state.h"
#include <csetjmp>
#include "ir.h"
#if __wasm__
#include "lower_wasm.h"
#elif __x86_64__
#include "lower_x64.h"
#else
#include "lower_a64.h"
#endif
#include "gpu_lower.h"
namespace opt {
#define WIKA_OPT_TU 1
#include "compile.cpp"
#undef WIKA_OPT_TU
}

static bool hasFragmentBitcast(const gpu::Unit& unit) {
  return unit.fns.back().stage == GPU_FRAGMENT && std::any_of(unit.nodes.begin(), unit.nodes.end(), [](const gpu::Node& n) {
    return n.op == gpu::BUILTIN && n.a == gpu::B_FROM_BITS;
  });
}

bool gpuHasCpuLowering(const GpuInfo& info, const char** reason) {
  if (!info.unit) return false;
  if (info.unit->fns.back().stage == GPU_COMPUTE) {
    gpu::CpuLowering range{*info.unit};
    if (range.buildDispatch()) return true;
    gpu::CpuLowering serial{*info.unit};
    if (serial.buildDispatch(gpu::CpuDispatchMode::Serial)) return true;
    gpu::CpuLowering ordered{*info.unit};
    if (ordered.buildDispatch(gpu::CpuDispatchMode::Ordered)) return true;
    *reason = serial.fallback ? serial.fallback : range.fallback;
    return false;
  }
  if (hasFragmentBitcast(*info.unit)) {
    gpu::CpuLowering raw{*info.unit};
    if (raw.build(false, true)) return true;
  }
  gpu::CpuLowering direct{*info.unit};
  if (direct.build()) return true;
  *reason = direct.fallback;
  if (info.unit->fns.back().stage == GPU_FRAGMENT) {
    gpu::CpuLowering raw{*info.unit};
    if (raw.build(true, true)) return true;
  }
  gpu::CpuLowering effects{*info.unit};
  if (effects.build(true)) return true;
  if (effects.fallback) *reason = effects.fallback;
  return false;
}

static CodeUnit* installGpuBody(ir::Func& f, const gpu::Unit& u, const std::string& name) {
  Code code =
#if __wasm__
      lowerWasm(f);
#elif __x86_64__
      lowerX64(f);
#else
      lowerA64(f);
#endif
  code.name = name;
  code.file = u.fns.back().file;
  CodeUnit* body = jitInstall(code);
  if (verbose) fprintf(stderr, "[wika] gpu CPU: compiled %s\n", name.c_str());
  return body;
}

static CodeUnit* compileGpuProfile(const gpu::Unit& u) {
  struct Job { const gpu::Unit& unit; CodeUnit* entry = nullptr; } job{u};
  std::string error;
  bool built = guardCompile([](void* data) {
    auto& job = *static_cast<Job*>(data);
    gpu::CpuLowering profile{job.unit};
    if (profile.buildDispatch(gpu::CpuDispatchMode::Ordered, false, true))
      job.entry = installGpuBody(profile.ir, job.unit, job.unit.fns.back().name + " (profiled dispatch)");
  }, &job, &error);
  return built ? job.entry : nullptr;
}

void compileGpuCpu(GpuInfo& info) {
  if (!info.unit || optSwitch("WIKA_GPU_TREE") || !jitRoom()) return;
  auto install = [&](ir::Func& f, const std::string& name) {
    return installGpuBody(f, *info.unit, name);
  };
  const gpu::Fn& root = info.unit->fns.back();
  if (hasFragmentBitcast(*info.unit)) {
    gpu::CpuLowering raw{*info.unit};
    if (raw.build(false, true)) {
      info.cpu.call = install(raw.ir, info.name);
      info.cpu.rawArguments = info.cpu.rawResult = true;
    }
  }
  if (!info.cpu.call) {
    gpu::CpuLowering builder{*info.unit};
    if (builder.build()) info.cpu.call = install(builder.ir, info.name);
  }
  if (!info.cpu.call) {
    if (root.stage == GPU_FRAGMENT) {
      gpu::CpuLowering raw{*info.unit};
      if (raw.build(true, true)) {
        info.cpu.call = install(raw.ir, info.name);
        info.cpu.rawArguments = info.cpu.effects = info.cpu.rawResult = true;
      }
    }
    if (!info.cpu.call) {
      gpu::CpuLowering effects{*info.unit};
      if (effects.build(true)) {
        info.cpu.call = install(effects.ir, info.name);
        info.cpu.effects = true;
      }
    }
  }
  if (root.stage == GPU_COMPUTE) {
    gpu::CpuLowering dispatch{*info.unit};
    if (dispatch.buildDispatch()) info.cpu.range = install(dispatch.ir, info.name + " (dispatch)");
    gpu::CpuLowering serial{*info.unit};
    if (serial.buildDispatch(gpu::CpuDispatchMode::Serial)) info.cpu.serial = install(serial.ir, info.name + " (serial dispatch)");
    if (jitRoom()) {
      gpu::CpuLowering ordered{*info.unit};
      if (ordered.buildDispatch(gpu::CpuDispatchMode::Ordered, info.cpu.range != nullptr))
        info.cpu.ordered = install(ordered.ir, info.name + " (ordered dispatch)");
    }
    if (jitRoom()) info.cpu.profiled = compileGpuProfile(*info.unit);
  } else if (root.stage == GPU_FRAGMENT && info.cpu.call && !info.cpu.effects && !info.cpu.rawResult && jitRoom()) {
    bool floatResult = false;
    gpu::cpuLeaves(*info.unit, root.result, [&](int type) { floatResult |= type == gpu::F32; return true; });
    if (floatResult) {
      gpu::CpuLowering raw{*info.unit};
      if (raw.build(false, true)) info.cpu.rawCall = install(raw.ir, info.name + " (raw CPU draw)");
    }
  } else if (root.stage == GPU_PLAIN && !info.cpu.effects && gpu::cpuMapSignature(root) &&
             std::none_of(root.types.begin(), root.types.end(), gpu::isGroup)) {
    if (info.cpu.call && gpu::cpuHasLoops(*info.unit) && jitRoom()) {
      gpu::CpuLowering map{*info.unit};
      map.pollLoops = false;
      if (map.build()) info.cpu.map = install(map.ir, info.name + " (CPU map)");
    }
    if (jitRoom()) {
      gpu::CpuLowering map{*info.unit};
      if (map.buildRawMap()) info.cpu.rawCall = install(map.ir, info.name + " (raw CPU map)");
    }
  }
}

// t optimized, as tier 2 would compile it (the same entry guard and loop assumptions). False: it stays for tier 2.
bool optTierUp(Tier& t, u32 numArgs) {
  static opt::Compiler* c;
  std::set<int> notNum;
  std::set<std::string> noInline;  // callees whose inlining failed: called instead
  for (bool assume : {true, false})
    for (int again = 0;; again++) {
      struct { Tier* t; u32 m; bool assume, ok; std::set<int>* notNum; std::set<std::string>* noInline; } job{&t, numArgs, assume, false, &notNum, &noInline};
      std::string err;
      bool done = guardCompile([](void* v) {
        auto& j = *(decltype(job)*)v;
        delete c, c = new opt::Compiler, c->noInline = j.noInline, j.ok = c->tier2(*j.t, j.m, j.assume, *j.notNum);
      }, &job, &err);
      if (!done && c->violated >= 0 && again < 32) { notNum.insert(c->violated); continue; }
      if (!done && !c->inls.empty() && again < 32) { noInline.insert(c->inls.front().name); continue; }
      if (!done) {
        tierStays(t, err);
        return false;
      }
      if (job.ok) {
        t.specStores = c->specStores, t.inlined = c->inlinedNames, t.spec = numArgs, t.optInl = c->inlSites;
        if (verbose) {
          std::string inl;
          for (auto& n : t.inlined) inl += (inl.empty() ? " (inlined " : ", ") + n;
          fprintf(stderr, "[wika] opt: %s%s\n", t.name.c_str(), (inl + (inl.empty() ? "" : ")")).c_str());
        }
        return true;
      }
      break;
    }
  return false;
}

// t compiled again to be entered at loop `loop` from a tier-1 frame running it (Loop::ord): its way in, or nullptr.
// No entry guard (the frame's values are whatever they are): each loop's speculation checks what it assumes.
// The same compile takes frames into t's other outermost loops too (one compile, not one each, for a function with
// several hot loops): those not around `loop` and without a way in yet. Its ways in go in t.osr, the code in
// t.osrCode. (WIKA_OPT_OSR1: one loop's each.)
static bool inside(const Tier& t, int a, int b) {  // loop a is b or inside it
  for (int depth = 0; a >= 0 && depth < 1000; a = a < (int)t.loopOuter.size() ? t.loopOuter[a] : -1, depth++)
    if (a == b) return true;
  return false;
}
CodeUnit* optOSR(Tier& t, int loop) {
  static opt::Compiler* c;
  if (loop < 0 || loop >= (int)t.loopSigs.size()) return nullptr;
  std::set<int> more;
  static const bool one = optSwitch("WIKA_OPT_OSR1") != nullptr;
  if (!one)
    for (int m = 0; m < (int)t.loopSigs.size() && m < (int)t.loopOuter.size(); m++)
      if (m != loop && t.loopOuter[m] < 0 && !inside(t, loop, m) &&
          std::none_of(t.osr.begin(), t.osr.end(), [&](auto& o) { return o.first == m; }))
        more.insert(m);
  std::set<int> notNum;
  std::set<std::string> noInline;
  for (bool assume : {true, false})
    for (int again = 0;; again++) {
      struct { Tier* t; int loop; bool assume, ok; std::set<int>* notNum; std::set<std::string>* noInline; std::set<int>* more; } job{&t, loop, assume, false, &notNum, &noInline, &more};
      std::string err;
      bool done = guardCompile([](void* v) {
        auto& j = *(decltype(job)*)v;
        delete c, c = new opt::Compiler, c->noInline = j.noInline;
        c->osrLoop = j.loop, c->osrMore = *j.more, c->osrSigs = j.t->loopSigs, c->osrPairs = j.t->pairs, c->osrFpairs = j.t->fpairs;
        j.ok = c->tier2(*j.t, 0, j.assume, *j.notNum);
      }, &job, &err);
      if (!done && c->violated >= 0 && again < 32) { notNum.insert(c->violated); continue; }
      if (!done && !c->inls.empty() && again < 32) { noInline.insert(c->inls.front().name); continue; }
      if (!done && !more.empty()) { more.clear(), again = -1; continue; }  // (one of the others stopped it: this loop's alone)
      if (!done) {
        if (verbose) fprintf(stderr, "[wika] opt: no OSR into %s (%s)\n", t.name.c_str(), err.c_str());
        return nullptr;
      }
      if (job.ok) {
        for (auto& n : c->inlinedNames) if (std::find(t.inlined.begin(), t.inlined.end(), n) == t.inlined.end()) t.inlined.push_back(n);
        t.osrCode.push_back(c->osrCode);
        CodeUnit* mine = nullptr;
        for (auto [l, at] : c->osrAt) {
          if (std::any_of(t.osr.begin(), t.osr.end(), [&](auto& o) { return o.first == l; })) continue;
          t.osr.push_back({l, c->osrCode + at});
          if (l == loop) mine = c->osrCode + at;
          if (verbose) fprintf(stderr, "[wika] opt: OSR into %s, loop %d%s\n", t.name.c_str(), l, l == loop ? "" : " (with another's)");
        }
        return mine;
      }
      break;
    }
  return nullptr;
}
