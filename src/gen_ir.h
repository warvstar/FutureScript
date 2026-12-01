// The optimizing tier's code generator (opt.cpp compiles compile.cpp's parser over it): the calls gen_a64.h gets,
// building SSA (ir.h) over the locations tier 1 would use, so the same parse gives the same machine state at each
// call. finish() lowers the function to arm64 (lower_a64.h). What it doesn't handle yet fails the compile, and the
// function stays in tier 2 (see docs/optimizing-tier.md, phase 1).
#pragma once
#include "compile.h"
#include "ir.h"

struct Gen : CState {
  using Cond = Jumps;  // the edges (ir::Func::branch) taken when a condition is false
  ir::Func fn;
  bool building = false;
  [[noreturn]] void no(const char* what) { compileFail(std::string("opt: ") + what, false); }

  // ---- inlining (compile.cpp inlineCall): a callee's body compiled into this code, with its locations its own (x0..x2
  // too) and its arguments the caller's values. Pass 2 inlines it too, where pass 1 did (inlinedAt), generically: so
  // inlined code has resume points (ticks) of its own, and speculates from its own tier-1 feedback throughout, a guard
  // that fails resuming pass 2 inside the callee, after what it has done. Pass 2 runs that copy only if no poll has
  // run code since the compile (a reload may have changed the callee) and, for a method, the receiver's class is the
  // one inlined; otherwise it makes the call. A reload may change the callee, so before inlined code pass 1 checks
  // the poll epoch, and a change resumes pass 2 before the call (which makes it). Only a new call needs the check:
  // one under way goes on in the code it began in, as a call does (Passes::quietEpochs keeps the checks some code may
  // have run before). ----
  struct Inl { std::string name; std::vector<int> args, rets; int tag, off; bool speculate; size_t fieldN, indexN, callN, arithN, ctorN; int result = 0; };
  std::map<int, std::pair<void*, uint64_t>> inlinedAt;  // pass 1's inlined calls, by the tick before them: the Tier, and
                                                       // for a method, the receiver's header
  using Ways = std::vector<std::pair<void*, std::vector<uint64_t>>>;  // a polymorphic call's: each Tier, its headers
  std::map<int, Ways> inlinedWays;       // pass 1's inlined polymorphic calls, by the tick before them
  struct CtorAt { void* init; u32 id; uint64_t hdr; Class* cls; };  // init's Tier (none: no init), the class: its id, header
  std::map<int, CtorAt> ctorAt;          // pass 1's inlined constructions, by the tick before them (inlineConstruct)
  bool noTick = false;                   // (pass 2's call where it inlined: no ticks, as pass 1 had none)
  std::vector<Inl> inls;                 // the inlined calls being compiled, outermost first
  std::vector<InlineSite> inlSites;      // every one this pass, for stack traces (Code::inl)
  std::vector<std::string> inlinedNames; // the functions inlined (a reload of one retires this code)
  int line() const { return (pinLine ? pinLine : prev.line) | (inls.empty() ? 0 : inls.back().tag); }
  bool canInline(const std::string&) const {
    static const bool off = ::optSwitch("FUT_OPT_NOINLINE");
    if (off || pass != 1 || generic || !(inls.empty() ? speculate : inls.front().speculate) || inls.size() >= 2) return false;
    return true;  // (a recursive function too: inlined in itself twice deep, it makes a quarter of the calls)
  }
  std::vector<int> inlineArgs(int base, int n) {  // as callDirect passes them: slots base.., the last in x0
    std::vector<int> a;
    for (int i = 0; i < n - 1; i++) a.push_back(fn.read(1000 + base + i));
    if (n) a.push_back(rd(0));
    return a;
  }
  void inlineBegin(const std::string& nm, const std::string& file, std::vector<int> args) {
    inlSites.push_back({nm, file, line()});
    inls.push_back({nm, std::move(args), {}, int(inlSites.size()) << INL_SHIFT, fn.varOff, speculate, fieldN, indexN, callN, arithN, ctorN});
    fn.varOff = int(inls.size()) * ir::Func::INL_VARS, fieldN = indexN = callN = arithN = ctorN = 0;
    if (std::find(inlinedNames.begin(), inlinedNames.end(), nm) == inlinedNames.end()) inlinedNames.push_back(nm);
  }
  void inlineEnd() {  // (finish() joined its returns, the result in x0)
    Inl i = std::move(inls.back());
    inls.pop_back();
    fn.varOff = i.off, speculate = i.speculate, fieldN = i.fieldN, indexN = i.indexN, callN = i.callN, arithN = i.arithN, ctorN = i.ctorN;
    wr(0, i.result);
  }
  void afterCall() { tick(); }  // a resume point
  void beforeInline() {  // pass 1 inlines code only if no poll ran code since the compile (a reload: see above)
    if (pass == 1 && speculate) pollFails[seq - 1].push_back(fn.branch({.sub = ir::C_EPOCH, .k = pollEpoch}));
  }

  // ---- locations: x registers, d-register homes, frame slots ----
  static bool isF(int h) { return h <= -100; }
  static u32 dOf(int h) { return u32(-h - 100); }
  static u32 regOf(int h) { return u32(18 - h); }
  static int hv(int h) { return isF(h) ? 200 + (int)dOf(h) : h >= 0 ? 1000 + h : (int)regOf(h); }  // its variable
  int rd(u32 r) { fn.line = line(); return fn.read((int)r); }
  void wr(u32 r, int v) { fn.write((int)r, v); }
  int add(ir::Ins i) {
    fn.line = line();
    return fn.add(std::move(i));
  }
  int lit1() { int v = hasLit ? (fn.line = line(), fn.konst(box(lit))) : rd(1); hasLit = false; return v; }

  // ---- speculation: two passes over the same source ----
  // Pass 1 takes operands of arithmetic and comparisons to be numbers, behind guards. Pass 2 (if pass 1 placed any)
  // parses the function again into the same IR, generically and cold: a guard that fails jumps into it at the same
  // generator call (the same tick), and SSA construction carries every location's value across that edge.
  int pass = 1, seq = 0;
  bool generic = false;  // pass 2 has begun
  std::map<int, std::vector<int>> targets;  // tick -> the guards' failing edges that resume there
  bool speculate = !::optSwitch("FUT_OPT_NOSPEC");
  void tick() {
    if (noTick) return;
    int k = seq++;
    if (pass == 2)
      if (auto it = targets.find(k); it != targets.end()) {
#if !__wasm__
        if (osrTier && deoptOn) {  // the failures' way in counts them first (tierDeopt), pass 2's own goes straight on
          std::vector<int> in;
          if (fn.blocks[fn.cur].live && !fn.blocks[fn.cur].ended) in.push_back(fn.jumpFwd());
          fn.label(it->second);
          int nil = fn.konst(NIL);
          add({.op = ir::HELPER, .sub = H_DEOPT, .args = {add({.op = ir::CONST, .k = (int64_t)(uintptr_t)osrTier}), add({.op = ir::CONST, .k = k | (int64_t)(line() & 0xffffff) << 40}), nil, nil}});
          in.push_back(fn.jumpFwd()), fn.label(in);
          return;
        }
#endif
        fn.label(it->second);
      }
    if (pass == 1 && osrTier) {  // a tick whose checks failed often in code compiled before: nothing speculated
      if (unspec) speculate = true, unspec = false;
      if (((Tier*)osrTier)->noSpec.count(k) && speculate) speculate = false, unspec = true;
    }
  }
  // Deopt feedback: a check that keeps failing (tierDeopt counts them by tick) has its code retired and compiled again
  // with nothing speculated at that tick (Tier::noSpec)
  bool deoptOn = !::optSwitch("FUT_OPT_NODEOPT");
  bool unspec = false;  // speculate is off for this tick alone
  bool numVal(int v) {
    v = fn.R(v);
    ir::Ins& i = fn.ins[v];
    return i.ty == ir::NUM && (i.op == ir::CONST || i.op == ir::FBIN || i.op == ir::FNEG || i.op == ir::FSQRT || i.op == ir::NUMOF ||
                               i.op == ir::F32R || i.op == ir::VECLANE);
  }
  int guardNum(int v, int which = -1) {  // v, checked to be a number (pass 1); a failure resumes pass 2 at this tick
    if (numVal(v)) return v;
    fn.line = line();
    guard({.sub = ir::C_ISNUM, .flags = 4, .a = v}, which);
    return add({.op = ir::NUMOF, .ty = ir::NUM, .a = v});
  }
  // A check whose failure resumes pass 2 at this tick. which >= 0: it checks operand `which` (0 or 1) of an operation
  // there, and its failure first notes what that operand was (tierDeopt: Tier::shapes), the deopt counted at this
  // tick even where Passes::mergeChecks has it resume at an earlier one.
  void guard(ir::Ins b, int which = -1) {
    int fail = fn.branch(b);
#if !__wasm__
    if (which >= 0 && osrTier && deoptOn) {
      int at = fn.cur, n = fn.newBlock(true, true);
      fn.blocks[n].cold = fn.blocks[n].generic = true, fn.link(fail, n), fn.cur = n;
      int64_t code = (seq - 1) | (int64_t)(which + 1) << 32 | (int64_t)(line() & 0xffffff) << 40;
      add({.op = ir::HELPER, .sub = H_DEOPT, .args = {add({.op = ir::CONST, .k = (int64_t)(uintptr_t)osrTier}), add({.op = ir::CONST, .k = code}), fn.R(b.a), fn.konst(NIL)}});
      fail = fn.jumpFwd(), fn.cur = at;
    }
#endif
    targets[seq - 1].push_back(fail);
  }
  int provenNum(int v) {  // v, which the parser proved a number (no check: tier 1 relies on it too), as one
    if (numVal(v)) return v;
    fn.line = line();
    return add({.op = ir::NUMOF, .ty = ir::NUM, .flags = 1, .a = v});
  }
  bool specOk(int op) { return pass == 1 && speculate && (op <= O_DIV || (op >= O_LT && op <= O_GE)); }
  bool again() {  // after pass 1: a second pass wanted
    return pass == 2 && building;
  }

  void beginFun() {
    if (F->inl) return void(rets.swap(inls.back().rets));  // (its returns join at its end: finish())
    if (pass == 2 && !generic) {  // the generic copy: from a block nothing reaches but its guards
      generic = true, rets.clear(), window = -1, seq = 0, fieldN = 0, indexN = 0, callN = 0, arithN = 0, ctorN = 0, tryN = 0, tryOrd.clear(), tryLimits.clear(), fn.tryLimit = 0;
      fn.coldBlocks = true, fn.cur = fn.newBlock(true, false);
      return;
    }
    if (building) no("a nested function");
    fn = ir::Func(), building = true, rets.clear(), window = -1, seq = 0, targets.clear(), listSeen.clear(), fieldN = 0, specStores = false, indexN = 0, callN = 0, arithN = 0, ctorN = 0, pollFails.clear(), entryFails.clear();
    inls.clear(), inlSites.clear(), inlinedNames.clear(), inlinedAt.clear(), inlinedWays.clear(), ctorAt.clear(), newInstClass.clear();
    tryN = 0, tryOrd.clear(), tryLimits.clear(), loopDepth.clear(), reentryJ.clear(), reentryAt.clear(), loopNest = 0;
    if (unspec) speculate = true, unspec = false;
    if (osrLoop >= 0)  // OSR: the entry waits for the loops (loopBegin); the code before the first runs in tier 1, not here
      fn.osrBlock = 0, fn.osrPairs = osrPairs, fn.osrFpairs = osrFpairs, osrWhich = fn.readIn(ir::Func::OSR_WHICH, 0), osrDispatch = 0,
      fn.cur = fn.newBlock(true, false), osrIn = false;
    else if (stepsOn) fuel();  // the entry's step (OSR: tier 1 took it)
  }
  // ---- on-stack replacement: a compile entered at a loop's top from a running tier-1 frame (opt.cpp optOSR) ----
  // The loop asked for, and others (osrMore) where a frame may be later: one compile, whose entry block dispatches on
  // which loop the frame is in (OSRLOAD -1) to that loop's way in. None of them is inside another (a way into a loop
  // inside one that has its own would enter that one's body from outside it: control flow with no single loop head).
  int osrLoop = -1, osrPairs = 0, osrFpairs = 0;  // the loop (Loop::ord); tier 1's callee-saved pairs
  std::set<int> osrMore;
  std::vector<uint64_t> osrSigs;                  // where tier 1 keeps its locals at each loop's top (Fun::loopSigs)
  bool osrIn = false;
  int osrWhich = 0, osrDispatch = 0;              // which loop; the block that dispatches on it next
  void* osrTier = nullptr;            // the tier compiled (wasm: REENTER's)
  std::map<int, int> loopDepth;       // each loop's (Loop::ord) frame depth at its top (wasm: REENTER's)
  u32* osrCode = nullptr;  // the code (tier2()), and each loop's way into it (Code::osrAt)
  std::vector<std::pair<int, int>> osrAt;
  void imm(u32 r, V v) { fn.line = line(), wr(r, fn.konst(v)); }
  void mv(u32 d, u32 s) { wr(d, rd(s)); }
  void addImm(u32 r, u32 k) { wr(r, add({.op = ir::ADDI, .a = rd(r), .k = k})); }
  void ld(u32 r, int s) { wr(r, fn.read(1000 + s)); }
  void st(u32 r, int s) { fn.write(1000 + s, rd(r)); }
  struct Saved { int s; };
  Saved saveLeft(int s) { return st(0, s), Saved{s}; }
  void loadLeft(Saved v) { ld(0, v.s); }
  int window = -1;  // addsp(0, s) before a helper that reads slots s.. (collect)
  void addsp(u32 r, int s) {
    if (r) no("a slot's address");
    window = s;
  }
#if __wasm__
  // Homes as tier 1's (gen_wasm.h): each a frame slot, marked if it caches a number (Fun::wnum), so a loop's
  // locals are where tier 1 keeps them and OSR can take its frame (Fun::loopSigs)
  int mark(int h, bool num) {
    if ((int)F->wnum.size() <= h) F->wnum.resize(h + 1);
    return F->wnum[h] = num, h;
  }
  int home() { return mark(slot(), false); }
  int fhome() { return mark(slot(), true); }
  int numHome() { return fhome(); }
  bool isFReg(int h) { return h >= 0 && h < (int)F->wnum.size() && F->wnum[h]; }
#else
  int home() {
    if (F->nreg < 7 && !F->noRegs) return F->maxreg = std::max(F->maxreg, ++F->nreg), -F->nreg;
    return slot();
  }
  int fhome() {
    if (F->nfreg == 8 || F->noRegs) return home();
    F->maxfreg = std::max(F->maxfreg, F->nfreg + 1);
    return -(108 + F->nfreg++);
  }
  int numHome() { return home(); }
  bool isFReg(int h) { return isF(h); }
#endif
  void ldl(u32 r, int h) { wr(r, fn.read(hv(h))); }
  void unload(u32, int) {}
  void stl(u32 r, int h) { unprove(h), fn.write(hv(h), rd(r)); }
  void stn(u32 r, int h) { stl(r, h); }
  void param(int i, int h) {
    if (!F->inl) F->npar = std::max(F->npar, i + 1);  // (wasm: the argument window's slots, as gen_wasm.h's)
    fn.write(hv(h), F->inl ? inls.back().args.at(i) : fn.param(i));
  }
  void gmem(u32 r, int g, bool store = false) {
    if (store) add({.op = ir::GSTORE, .a = rd(r), .k = g});
    else wr(r, add({.op = ir::GLOAD, .k = g}));
  }
  void helper(int h) {
    if (window >= 0) {  // collect(base, n, h): x0 = &slot[base], x1 = n
      int n = fn.R(rd(1));
      if (h != H_LIST && h != H_MAP && h != H_PRINTARGS) no("a helper over slots");
      if (fn.ins[n].op != ir::CONST || fn.ins[n].k > 64) no("a long list");
      ir::Ins c{.op = ir::COLLECT, .sub = (uint8_t)h, .k = fn.ins[n].k};  // (a map's n: pairs)
      for (int i = 0; i < (int)fn.ins[n].k * (h == H_MAP ? 2 : 1); i++) c.args.push_back(fn.read(1000 + window + i));
      window = -1;
      return wr(0, add(std::move(c)));
    }
    if (h != H_THROW && h != H_NUMCHK && h != H_ITER && h != H_YIELD) no("a helper");  // (H_YIELD: x0 is sent, x0 comes back)
    if (h == H_ITER) {
      fn.line = line();
      tick();  // (both passes: where a check of the list resumes, pass 2 then asking the helper)
      if (pass == 1 && speculate) return iterList();
    }
    ir::Ins c{.op = ir::HELPER, .sub = (uint8_t)h, .args = {rd(0)}};
    if (h == H_ITER) c.args.push_back(rd(1));  // (the others read x0 alone)
    wr(0, add(std::move(c)));
  }
  // for x in c's next element (c, and the index as a raw integer): a list's inline, the end past its
  // length; anything else's from the helper. A branch, not a check: iterating a map or a string stays here.
  // One checked to be a list before (an index, a push) is checked here too, failing to pass 2: the check goes out of
  // the loop, which then calls nothing.
  static constexpr int ITERV = 989;
  std::set<int> listSeen;  // values pass 1 checked to be lists
  std::vector<int> iterPast;  // iterList's ways past the end, which the loop's exit takes
  void iterList() {
    int c = rd(0), i = rd(1);
    std::vector<int> done;
    bool seen = listSeen.count(fn.R(c));
    int other = -1;
    if (seen) targets[seq - 1].push_back(fn.branch({.sub = ir::C_KIND, .a = c, .k = (int64_t)K::List}));
    else other = fn.branch({.sub = ir::C_KIND, .a = c, .k = (int64_t)K::List});
    int bits = add({.op = ir::LISTBASE, .sub = 1, .a = c});
    int values = fn.branch({.sub = ir::C_NONZERO, .a = bits});
    for (int bytes : {1, 0}) {
      if (!bytes) fn.label(std::array<int, 1>{values});
      int n = add({.op = ir::LISTLEN, .ty = ir::ANY, .sub = uint8_t((1 + bytes) | 4), .a = c});
      int past = fn.branch({.sub = ir::C_INBOUNDS, .flags = 1, .a = i, .b = n});
      int base = add({.op = ir::LISTBASE, .sub = (uint8_t)bytes, .a = c});
      fn.write(ITERV, add({.op = ir::ELEM, .sub = (uint8_t)bytes, .flags = 1, .a = base, .b = i}));
      done.push_back(fn.jumpFwd());
      fn.label(std::array<int, 1>{past});
      iterPast.push_back(fn.jumpFwd());  // (out of the loop: exitIfEnd)
    }
    if (!seen) {
      fn.label(std::array<int, 1>{other});
      fn.write(ITERV, add({.op = ir::HELPER, .sub = (uint8_t)H_ITER, .args = {c, i}}));
    }
    fn.label(done);
    wr(0, fn.read(ITERV));
  }
  // Pass 1's safepoint is a check too: one that ran code (a reload: anything may have changed) resumes pass 2 here,
  // if there is a pass 2 (finish); else it is just the safepoint.
  std::map<int, std::vector<int>> pollFails;
  void poll() {
    fn.line = line();
    tick();
    if (pass == 1 && speculate) return void(pollFails[seq - 1].push_back(fn.branch({.sub = ir::C_POLL, .k = pollEpoch})));
    add({.op = ir::POLL});
  }
  void fuel() { add({.op = ir::FUEL}); }  // (only loopBack and the entry: tier 1 counts in its prologue)
  void traceTouch(uint64_t* mark) {  // fut test: *mark = mark (it ran), as tier 1
    fn.line = line();
    int m = add({.op = ir::CONST, .ty = ir::ANY, .k = (int64_t)(uintptr_t)mark});
    add({.op = ir::SETSLOT, .a = m, .b = m, .k = 0});
  }
  void hotCounter(void*, int, const std::vector<int>&) { no("a hot counter"); }
  void profIn(u32) { no("profile counters"); }  // (fut --profile turns tier 2 off)
  void profCatch() {}
  void profLine(int) {}
  std::vector<int> rets;  // with a result type or exit checks, returns go to one exit that runs them (finish)
  void ret() {
    if (F->init) ldl(0, F->selfHome);
    if (F->retTy || F->exit || F->effHome >= 0 || F->inl) rets.push_back(fn.jumpFwd());
    else add({.op = ir::RET, .a = rd(0)});
    F->live = false;
  }
  Code finish() {
    if (F->inl) {  // an inlined callee's end: its returns join, the result in x0
      if (!fn.blocks[fn.cur].ended) wr(0, fn.konst(NIL));
      fn.label(rets), rets.clear(), rets.swap(inls.back().rets);
      if (F->retTy) typeCheck(F->retTy, F->retSite, F->retTy == TY_NUM);
      inls.back().result = rd(0);
      return Code{};
    }
    if (F->self >= 0 && !F->retNum)  // (tier2() then compiles it again without assuming its calls to itself give numbers)
      return building = false, pass = 1, generic = false, Code{};
    if (pass == 1 && osrLoop >= 0 && !osrIn) no("OSR: no such loop");
    if (pass == 1 && osrLoop >= 0) {  // (no loop's: it can't be, the stub says which; the first's way in, as a branch must go somewhere)
      int at = fn.cur;
      fn.cur = osrDispatch, fn.jumpTo(fn.osrEntries[0].second), fn.cur = at;
    }
    if (!fn.blocks[fn.cur].ended) wr(0, F->init ? fn.read(hv(F->selfHome)) : fn.konst(NIL));
    if (F->retTy || F->exit || F->effHome >= 0) {
      fn.label(rets), rets.clear();
      if (F->retTy) typeCheck(F->retTy, F->retSite, F->retTy == TY_NUM);
      if (F->exit) F->live = true, F->facts.reset(), F->exit();
      if (F->effHome >= 0)  // the caller's effects back
        add({.op = ir::VMSTORE, .a = fn.read(1000 + F->effHome), .k = EOFF}),
        add({.op = ir::VMSTORE, .flags = 2, .a = fn.read(1000 + F->effHome + 1), .k = EOFF + 16});
    }
    if (!fn.blocks[fn.cur].ended) add({.op = ir::RET, .a = rd(0)});
    if (pass == 1 && (!targets.empty() || !inlinedNames.empty())) {  // (inlined: the epoch checks need pass 2)
      for (auto* m : {&pollFails, &entryFails})
        for (auto& [t, es] : *m) targets[t].insert(targets[t].end(), es.begin(), es.end());
      return pass = 2, Code{};
    }  // building stays: tier2() parses again (again())
    for (auto [t, j] : reentryJ) if (!fn.blocks[j].sealed) fn.seal(j);  // (those pass 2 never came back to)
    fn.redundantPhis();
    fn.guard = F->guard, fn.calls = fn.calls || F->calls, fn.inlined = !inlinedNames.empty(), building = false, pass = 1, generic = false;
    fn.stub = F->stub, fn.deopt = deopt, fn.npar = F->npar, fn.reSlots = F->maxd - F->npar;
#if __wasm__
    Code k = lowerWasm(fn);
#else
    Code k = lowerA64(fn);
#endif
    k.name = F->k.name, k.file = F->k.file, k.inl = inlSites;
    if (profilePass == PASS_WALL) optNotes(k);
    return k;
  }
  // fut perf (std/tools/perf.fut), from the wall pass: what this optimized code still does on its usual way (not its cold
  // blocks, nor the generic copy), by source line, one record for each function its lines come from (itself and what it
  // inlined): "code", the lines it has code for; "alloc", line:kind where it may still allocate (new: an instance or
  // vector it made and kept, as it escapes; call: a call it didn't inline, or a builtin's; list, map, closure, format:
  // one made; generic: an operation on values of unknown types, as + on strings; access: a field or index of an object
  // of a class it doesn't know); "generic", line:op:side for arithmetic and comparisons whose operand (a: the left, b:
  // the right, ab: both) it didn't know to be a number
  void optNotes(const Code& k) {
    std::vector<char> seen(fn.blocks.size(), 0);
    std::vector<int> work = {0};
    for (int l : fn.landings) work.push_back(l);
    for (int b : work) seen[b] = 1;
    while (!work.empty()) {
      int b = work.back();
      work.pop_back();
      for (int s : fn.blocks[b].succ) if (s >= 0 && !seen[s]) seen[s] = 1, work.push_back(s);
    }
    auto helperKind = [](int h) -> const char* {  // what a helper may make (nullptr: nothing: checks, polls, counters)
      switch (h) {
        case H_POLL: case H_STACK: case H_NUMCHK: case H_UNDEF: case H_STALE: case H_HOT: case H_TYPECHK: case H_EFFECT: case H_FUEL:
        case H_BUDGET: case H_OSR: case H_STRESS: case H_DEOPT: case H_PROFIN: case H_PROFOUT: case H_PROFTO: case H_PROFLINE: case H_ITER: return nullptr;
        case H_LIST: return "list";
        case H_MAP: return "map";
        case H_CLOSURE: return "closure";
        case H_FORMAT: case H_PRINTARGS: return "format";
        case H_BINOP: return "generic";
        case H_GETF: case H_SETF: case H_GETI: case H_SETI: return "access";
        case H_VEC2: case H_VEC3: case H_VEC4: case H_NEWINST: return "new";
        default: return "call";
      }
    };
    static const char* ops[] = {"+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">=", "&", "|", "^", "<<", ">>"};
    struct Of { std::set<int> code; std::set<std::pair<int, std::string>> alloc, generic; };
    std::map<std::pair<std::string, std::string>, Of> of;  // by (file, function)
    for (size_t b = 0; b < fn.blocks.size(); b++) {
      const ir::Block& B = fn.blocks[b];
      if (!seen[b] || B.cold || B.generic) continue;
      for (int v : B.code) {
        if (fn.fwd[v] >= 0) continue;
        const ir::Ins& i = fn.ins[v];
        int tag = i.line >> INL_SHIFT, line = i.line & ((1 << INL_SHIFT) - 1);
        if (!line) continue;
        bool inl = tag && tag <= (int)inlSites.size();
        Of& o = of[{inl ? inlSites[tag - 1].file : k.file, inl ? inlSites[tag - 1].name : k.name}];
        o.code.insert(line);
        int op = i.op == ir::BIN && i.flags != 3 ? i.sub : i.op == ir::BRANCH && i.sub == ir::C_CMP && i.flags != 3 ? (int)i.k : -1;
        if (op == O_EQ || op == O_NE) op = -1;  // (== on anything is cheap)
        const char* kind = op >= 0 ? "generic" : i.op == ir::NEWINST || i.op == ir::VECMAKE || i.op == ir::CONSTRUCT ? "new"
                         : i.op == ir::CALL || i.op == ir::CALLW ? "call" : i.op == ir::HELPER || i.op == ir::COLLECT ? helperKind(i.sub)
                         : i.op == ir::FIELD || i.op == ir::INDEX ? "access" : i.op == ir::BIN && i.flags != 3 ? "generic" : nullptr;
        if (kind) o.alloc.insert({line, kind});
        if (op >= 0 && op < 16) o.generic.insert({line, std::string(ops[op]) + ":" + (i.flags & 1 ? "b" : i.flags & 2 ? "a" : "ab")});
      }
    }
    for (auto& [at, o] : of) {
      std::string code, alloc, generic;
      for (int l : o.code) code += (code.empty() ? "" : ",") + std::to_string(l);
      for (auto& [l, x] : o.alloc) alloc += (alloc.empty() ? "" : ",") + std::to_string(l) + ":" + x;
      for (auto& [l, x] : o.generic) generic += (generic.empty() ? "" : ",") + std::to_string(l) + ":" + x;
      profileNote("{\"type\":\"opt\",\"in\":" + quoteJson(k.name) + ",\"file\":" + quoteJson(at.first) + ",\"name\":" + quoteJson(at.second) +
                  ",\"code\":\"" + code + "\",\"alloc\":\"" + alloc + "\",\"generic\":\"" + generic + "\"}");
    }
  }

  // ---- operators ----
  void binop(int op, bool lnum = false, bool rnum = false) {
    tick();
    uint8_t fed = arithFed(op);
    int a = rd(0), b = lit1();
    if (lnum) a = provenNum(a);
    if (rnum) b = provenNum(b);
    if (int r = vecOp(op, a, b, lnum, rnum, fed)) return wr(0, r);
    specNums(op, a, b, lnum, rnum, fed, true);
    if (op >= O_LT && op <= O_GE && lnum && rnum) return wr(0, add({.op = ir::BIN, .sub = (uint8_t)op, .flags = 3, .a = a, .b = b}));
    if (op <= O_DIV && lnum && rnum) return wr(0, add({.op = ir::FBIN, .ty = ir::NUM, .sub = (uint8_t)op, .a = a, .b = b}));
    wr(0, add({.op = ir::BIN, .sub = (uint8_t)op, .flags = uint8_t(lnum | rnum << 1), .a = a, .b = b}));
  }
  void slowOp(const Jumps&, int) { no("a slow path"); }

  // ---- vectors taken apart: vec2f..vec4f, f32s of 2 to 4 numbers (rt.cpp elementwise) ----
  // Arithmetic whose operands the deopt feedback saw were such f32s (Tier::shapes), or that pass 1 made itself, works
  // on their numbers: an operand checked to be one (C_VEC: a failure resumes pass 2 there) gives its numbers
  // (VECLANE), each result rounded to an f32 (F32R) as elementwise stores it. The f32s (VECMAKE) is made only if
  // something keeps it; reading its fields (v.x, v.zy) takes its numbers while nothing else has it (freshVec). So a
  // vector expression makes no f32s for its parts.
  int loopsBegun = 0;
  std::map<int, int> vecFresh;  // VECMAKE -> loopsBegun when made
  int known(int v) {  // v's width if it is a VECMAKE (an f32s of that many, live: nothing frees what it made)
    v = fn.R(v);
    return v > 0 && fn.ins[v].op == ir::VECMAKE ? (int)fn.ins[v].k : 0;
  }
  // v's width if it is a VECMAKE whose numbers are still its fields: nothing has used it since it was made (all that
  // could change it, or keep it to change later) and no loop has begun since (code after this in it may), else 0
  int freshVec(int v) {
    v = fn.R(v);
    if (!known(v)) return 0;
    auto it = vecFresh.find(v);
    if (it == vecFresh.end() || it->second != loopsBegun) return 0;
    for (size_t u = v + 1; u < fn.ins.size(); u++) {
      const ir::Ins& i = fn.ins[u];
      if (fn.R(i.a) == v || fn.R(i.b) == v || std::any_of(i.args.begin(), i.args.end(), [&](int x) { return fn.R(x) == v; }))
        return vecFresh.erase(it), 0;
    }
    return (int)fn.ins[v].k;
  }
  int vecMake(const std::vector<int>& lanes) {
    int v = add({.op = ir::VECMAKE, .k = (int64_t)lanes.size(), .args = lanes});
    return vecFresh[v] = loopsBegun, v;
  }
  // Tier 1's feedback at this + - * / < <= > >= (the next of its arithSites: the same parse), its operands' shapes as
  // Tier::shapes keeps them (0: only numbers, or none), and the count kept in step either way
  size_t arithN = 0;
  uint8_t arithFed(int op) {
    if (!fedOp(op)) return 0;
    size_t n = arithN++;
    if (pass != 1 || !arithFeedback || n >= arithFeedback->size()) return 0;
    const ArithSite& s = (*arithFeedback)[n];
    if (s.op != op) return arithFeedback = nullptr, 0;  // (the parses differ: no more feedback)
    return arithShapes(s.ic);
  }
  // a and b checked to be numbers, unless tier 1 saw that one wasn't a number or a vector (fed's nibble 15: a
  // string, say) there: a check that would only fail. noted: each check's failure notes its operand (guard).
  void specNums(int op, int& a, int& b, bool& lnum, bool& rnum, uint8_t fed, bool noted) {
    if (!specOk(op)) return;
    if (!lnum && (fed & 15) != 15) a = guardNum(a, noted ? 0 : -1), lnum = true;
    if (!rnum && (fed >> 4) != 15) b = guardNum(b, noted ? 1 : -1), rnum = true;
  }
  // fed: tier 1's shapes here (arithFed), so a first compile takes vectors apart too; a deopt's (Tier::shapes) win
  int vecOp(int op, int a, int b, bool lnum, bool rnum, uint8_t fed) {  // a op b on numbers, or 0
    if (pass != 1 || op > O_DIV) return 0;
    int fa = freshVec(a), fb = freshVec(b);
    uint8_t sh = speculate ? fed : 0;
#if !__wasm__
    if (Tier* t = (Tier*)osrTier; t && deoptOn && t->vecBad.count(seq - 1)) sh = 0;
    else if (t && deoptOn)
      if (auto it = t->shapes.find(seq - 1); it != t->shapes.end() && it->second != 0xff)
        for (int k = 0; k < 8; k += 4)
          if (int d = it->second >> k & 15) sh = uint8_t((sh & ~(15 << k)) | d << k);
#endif
    auto shape = [&](int v, int fresh, bool num, int fed) { return fresh ? fresh : num || numVal(v) ? 1 : known(v) ? known(v) : fed; };
    int na = shape(a, fa, lnum, sh & 15), nb = shape(b, fb, rnum, sh >> 4);
    if (na < 2 && nb < 2) return 0;
    if (!na) na = 1;  // (the other a vector: one nothing is known of is taken to be a number, its check noting it)
    if (!nb) nb = 1;
    if (na > 4 || nb > 4 || (na > 1 && nb > 1 && na != nb)) return 0;
    int n = std::max(na, nb);
    auto lanes = [&](int v, int w, int fresh) {
      std::vector<int> l;
      if (fresh) return fn.ins[fn.R(v)].args;
      if (w == 1) return std::vector<int>(n, guardNum(v, v == a ? 0 : 1));
      fn.line = line();
      if (known(v) != w) guard({.sub = ir::C_VEC, .a = v, .k = w}, v == a ? 0 : 1);
      for (int i = 0; i < w; i++) l.push_back(add({.op = ir::VECLANE, .ty = ir::NUM, .a = v, .k = i}));
      return l;
    };
    std::vector<int> la = lanes(a, na, fa), lb = lanes(b, nb, fb), r;
    for (int i = 0; i < n; i++)
      r.push_back(add({.op = ir::F32R, .ty = ir::NUM, .a = add({.op = ir::FBIN, .ty = ir::NUM, .sub = (uint8_t)op, .a = la[i], .b = lb[i]})}));
    return vecMake(r);
  }
  // vec2f(x, y) .. vec4f(x, y, z, w) of numbers: their f32s, a VECMAKE (pass 1; a resume point before and after, as
  // the native's call has in pass 2)
  bool vecMake(int base, int n) {
    fn.line = line();
    tick();
    if (pass != 1 || !speculate) return false;
    std::vector<int> l;
    for (int i = 0; i < n; i++) {
      int a = fn.R(fn.read(1000 + base + 1 + i));
      if (fn.ins[a].op == ir::CONST && isNum((V)fn.ins[a].k)) l.push_back(fn.konst(box((double)(float)num((V)fn.ins[a].k))));
      else l.push_back(add({.op = ir::F32R, .ty = ir::NUM, .a = guardNum(a)}));
    }
    wr(0, vecMake(l)), F->depth = base;
    afterCall();
    return true;
  }
  // v.x, v.zy where tier 1's cache never held a class (an f32s doesn't fill it): checked to be an f32s that has them
  // (a failure resumes pass 2 here), and read straight
  bool vecRead(int64_t sym) {
    std::vector<int> at = swizzle(sym, 4);
    if (at.empty()) return false;
    int o = rd(0), need = *std::max_element(at.begin(), at.end()) + 1;
    fn.line = line();
    guard({.sub = ir::C_VEC, .flags = 1, .a = o, .k = need});
    std::vector<int> l;
    for (int i : at) l.push_back(add({.op = ir::VECLANE, .ty = ir::NUM, .a = o, .k = i}));
    return wr(0, l.size() == 1 ? l[0] : vecMake(l)), true;
  }
  // v.x = e where tier 1's store only ever saw vectors (fieldSaw): checked to be an f32s that has it (a failure
  // resumes pass 2 here), and stored straight, rounded to an f32
  bool vecWrite(int64_t sym) {
    std::vector<int> at = swizzle(sym, 4);
    if (at.size() != 1) return false;  // (v.xy = w: the generic store)
    int o = rd(0), v = rd(2);
    fn.line = line();
    guard({.sub = ir::C_VEC, .flags = 1, .a = o, .k = at[0] + 1});
    targets[seq - 1].push_back(fn.branch({.sub = ir::C_NOTXN})), specStores = true;
    v = guardNum(v);
    add({.op = ir::VECSET, .a = o, .b = v, .k = at[0]});
    return specStoreAt = seq, wr(0, v), true;
  }
  static std::vector<int> swizzle(int64_t sym, int w) {  // the numbers v.x, v.zy names, of an f32s of w (none: not one)
    const std::string& nm = symName((int)sym);
    std::vector<int> at;
    if (nm.empty() || nm.size() > 4) return at;
    for (const char* set : {"xyzw", "rgba"}) {
      at.clear();
      for (char c : nm) {
        const char* p = c ? strchr(set, c) : nullptr;
        if (!p || p - set >= w) break;
        at.push_back(int(p - set));
      }
      if (at.size() == nm.size()) return at;
    }
    return {};
  }
  bool vecField(int64_t sym) {  // v.x, v.zy of a VECMAKE whose numbers are its fields: those numbers
    int o = fn.R(rd(0)), w = freshVec(o);
    std::vector<int> at = w ? swizzle(sym, w) : std::vector<int>{}, l;
    if (at.empty()) return false;
    for (int i : at) l.push_back(fn.ins[o].args[i]);
    return wr(0, l.size() == 1 ? l[0] : vecMake(l)), true;
  }
  void neg(bool num) {
    tick();
    int a = rd(0);
    if (num) a = provenNum(a);
    if (!num && pass == 1 && speculate) a = guardNum(a), num = true;
    wr(0, add({.op = num ? ir::FNEG : ir::NEG, .ty = num ? ir::NUM : ir::ANY, .a = a}));
  }
  void notOp() { wr(0, add({.op = ir::NOT, .a = rd(0)})); }
  void sqrtNum() { wr(0, add({.op = ir::FSQRT, .ty = ir::NUM, .a = rd(0)})); }
  void fpAssign(int h, int op, bool rnum, bool lnum) {  // local h op= x1 (or the literal)
    tick();
    uint8_t fed = arithFed(op);
    int a = fn.read(hv(h)), b = lit1();
    if (lnum) a = provenNum(a);
    if (rnum) b = provenNum(b);
    if (int r = vecOp(op, a, b, lnum, rnum, fed)) return fn.write(hv(h), r);
    specNums(op, a, b, lnum, rnum, fed, true);
    if (lnum && rnum) return fn.write(hv(h), add({.op = ir::FBIN, .ty = ir::NUM, .sub = (uint8_t)op, .a = a, .b = b}));
    fn.write(hv(h), add({.op = ir::BIN, .sub = (uint8_t)op, .flags = uint8_t(lnum | rnum << 1), .a = a, .b = b}));
  }
  int shortBegin(bool isAnd) {  // && / || as a value: skip the right side, keeping x0
    fn.line = line();
    Cond c;
    int skip = fn.branch({.sub = ir::C_TRUTHY, .a = rd(0)});  // the false edge
    if (isAnd) return skip;
    // ||: skip when true. The branch's true side is the new block; send it on, and continue on the false side.
    int t = fn.jumpFwd();
    int f = fn.label(std::array<int, 1>{skip});
    (void)f;
    return t;
  }
  void shortEnd(int j) { fn.label(std::array<int, 1>{j}); }

  // ---- conditions and control flow ----
  Cond one(int e) { Cond c; c.push_back(e); return c; }
  Cond compareCond(int op, bool lnum, bool rnum) {
    tick();
    uint8_t fed = arithFed(op);
    int a = rd(0), b = lit1();
    if (lnum) a = provenNum(a);
    if (rnum) b = provenNum(b);
    specNums(op, a, b, lnum, rnum, fed, false);
    return one(fn.branch({.sub = ir::C_CMP, .flags = uint8_t(lnum | rnum << 1), .a = a, .b = b, .k = op}));
  }
  Cond numberCond() { return one(fn.branch({.sub = ir::C_ISNUM, .a = rd(0)})); }
  bool coldElse = false;  // the else side of the condition just made is rarely run (len of a non-list)
  Cond listCond() { return coldElse = true, one(fn.branch({.sub = ir::C_KIND, .a = rd(0), .k = (int64_t)K::List})); }
  void listLen() { wr(0, add({.op = ir::LISTLEN, .ty = ir::NUM, .a = rd(0)})); }
  Cond nonNilCond() { return one(fn.branch({.sub = ir::C_NONNIL, .a = rd(0)})); }
  Cond truthyCond() { return one(fn.branch({.sub = ir::C_TRUTHY, .a = rd(0)})); }
  int via(const Jumps& es) {  // many edges into one: a block that only jumps on
    int keep = fn.cur, b = fn.newBlock(false, false);
    for (int e : es) fn.link(e, b);
    fn.seal(b), fn.cur = b;
    int e = fn.jumpFwd();
    fn.cur = keep;
    return e;
  }
  void andBegin() {}
  void andEnd(Cond& no, Cond& t) {
    if (no.n + t.n > 12) { int e = via(no); no = {}, no.push_back(e); }
    for (int j : t) no.push_back(j);
  }
  void orBegin(Cond& no, Jumps& yes) {
    if (yes.n == 12) { int e = via(yes); yes = {}, yes.push_back(e); }
    yes.push_back(fn.jumpFwd());
    fn.label(no), no = {};
  }
  void orEnd() {}
  void condDone(Jumps& yes) { if (yes.n) fn.label(yes); }
  void thenBegin(Cond&) {}
  int elseBegin(Cond& no, bool hasElse) {
    int e = hasElse ? fn.jumpFwd() : -1;
    fn.label(no);
    if (coldElse) fn.blocks[fn.cur].cold = true, coldElse = false;
    return e;
  }
  void ifEnd(int e) { if (e >= 0) fn.label(std::array<int, 1>{e}); }
  std::map<int, std::vector<int>> entryFails;  // (as pollFails: kept if there is a pass 2)
  void loopBegin(Loop& lp) {
    fn.line = line();
    tick();
    bool osrHere = pass == 1 && osrLoop >= 0 && lp.ord >= 0 &&
                   (lp.ord == osrLoop || (osrMore.count(lp.ord) && !lp.tries && !lp.atomics && !lp.handles));
    if (osrHere && (lp.ord >= (int)osrSigs.size() || F->loopSigs[lp.ord] != osrSigs[lp.ord])) {
      if (lp.ord == osrLoop) no("OSR: the loop's locals live elsewhere than in tier 1");
      osrHere = false;
    }
    if (osrHere) {
      // a way in here, reading what tier 1's frame holds (ir.h osrLoad), when the frame is in this loop
      std::vector<int> in;  // (and the way in from before: an outer loop's next iteration comes that way)
      if (!fn.blocks[fn.cur].ended) in.push_back(fn.jumpFwd());
      fn.cur = osrDispatch;
      int e = fn.branch({.sub = ir::C_NEBITS, .a = osrWhich, .k = (int64_t)lp.ord});
      osrDispatch = fn.cur;
      fn.cur = fn.newBlock(false, false), fn.link(e, fn.cur), fn.blocks[fn.cur].osrEntry = true, fn.seal(fn.cur);
      fn.osrEntries.push_back({lp.ord, fn.cur});
#if __wasm__
      // What this code takes to be numbers at the loop's top, checked once here (a failure: pass 2 at the loop), so
      // its phis are numbers too, not boxed values (lower_wasm.h: i64 locals, and moves to f64 each time round)
      for (int s = 0; s < F->depth && s + 128 < (int)F->facts.size(); s++)
        if (F->facts[s + 128] || isFReg(s)) fn.write(1000 + s, guardNum(fn.read(1000 + s)));
#endif
      in.push_back(fn.jumpFwd()), fn.label(in), osrIn = true;
    }
#if !__wasm__
    if (reentryOn && osrLoop >= 0 && !loopNest && !lp.tries && !lp.atomics && !lp.handles) {  // (an outermost loop: see reenter)
      if (pass == 1 && fn.blocks[fn.cur].live && !fn.blocks[fn.cur].ended) reentryJ[seq - 1] = fn.label(std::array<int, 0>{}, false);
      else if (pass == 2) if (auto it = reentryJ.find(seq - 1); it != reentryJ.end()) reentryAt[&lp] = it->second;
    }
#endif
    // (unspec too: the entry speculates nothing itself, and without it pass 2's copy of the loop has no way in, its
    // head reached only from its own back-edge, a cycle SSA's reads would go round for ever)
    if (pass == 1 && (speculate || unspec)) entryFails[seq - 1].push_back(fn.branch({.sub = ir::C_ENTRY}));
    lp.top = fn.label(std::array<int, 0>{}, false);
    loopNest++, loopsBegun++;  // (an f32s made before the loop may have changed when it comes round)
    if (lp.ord >= 0) loopDepth[lp.ord] = F->depth;
  }
  void loopExit(Loop& lp, Cond& c) { for (int j : c) lp.exit.push_back(j); }
  void exitIfEnd(Loop& lp) {
    for (int e : iterPast) lp.exit.push_back(e);
    iterPast.clear();
    lp.exit.push_back(fn.branch({.sub = ir::C_NEBITS, .a = rd(0), .k = (int64_t)END}));
  }
  void bodyBegin(Loop&) {}
  void contHere(Loop& lp) { lp.contAt = fn.label(lp.cont), lp.cont.clear(); }
  void loopBack(Loop& lp) {
    if (stepsOn) fn.line = line(), fuel();
#if __wasm__
    // V8 runs new code unoptimized at first, and only a later call of it gets its optimized code: a long loop in one
    // call (this, or OSR's) would never get there. So now and then it carries on in OSR's code for this loop, a call.
    if (pass == 1 && !generic && osrTier && !((Tier*)osrTier)->inv && inls.empty() && lp.ord >= 0 && !lp.tries && !lp.atomics && !lp.handles) {
      ir::Ins r{.op = ir::REENTER, .k = (int64_t)(uintptr_t)osrTier, .k2 = lp.ord};
      for (int s = 0; s < loopDepth.at(lp.ord); s++) r.args.push_back(fn.read(1000 + s));
      fn.line = line(), add(std::move(r));
    }
#endif
    poll();
    if (auto it = reentryAt.find(&lp); it != reentryAt.end()) return reenter(lp, it->second);
    fn.jumpTo(lp.top), fn.seal(lp.top);
  }
  // Re-entry: pass 2's copy of a loop goes round in pass 1's (from the block before its top, j), each time its
  // values are as pass 1 takes them there: no reload since the compile, and a number where pass 1 has one; else it
  // goes round in pass 2. So one failed guard costs the rest of an iteration, not the rest of the call (a game's
  // main loop). Pass 1's loop gets the way in at j, which stays unsealed until now (SSA: Func::seal). Only an
  // outermost loop: a way into an inner one, from outside the loop around it, would make pass 2's copy part of that
  // loop (what reaches its back-edge), which then hoists nothing (sieve, nbody: 15% slower). And only in OSR's code
  // (a call that stays in its loops, what this is for): j's way in from pass 2 takes away from pass 1's code after
  // it what came before it (that a list is one: a for-in over it then dispatches on its kind, nbody 13% slower).
  bool reentryOn = !::optSwitch("FUT_OPT_NOREENTRY");
  std::map<int, int> reentryJ;              // pass 1: a loop's tick -> the block before its top
  std::map<const Loop*, int> reentryAt;     // pass 2: a loop pass 1 has too -> that block
  int loopNest = 0;                         // the loops open around this point (inlined callees' too)
  bool numEntering(int v, std::set<int>& seen) {  // v (pass 1's, entering the loop) is a number
    v = fn.R(v);
    if (v == 0 || fn.ins[v].ty == ir::NUM) return v != 0;  // (an f64: OSR's from an F register, a NUM param's)
    ir::Ins& i = fn.ins[v];
    if (i.op != ir::PHI || i.args.empty()) return false;
    if (!seen.insert(v).second) return true;
    for (int a : i.args) if (fn.R(a) != v && !numEntering(a, seen)) return false;
    return true;
  }
  void reenter(Loop& lp, int j) {
    if (fn.blocks[j].preds.empty() || fn.blocks[j].sealed) return fn.jumpTo(lp.top), fn.seal(lp.top);
    int in = fn.blocks[j].preds[0];
    std::map<int, int> incomplete(fn.blocks[j].incomplete.begin(), fn.blocks[j].incomplete.end());  // (no reference: blocks grow)
    std::vector<int> stay;
    stay.push_back(fn.branch({.sub = ir::C_EPOCH, .flags = 1, .k = pollEpoch}));
    for (auto [var, phi] : incomplete) {
      std::set<int> seen;
      if (!numEntering(fn.readIn(var, in), seen)) continue;
      int x = fn.readIn(var, fn.cur);
      if (fn.ins[fn.R(x)].ty == ir::NUM) continue;
      stay.push_back(fn.branch({.sub = ir::C_ISNUM, .flags = 4, .a = x}));
      fn.blocks[fn.cur].defs[var] = add({.op = ir::NUMOF, .ty = ir::NUM, .a = x});
    }
    fn.jumpTo(j), fn.seal(j);
    for (int e : stay) fn.link(e, lp.top);
    fn.seal(lp.top);
  }
  void loopEnd(Loop& lp) {
    loopNest--;
    if (!lp.cont.empty()) no("a continue after the loop's step");
    std::vector<int> out(lp.exit.begin(), lp.exit.end());
    out.insert(out.end(), lp.brk.begin(), lp.brk.end());
    fn.label(out);
  }
  void jump(Loop& lp, bool brk) { (brk ? lp.brk : lp.cont).push_back(fn.jumpFwd()); }
  void continueUnless(Loop& lp, Cond& c) { for (int j : c) lp.cont.push_back(j); }
  void leaveTries(size_t k) { if (F->tries.size() > k) add({.op = ir::TRYEND, .k = tryOrd.at(F->tries[k])}); }  // (k.. unlinked)
  void rangeTest(Loop& lp, int a, int b, int v) {  // for v in a..b: exit unless a < b; v = a
    int va = provenNum(fn.read(hv(a))), vb = provenNum(fn.read(hv(b)));  // (checked when stored: forStmt)
    fn.line = line();
    lp.exit.push_back(fn.branch({.sub = ir::C_CMP, .flags = 3, .a = va, .b = vb, .k = O_LT}));
    fn.write(hv(v), va);
    if (v >= 0) wr(0, va);
  }
  void rangeStep(int a) {
    fn.line = line();
    int v = add({.op = ir::FBIN, .ty = ir::NUM, .sub = O_ADD, .a = fn.read(hv(a)), .b = fn.konst(box(1.0))});
    fn.write(hv(a), v);
    if (!isF(a)) wr(0, v);
  }

  // ---- calls ----
  void callDirect(int base, int n, u32* stub) {  // (more than 8: lower_a64.h passes them in the window)
    ir::Ins c{.op = ir::CALL, .k = (int64_t)(uintptr_t)stub};
    for (int i = 0; i < n - 1; i++) c.args.push_back(fn.read(1000 + base + i));
    if (n) c.args.push_back(rd(0));
    wr(0, add(std::move(c))), F->depth = base, F->calls = true;
    afterCall();
  }

  std::vector<int> slots(int base, int n) {
    std::vector<int> out;
    for (int i = 0; i < n; i++) out.push_back(fn.read(1000 + base + i));
    return out;
  }
  // Method calls: the index into tier 1's (Fun::callSites); a site whose cache holds one class's method, which a
  // check of the receiver's header makes this call's (compile.cpp inlineMethod).
  size_t callN = 0;
  static bool instMethod(const IC& c) { return (c.key & (0xffff & ~((uint64_t)INST_OUT << 8))) == (uint64_t)K::Inst && (c.key >> 16 & 0xffff) != 0xffff && c.val; }
  const IC* methodSite(int sym, int* ic = nullptr) {
    if (pass != 1 || !speculate || !callFeedback || callN >= callFeedback->size()) return nullptr;
    const FieldSite& s = (*callFeedback)[callN];
    if (s.sym != sym) return callFeedback = nullptr, nullptr;  // (the parses differ: no more feedback)
    const IC& c = vm->ics[s.ic];
    if (!s.ic || !instMethod(c)) return nullptr;
    if (ic) *ic = s.ic;
    return &c;
  }
  void methodSiteTaken() { callN++; }
  // A method call's test of its receiver's header (its class, slot count, and slots inline or not: what makes its
  // field reads in the inlined method plain slot loads); the miss's edge
  int headerTest(int o, uint64_t hdr) {
    fn.line = line();
    return fn.branch({.sub = ir::C_HDR, .a = o, .b = add({.op = ir::CONST, .ty = ir::ANY, .k = (int64_t)hdr})});
  }
  void guardHeader(int o, uint64_t hdr) { targets[seq - 1].push_back(headerTest(o, hdr)); }
  void callWindow(int base, int n, int sym, bool super) {
    if (sym && !super) callN++;
    fn.line = line();
    ir::Ins c{.op = ir::CALLW, .flags = (uint8_t)super, .k = sym, .args = slots(base, n + 1)};
    if (sym && !super) c.ic = cache();
    if (super) c.k2 = global(F->cls).slot;
    wr(0, add(std::move(c))), F->depth = base, F->calls = true;
    afterCall();
  }
  // A construction's cache in tier 1 (the next of its ctorSites: the same parse), or 0; constructCall counts it
  size_t ctorN = 0;
  std::map<int, Class*> newInstClass;  // each NEWINST's class (this compile's: fieldCache)
  int ctorSite() {
    if (!ctorFeedback || ctorN >= ctorFeedback->size()) return 0;
    int ic = (*ctorFeedback)[ctorN];
    return ic > 0 && ic < MAXIC ? ic : 0;
  }
  void constructCall(int base, int n) {
    ctorN++;
    fn.line = line();
    wr(0, add({.op = ir::CONSTRUCT, .ic = cache(), .args = slots(base, n + 1)})), F->depth = base, F->calls = true;
    afterCall();
  }
  // A field whose cache in tier 1 holds one class: that class's slot, read or written straight, behind a check of the
  // object's header (and, for a store, that no transaction is open: rt_setf saves the object first). A check that
  // fails resumes pass 2 at this field, generically. One that has held 2 to 4 classes (polyIC) tests the header
  // against each, the cache's class first, and reads or writes the slot of the one it is (those that share a slot,
  // one way); only the last test is a check.
  size_t fieldN = 0;   // field accesses so far in this pass (the index into tier 1's: the same parse)
  bool specStores = false;
  int specStoreAt = -1;  // the tick after the last store made straight to a slot (no invariants: see invPendingBegin)
  static constexpr int FIELDV = 991;  // the variable a polymorphic read's ways meet in
  static constexpr int DEFV = 988;    // and a slot's value or its default (fieldDefault)
  static constexpr int NEWV = 987;    // an inlined construction's instance, across its init (newInstance)
  int fieldIc = 0;  // (fieldCache: tier 1's cache at this site)
  bool fieldNever = false;  // (fieldCache: tier 1's read here has only seen vectors, f32s of 2..4: fieldSaw)
  std::vector<IC> fieldCache(int64_t sym, bool set) {
    size_t n = fieldN++;
    fieldNever = false, fieldIc = 0;
    if (pass != 1 || !speculate || !fieldFeedback || n >= fieldFeedback->size()) return {};
    const FieldSite& s = (*fieldFeedback)[n];
    if (s.sym != sym || s.set != set) return fieldFeedback = nullptr, std::vector<IC>{};  // (the parses differ: no more feedback)
    if (!s.ic) return {};
    fieldIc = s.ic;
    fieldNever = vm->ics[s.ic].key == ~0ull && fieldSaw(s.ic) == 4;
    auto usable = [&](const IC& c) {
      if ((c.key & (0xffff & ~((uint64_t)INST_OUT << 8))) != (uint64_t)K::Inst || (c.key >> 16 & 0xffff) == 0xffff) return false;  // (EMPTY: all ones; INST_OUT: either)
      return (uint32_t)c.val < 4096 && !(set && (c.val >> 33 & 1));  // bit 33: invariants to check
    };
    IC c = vm->ics[s.ic];
    if (!usable(c)) {  // (a read of an instance made here: its class's slot, though the cache never held one)
      auto it = set ? newInstClass.end() : newInstClass.find(fn.R(fn.read(0)));
      if (it == newInstClass.end()) return {};
      uint64_t h = (uint64_t)fn.ins[it->first].k;
      int slot = it->second->layout.find((int)sym);
      if (slot < 0 || (uint64_t)slot >= (h >> 16 & 0xffff)) return {};
      return {IC{h, (uint64_t)slot}};
    }
    std::vector<IC> cs{c};
    if (::optSwitch("FUT_OPT_NOPOLY")) return cs;
    for (const IC& p : polyIC(s.ic)) {
      if (p.key == c.key) continue;
      if (!usable(p)) return {c};
      cs.push_back(p);
    }
    return cs;
  }
  void field(int64_t sym, bool set) {
    fn.line = line();
    tick();
    std::vector<IC> cs = fieldCache(sym, set);
    if (!set && pass == 1 && vecField(sym)) return;
    if (fieldNever && (set ? vecWrite(sym) : vecRead(sym))) return;
    if (!cs.empty()) {
      auto fail = [&](ir::Ins b) { targets[seq - 1].push_back(fn.branch(b)); };
      int o = rd(0);
      int v = set ? rd(2) : -1;
      if (set && std::any_of(cs.begin(), cs.end(), [](const IC& c) { return c.val >> 32 & 1; })) v = guardNum(v);  // a `num` field
      if (set) fail({.sub = ir::C_NOTXN}), specStores = true;
      // the ways: one a slot, and whether the slots are inline (no INST_OUT in the header: SLOTS loads nothing)
      auto wayOf = [](const IC& c) { return (uint64_t)(uint32_t)c.val | (c.key >> 8 & INST_OUT ? 1ull << 32 : 0); };
      std::vector<uint64_t> slotKs;
      std::vector<Jumps> into;
      for (const IC& c : cs)
        if (std::find(slotKs.begin(), slotKs.end(), wayOf(c)) == slotKs.end()) slotKs.push_back(wayOf(c)), into.emplace_back();
      for (size_t j = 0; j < cs.size(); j++) {
        size_t w = std::find(slotKs.begin(), slotKs.end(), wayOf(cs[j])) - slotKs.begin();
        int h = add({.op = ir::CONST, .ty = ir::ANY, .k = (int64_t)cs[j].key});
        if (j + 1 == cs.size()) fail({.sub = ir::C_HDR, .a = o, .b = h});  // the last: a check
        else {
          int miss = fn.branch({.sub = ir::C_HDR, .a = o, .b = h});
          into[w].push_back(fn.jumpFwd()), fn.label(std::array<int, 1>{miss});
          continue;
        }
        if (slotKs.size() > 1) into[w].push_back(fn.jumpFwd());
      }
      std::vector<int> joins;
      for (size_t w = 0; w < slotKs.size(); w++) {
        if (slotKs.size() > 1 || cs.size() > 1) fn.label(into[w]);
        int sl = add({.op = ir::SLOTS, .flags = (uint8_t)!(slotKs[w] >> 32), .a = o}), k = (int)(uint32_t)slotKs[w];
        if (set) add({.op = ir::SETSLOT, .a = sl, .b = v, .k = k});
        else {
          int g = add({.op = ir::GETSLOT, .a = sl, .k = k});
          V d;
          if (cs.size() == 1 && fieldDefault(fieldIc, cs[0].key, &d)) {  // never assigned in some: its default
            int absent = fn.branch({.sub = ir::C_NEBITS, .a = g, .k = (int64_t)ABSENT});
            fn.write(DEFV, g);
            int got = fn.jumpFwd();
            fn.label(std::array<int, 1>{absent}), fn.write(DEFV, fn.konst(d)), fn.label(std::array<int, 1>{got});
            g = fn.read(DEFV);
          } else fail({.sub = ir::C_NEBITS, .a = g, .k = (int64_t)ABSENT});
          if (slotKs.size() == 1) v = g;
          else fn.write(FIELDV, g);
        }
        if (slotKs.size() > 1) joins.push_back(fn.jumpFwd());
      }
      if (slotKs.size() > 1) {
        fn.label(joins);
        if (!set) v = fn.read(FIELDV);
      }
      if (set) specStoreAt = seq;
      return wr(0, v);
    }
    wr(0, add({.op = ir::FIELD, .sub = set, .a = rd(0), .b = set ? rd(2) : -1, .k = sym, .ic = cache(set)}));
  }
  // A list indexed by a number: its element, behind checks that it is a list and the index in range (that the site's
  // cache in tier 1 says it never saw anything else); a failure resumes pass 2 here.
  size_t indexN = 0;
  static constexpr int ELEMV = 990;  // the variable an element read's two ways (values, bytes) meet in
  int listSite() {  // its cache, or 0
    size_t n = indexN++;
    if (pass != 1 || !speculate || !indexFeedback || n >= indexFeedback->size()) return 0;
    int ic = (*indexFeedback)[n];
    return ic && vm->ics[ic].key != 0 ? ic : 0;
  }
  void index(bool set) {
    fn.line = line();
    tick();
    if (int ic = listSite()) {
      auto fail = [&](ir::Ins b) { targets[seq - 1].push_back(fn.branch(b)); };
      int l = rd(0), x = guardNum(rd(1)), v = set ? rd(2) : -1;
      fail({.sub = ir::C_KIND, .flags = set, .a = l, .k = (int64_t)K::List});
      listSeen.insert(fn.R(l));
      if (set) fail({.sub = ir::C_NOTXN});
      bool boolChk = false;  // (a byte holds only true or false)
      if (set) {
        int c = fn.R(v);
        boolChk = fn.ins[c].op != ir::CONST || ((V)fn.ins[c].k != TRUE_ && (V)fn.ins[c].k != FALSE_);
      }
      // A list of values, or one of bytes (List::bits, not null just when it is compact): which one, then the index
      // in range of it. Both inline, bytes first if tier 1 saw them here (its cache's val).
      // (a site tier 1 never ran, storing true or false, likely stores into a list of them: bytes first too)
      bool bytesFirst = vm->ics[ic].val != 0 || (set && !boolChk);
      auto way = [&](bool bytes) {
        int base = add({.op = ir::LISTBASE, .sub = bytes, .a = l}), n = add({.op = ir::LISTLEN, .ty = ir::NUM, .sub = uint8_t(1 + bytes), .a = l});
        fail({.sub = ir::C_INBOUNDS, .a = x, .b = n});
        if (bytes && boolChk) fail({.sub = ir::C_BOOL, .a = v});
        if (set) add({.op = ir::SETELEM, .sub = bytes, .a = base, .b = x, .args = {v}});
        else fn.write(ELEMV, add({.op = ir::ELEM, .sub = bytes, .a = base, .b = x}));
      };
      int bits = add({.op = ir::LISTBASE, .sub = 1, .a = l});
      int other = fn.branch({.sub = ir::C_NONZERO, .flags = !bytesFirst, .a = bits});
      way(bytesFirst);
      int done = fn.jumpFwd();
      fn.label(std::array<int, 1>{other});
      int first = fn.cur;
      size_t made = fn.blocks.size();
      way(!bytesFirst);
      fn.blocks[first].unlikely = true;
      for (size_t b = made; b < fn.blocks.size(); b++) fn.blocks[b].unlikely = true;
      fn.label(std::array<int, 1>{done});
      return wr(0, set ? v : fn.read(ELEMV));
    }
    ir::Ins i{.op = ir::INDEX, .sub = set, .a = rd(0), .b = rd(1)};
    if (set) i.args.push_back(rd(2));
    wr(0, add(std::move(i)));
  }
  // x.push(v): tier 1 records it as a method call (its miss calls the method), so it takes a call site here too. One
  // whose cache saw only untyped lists (or nothing: it never missed) checks that x is one and no transaction is open
  // (the first may go out of loops), then appends inline (LISTPUSH flags 1), to the bytes first if v is true or false.
  void listPush(int base) {
    fn.line = line();
    tick();
    bool spec = false;
    if (pass == 1 && speculate && callFeedback && callN < callFeedback->size()) {
      const FieldSite& s = (*callFeedback)[callN];
      if (s.sym != S_push) callFeedback = nullptr;  // (the parses differ: no more feedback)
      else if (s.ic) spec = vm->ics[s.ic].key == ~0ull || (vm->ics[s.ic].key & 0xffff) == (uint64_t)K::List;
    }
    callN++;
    int l = fn.read(1000 + base), v = rd(0);
    ir::Ins p{.op = ir::LISTPUSH, .a = l, .b = v, .ic = cache()};
    if (spec) {
      auto fail = [&](ir::Ins b) { targets[seq - 1].push_back(fn.branch(b)); };
      fail({.sub = ir::C_KIND, .flags = 1, .a = l, .k = (int64_t)K::List});
      listSeen.insert(fn.R(l));
      fail({.sub = ir::C_NOTXN});
      int c = fn.R(v);
      p.flags = 1, p.sub = fn.ins[c].op == ir::CONST && ((V)fn.ins[c].k == TRUE_ || (V)fn.ins[c].k == FALSE_);
    }
    wr(0, add(std::move(p))), F->calls = true;
  }
  void typeCheck(uint64_t t, int site, bool numFast) {
    fn.line = line();
    add({.op = ir::TYPECHK, .flags = numFast, .a = rd(0), .k = (int64_t)t, .k2 = site});
  }

  // ---- not yet: these keep the function in tier 2 ----
  void closure(Fn* f, int base, int n) {  // rt_closure(fn, n, the n values): as COLLECT, the values in the window
    fn.line = line();
    ir::Ins c{.op = ir::COLLECT, .sub = (uint8_t)H_CLOSURE, .k = n, .k2 = (int64_t)box(f)};
    for (int i = 0; i < n; i++) c.args.push_back(fn.read(1000 + base + i));
    wr(0, add(std::move(c))), F->depth = base;
  }
  void capLoad(int i) { fn.line = line(), wr(0, add({.op = ir::CAPLOAD, .a = fn.read(hv(F->cloHome)), .k = i})); }
  void capStore(int i) { fn.line = line(), add({.op = ir::CAPSTORE, .a = fn.read(hv(F->cloHome)), .b = rd(0), .k = i}); }
  void effectsIn(uint64_t mask, int site) {  // (the old allowed effects and who in two slots, as tier 1's)
    int s = F->effHome = slot();
    slot();
    fn.line = line();
    int who = add({.op = ir::VMLOAD, .flags = 2, .k = EOFF + 16});
    int old = add({.op = ir::EFFIN, .k = (int64_t)mask, .k2 = site});
    fn.write(1000 + s, old), fn.write(1000 + s + 1, who);
  }
  void invEnter(int rec) { fn.line = line(), wr(0, add({.op = ir::INVENTER, .a = rd(0), .k = rec})); }
  void invLeave(int rec) { fn.line = line(), add({.op = ir::INVLEAVE, .k = rec}); }
  // After a store from outside an object: x1 = vm->invObj (whose invariants must hold now), cleared; none: skip
  int invPendingBegin() {
    fn.line = line();
    // (right after a store straight to a slot of a class without invariants, vm->invObj is still 0: the check goes)
    int o = specStoreAt == seq && pass == 1 ? fn.konst(0) : add({.op = ir::VMLOAD, .k = EOFF + 32});
    wr(1, o);
    int skip = fn.branch({.sub = ir::C_NONZERO, .a = o});
    fn.blocks[fn.cur].cold = true;
    add({.op = ir::VMSTORE, .k = EOFF + 32});
    return skip;
  }
  void invPendingEnd(int j) { fn.label(std::array<int, 1>{j}); }
  // try: its record in ten frame slots, as tier 1 (they keep the slots the same); what the landing needs kept (ir.h)
  std::map<int, int> tryOrd;  // a record's first slot -> the try's ordinal (the same in both passes: one record each)
  std::vector<int> tryLimits;
  int tryN = 0;
  TryAt tryBegin() {
    TryAt t{F->depth};
    for (int i = 0; i < 10; i++) slot();
    int k = tryN++;
    tryOrd[t.r] = k;
    fn.line = line();
    for (int s = 0; s < t.r; s++)  // what the frame's locations hold now, for the landing
      if (int v = fn.read(1000 + s); v > 0) add({.op = ir::TSTORE, .a = v, .k = 1000 + s});
    int L = fn.newBlock(true, true);
    fn.blocks[L].landing = fn.blocks[L].cold = true, fn.landings.push_back(L);
    add({.op = ir::TRYBEGIN, .k = k, .k2 = L});
    tryLimits.push_back(fn.tryLimit), fn.tryLimit = std::max(fn.tryLimit, t.r);
    t.pc = L;
    return t;
  }
  void tryCatch(TryAt& t) {  // the body's end unlinks the record; the catch is the landing (x0: the value thrown)
    fn.line = line();
    add({.op = ir::TRYEND, .k = tryOrd.at(t.r)});
    t.done = fn.jumpFwd();
    fn.tryLimit = tryLimits.back(), tryLimits.pop_back();
    fn.cur = t.pc;
  }
  void tryEnd(TryAt& t) { fn.label(std::array<int, 1>{t.done}); }
};
