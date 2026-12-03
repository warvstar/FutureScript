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
    static const bool off = ::optSwitch("WIKA_OPT_NOINLINE");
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
  bool speculate = !::optSwitch("WIKA_OPT_NOSPEC");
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
  bool deoptOn = !::optSwitch("WIKA_OPT_NODEOPT");
  bool unspec = false;  // speculate is off for this tick alone
  bool numVal(int v) {
    v = fn.R(v);
    ir::Ins& i = fn.ins[v];
    return i.ty == ir::NUM && (i.op == ir::CONST || i.op == ir::FBIN || i.op == ir::FNEG || i.op == ir::FSQRT || i.op == ir::FFLOOR || i.op == ir::FROUND || i.op == ir::NUMOF || i.op == ir::I32NUM ||
                               i.op == ir::F32R || i.op == ir::FROMF32BITS || i.op == ir::VECLANE || i.op == ir::FMOD || i.op == ir::FOFI);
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
  CodeUnit* osrCode = nullptr;  // the code (tier2()), and each loop's way into it (Code::osrAt)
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
#elif __x86_64__
  // Homes as tier 1's (gen_x64.h): three registers (rbx, r12, r13: variables 19..21), then frame slots, numbers too,
  // so a loop's locals are where tier 1 keeps them and OSR can take its frame (Fun::loopSigs)
  int home() {
    if (F->nreg < 3 && !F->noRegs) return F->maxreg = std::max(F->maxreg, ++F->nreg), -F->nreg;
    return slot();
  }
  int fhome() { return home(); }
  int numHome() { return home(); }
  bool isFReg(int) { return false; }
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
  void stn(u32 r, int h) { unprove(h), fn.write(hv(h), provenNum(rd(r))); }  // (a number: checked first, as tier 1 relies on)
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
      int64_t count = fn.ins[n].k & ~(int64_t)LIT_FRESH;  // (k keeps LIT_FRESH, for the helper)
      if (fn.ins[n].op != ir::CONST || count > 64) no("a long list");
      ir::Ins c{.op = ir::COLLECT, .sub = (uint8_t)h, .k = fn.ins[n].k};  // (a map's n: pairs)
      for (int i = 0; i < (int)count * (h == H_MAP ? 2 : 1); i++) c.args.push_back(fn.read(1000 + window + i));
      window = -1;
      return wr(0, add(std::move(c)));
    }
    if (h != H_THROW && h != H_NUMCHK && h != H_ITER && h != H_YIELD) no("a helper");  // (H_YIELD: x0 is sent, x0 comes back)
    if (h == H_ITER) {
      fn.line = line();
      tick();  // (both passes: where a check of the list resumes, pass 2 then asking the helper)
      if (int et = bufType(indexEt) && !::optSwitch("WIKA_OPT_NODECLBUF") ? indexEt : 0) return iterBuf(et);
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
  // for x in xs, xs a var declared a buffer: its next number inline, the end past its length. That it is one of that
  // type is checked (it is: the checks keep memory safe), failing to pass 2 where pass 1 speculates (out of the loop),
  // else to the helper.
  void iterBuf(int et) {
    int c = rd(0), i = rd(1);
    bool spec = pass == 1 && speculate;
    std::vector<int> other;
    auto check = [&](ir::Ins b) { (spec ? targets[seq - 1] : other).push_back(fn.branch(b)); };
    check({.sub = ir::C_KIND, .a = c, .k = (int64_t)K::Buf});
    check({.sub = ir::C_BUFET, .a = c, .k = et});
    int n = add({.op = ir::BUFLEN, .ty = ir::ANY, .sub = 4, .a = c});
    int past = fn.branch({.sub = ir::C_INBOUNDS, .flags = 1, .a = i, .b = n});
    int base = add({.op = ir::BUFBASE, .a = c});
    fn.write(ITERV, add({.op = ir::ELEM, .ty = ir::NUM, .sub = (uint8_t)et, .flags = 1, .a = base, .b = i}));
    int done = fn.jumpFwd();
    fn.label(std::array<int, 1>{past});
    iterPast.push_back(fn.jumpFwd());  // (out of the loop: exitIfEnd)
    if (!other.empty()) {
      fn.label(other), fn.blocks[fn.cur].cold = true;
      fn.write(ITERV, add({.op = ir::HELPER, .sub = (uint8_t)H_ITER, .args = {c, i}}));
      fn.label(std::vector<int>{done, fn.jumpFwd()});
    } else fn.label(std::array<int, 1>{done});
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
  void traceTouch(uint64_t* mark) {  // wika test: *mark = mark (it ran), as tier 1
    fn.line = line();
    int m = add({.op = ir::CONST, .ty = ir::ANY, .k = (int64_t)(uintptr_t)mark});
    add({.op = ir::SETSLOT, .a = m, .b = m, .k = 0});
  }
  void hotCounter(void*, int, const std::vector<int>&) { no("a hot counter"); }
  void profIn(u32) { no("profile counters"); }  // (wika --profile turns tier 2 off)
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
    bool supported = true;
    Code k = lowerWasm(fn, interpMode ? &supported : nullptr);
    if (!supported) no("the Wasm interpreter does not support this body");
#elif __x86_64__
    Code k = lowerX64(fn);
#else
    Code k = lowerA64(fn);
#endif
    k.name = F->k.name, k.file = F->k.file, k.inl = inlSites;
    if (profilePass == PASS_WALL) optNotes(k);
    return k;
  }
  // wika perf (std/tools/perf.wika), from the wall pass: what this optimized code still does on its usual way (not its cold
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
  // % and the integer operators on numbers inline: % always (it never raises on numbers); & | ^ << >> where pass 1
  // speculates, each operand checked whole and an int64 and a shift's count 0..63, as raw
  // integers. -1: not here (a BIN, rt_binop's).
  int truncatedWord(int v) {
    const ir::Ins& value = fn.ins[fn.R(v)];
    if (value.op != ir::FOFI) return -1;
    int raw = fn.R(value.a);
    const ir::Ins& word = fn.ins[raw];
    return word.op == ir::IBIN && (word.sub == O_U32 || word.sub == O_I32) ? raw : -1;
  }
  int rawWhole(int v, int checkedKind = 0) {
    v = fn.R(v);
    if (fn.ins[v].op == ir::I32NUM) return fn.R(fn.ins[v].a);
    if (int word = truncatedWord(v); word >= 0) return word;
    if (const ir::Ins& c = fn.ins[v]; c.op == ir::CONST && isNum((V)c.k)) {
      double d = num((V)c.k);
      if (d == std::trunc(d) && std::fabs(d) < 9007199254740992.0) return add({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = (int64_t)d});
    }
    if (!checkedKind) targets[seq - 1].push_back(fn.branch({.sub = ir::C_WHOLE, .flags = 1, .a = v}));
    // A fixed-width operand has already passed its type check.
    return add({.op = ir::INTOF, .sub = (uint8_t)checkedKind, .flags = uint8_t(!checkedKind), .a = v});
  }
  int numOp(int op, int& a, int& b, bool& lnum, bool& rnum) {
    if ((op != O_MOD && op < O_BAND) || op >= O_U32) return -1;  // (a u32's or i32's: rt_binop, for now)
    bool spec = pass == 1 && speculate;
    if (spec) a = lnum ? a : guardNum(a), b = rnum ? b : guardNum(b), lnum = rnum = true;
    if (!lnum || !rnum) return -1;
    if (op == O_MOD) return add({.op = ir::FMOD, .ty = ir::NUM, .a = a, .b = b});
    if (!spec) return -1;
    int x = rawWhole(a), y = rawWhole(b);
    if (op == O_SHL || op == O_SHR) {
      const ir::Ins& c = fn.ins[fn.R(y)];
      if (!(c.op == ir::CONST && (uint64_t)c.k < 64))
        targets[seq - 1].push_back(fn.branch({.sub = ir::C_INBOUNDS, .flags = 1, .a = y, .b = add({.op = ir::CONST, .ty = ir::ANY, .k = 64})}));
    }
    return add({.op = ir::FOFI, .ty = ir::NUM, .a = add({.op = ir::IBIN, .sub = (uint8_t)op, .a = x, .b = y})});
  }
  // A u32's or i32's + - * & | ^ << >> (op | O_U32 or O_I32), where pass 1 speculates: on raw integers, the result's low
  // 32 bits. A side whose type isn't known is checked to be one (whole, in range); where that fails, pass 2's rt_binop
  // (which raises). / and %: rt_binop.
  // v (a number) rounded to the nearest f32: a constant's now; one rounded already as it is
  int f32Round(int v) {
    const ir::Ins& i = fn.ins[fn.R(v)];
    if (i.op == ir::FROUND) return v;
    if (i.op == ir::CONST && isNum((V)i.k)) return fn.konst(box((double)(float)num((V)i.k)));
    return add({.op = ir::FROUND, .ty = ir::NUM, .a = v});
  }
  // v, an f32 by its type (rounded where it was stored): an FROUND flagged so (no code but in Passes::f32Kinds, whose
  // singles it lets a loop's f32 phi be, its value from OSR's entry too)
  int f32Known(int v) {
    const ir::Ins& i = fn.ins[fn.R(v)];
    if (i.op == ir::FROUND || i.op == ir::CONST) return v;
    return add({.op = ir::FROUND, .ty = ir::NUM, .flags = 1, .a = v});
  }
  // A raw 64-bit integer constant (flags 2: never a value's bits, so lower_wasm.h doesn't take it for an object's)
  int rawK(int64_t k) { return add({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = k}); }
  // A u64's or i64's operator where pass 1 speculates: on raw integers, boxed after (H_WIDE; Passes::wideBoxes drops
  // the boxes a later use unboxes, and keeps loops' values raw); / and % by H_WDIV (raw too); a comparison a C_ICMP
  // (unsigned for a u64) giving true or false. A side the compiler knows is a u64 or i64 is a Wide (C_KIND checked: a
  // failure is pass 2), a u32 or i32 a whole number, a literal its bits; an untyped side a whole number in range (what
  // rt_binop converts; else pass 2, which converts it or raises).
  int wideOp(int op, int a, int b, bool lnum, bool rnum) {
    int base = op & 31;
    bool sign = kindSides & 4, shift = base == O_SHL || base == O_SHR, cmp = base >= O_EQ && base <= O_GE;
    if (!(pass == 1 && speculate) || base > O_SHR) return -1;
    auto side = [&](int v, bool wide, bool known, bool proven, bool count) -> int {
      v = fn.R(v);
      const ir::Ins& c = fn.ins[v];
      if (c.op == ir::CONST && c.ty != ir::NUM && !(c.flags & 2) && is((V)c.k, K::Wide)) {
        const Wide* w = (const Wide*)obj((V)c.k);
        return count || w->sign() == sign ? rawK((int64_t)w->v) : -1;
      }
      if (c.op == ir::CONST && isNum((V)c.k)) {
        double d = num((V)c.k);
        if (d != std::trunc(d)) return -1;
        if (count) return d >= 0 && d < 64 ? rawK((int64_t)d) : -1;
        if (sign) return d >= -9223372036854775808.0 && d < 9223372036854775808.0 ? rawK((int64_t)d) : -1;
        return d >= 0 && d < 18446744073709551616.0 ? rawK((int64_t)(uint64_t)d) : -1;
      }
      if (wide) {
        if (c.op == ir::HELPER && c.sub == H_WIDE) return c.args[0];
        targets[seq - 1].push_back(fn.branch({.sub = ir::C_KIND, .a = v, .k = (int64_t)K::Wide}));
        return add({.op = ir::WIDEV, .a = v});
      }
      int x = proven ? v : guardNum(v);
      if (known) return rawWhole(x);  // (a u32 or i32: whole, and in range by its type)
      // an untyped side, which rt_binop converts: a number, whole, in an i64's range (a u64's: 0 to 2^63); a count,
      // any whole number (mod 64); else pass 2, which converts it or raises
      if (!sign && !count) targets[seq - 1].push_back(fn.branch({.sub = ir::C_CMP, .flags = 3, .a = x, .b = fn.konst(box(0.0)), .k = O_GE}));
      return rawWhole(x);
    };
    // (a side that can't be taken is found before any code: the left's tried first only when the right's can be too)
    auto can = [&](int v, bool wide, bool known, bool count) {
      const ir::Ins& c = fn.ins[fn.R(v)];
      if (c.op == ir::CONST) {
        if (c.ty != ir::NUM && !(c.flags & 2) && is((V)c.k, K::Wide)) return count || ((const Wide*)obj((V)c.k))->sign() == sign;
        if (!isNum((V)c.k)) return false;
        double d = num((V)c.k);
        return d == std::trunc(d) && (count ? d >= 0 && d < 64 : sign ? d >= -9223372036854775808.0 && d < 9223372036854775808.0 : d >= 0 && d < 18446744073709551616.0);
      }
      return true;
    };
    bool lw = kindSides & 8, rw = kindSides & 16, lk = kindSides & 1, rk = kindSides & 2;
    if (shift && !lw) return -1;
    if (!can(a, lw, lk, false) || !can(b, rw, rk, shift)) return -1;
    int x = side(a, lw, lk, lnum, false), y = side(b, rw, rk, rnum, shift);
    if (shift) y = add({.op = ir::IBIN, .sub = O_BAND, .a = y, .b = rawK(63)});
    if (cmp) {  // true or false: a branch on the raw values, then a phi (an if's test of it: Passes::threadBranches)
      int yes = fn.konst(TRUE_), no = fn.konst(FALSE_);
      int e = fn.branch({.sub = ir::C_ICMP, .flags = uint8_t(sign ? 0 : 2), .a = x, .b = y, .k = base});
      int from = fn.cur, t = fn.jumpFwd();
      fn.label(std::array<int, 1>{e});
      int other = fn.cur, j = fn.label(std::array<int, 1>{t});
      (void)from, (void)other;
      return fn.make({.op = ir::PHI, .args = {fn.blocks[j].preds[0] == from ? yes : no, fn.blocks[j].preds[0] == from ? no : yes}}, j);
    }
    int r = base == O_DIV || base == O_MOD  // (a call, on the raw values: no box, and no division's edge cases per arch)
                ? add({.op = ir::HELPER, .sub = (uint8_t)H_WDIV, .args = {x, y, rawK(sign | (base == O_MOD) << 1)}})
                : add({.op = ir::IBIN, .sub = (uint8_t)base, .flags = uint8_t(base == O_SHR && !sign ? 2 : 0), .a = x, .b = y});
    return add({.op = ir::HELPER, .sub = (uint8_t)H_WIDE, .args = {r, rawK(sign)}});
  }
  // ---- vectors (docs/typing.md, step 4): where the compiler takes a value to be a vector (compile.h's vecSides and
  // vecHint), its components (numbers, each an f32) are computed on, and each result boxed (H_VEC2 .. H_VEC4);
  // Passes::vecBoxes keeps a loop's vector as its numbers. An operand's components are read behind a check of its
  // header (a failure resumes pass 2 here), so a wrong guess costs a deopt, not a wrong answer.
  static int vecBoxSize(const ir::Ins& c) { return ir::vecBoxSize(c); }
  int vecMake(const std::vector<int>& cs) { return add(ir::vecBox(cs)); }
  std::unordered_map<int, int> vecFields;  // a field read's value, of a field declared a vector of n: n
  int vecSize(int v) {  // a vector of n this code made or read from a field declared one: n, else 0
    v = fn.R(v);
    if (int n = vecBoxSize(fn.ins[v])) return n;
    auto it = vecFields.find(v);
    return it == vecFields.end() ? 0 : it->second;
  }
  bool vecCan(int v, int n) {  // (no code: whether vecComps can take v)
    const ir::Ins& c = fn.ins[fn.R(v)];
    if (vecBoxSize(c)) return vecBoxSize(c) == n;
    if (c.op == ir::CONST) return !(c.flags & 2) && c.ty != ir::NUM && isVecOf((V)c.k, n) && !as<Vec>((V)c.k)->half();
    return !numVal(v);
  }
  std::vector<int> vecComps(int v, int n) {  // v's components, v a vector of n (vecCan first)
    v = fn.R(v);
    const ir::Ins& c = fn.ins[v];
    if (vecBoxSize(c) == n) return std::vector<int>(c.args.begin(), c.args.end());
    std::vector<int> out;
    if (c.op == ir::CONST) {
      const Vec* x = as<Vec>((V)c.k);
      float k[F32_LANES];
      for (int i = 0; i < n; i++) k[i] = x->c[i];
      for (int i = 0; i < n; i++) out.push_back(fn.konst(box((double)k[i])));
      return out;
    }
    targets[seq - 1].push_back(fn.branch({.sub = ir::C_HDR, .a = v, .b = add({.op = ir::CONST, .ty = ir::ANY, .k = (int64_t)vecHeader(n)})}));
    int base = add({.op = ir::VECBASE, .a = v});
    for (int i = 0; i < n; i++) out.push_back(add({.op = ir::ELEM, .ty = ir::NUM, .sub = 'f', .flags = 1, .a = base, .b = rawK(i)}));
    return out;
  }
  int vecComp(int o, int l, int r) {  // a component of an elementwise op: in doubles, then rounded (rt.cpp's elementwise)
    int x = o == O_MOD ? add({.op = ir::FMOD, .ty = ir::NUM, .a = l, .b = r}) : add({.op = ir::FBIN, .ty = ir::NUM, .sub = (uint8_t)o, .a = l, .b = r});
    return f32Round(x);
  }
  int vecCompare(int op, int a, int b, int n) {
    std::vector<int> x = vecComps(a, n), y = vecComps(b, n);
    int same = fn.konst(boxb(op == O_EQ)), different = fn.konst(boxb(op == O_NE));
    a = fn.R(a), b = fn.R(b);
    if (a == b) return same;
    Jumps join, mismatch;
    if (!vecBoxSize(fn.ins[a]) || !vecBoxSize(fn.ins[b])) {
      // The runtime's identity check precedes component equality, including for a vector containing NaN.
      int compare = fn.branch({.sub = ir::C_ICMP, .a = a, .b = b, .k = O_EQ});
      join.push_back(fn.jumpFwd());
      fn.label(std::array<int, 1>{compare});
    }
    for (int k = 0; k < n; k++)
      mismatch.push_back(fn.branch({.sub = ir::C_CMP, .flags = 3, .a = x[k], .b = y[k], .k = O_EQ}));
    join.push_back(fn.jumpFwd());
    int unequal = fn.label(mismatch);
    join.push_back(fn.jumpFwd());
    int j = fn.label(join);
    std::vector<int> args;
    for (int pred : fn.blocks[j].preds) args.push_back(pred == unequal ? different : same);
    return fn.make({.op = ir::PHI, .args = std::move(args)}, j);
  }
  int vecOp(int op, int a, int b, bool lnum, bool rnum) {
    if (!(pass == 1 && speculate) || op > O_NE) return -1;
    int ln = vecSides & 15, rn = vecSides >> 4 & 15;
    if (!ln) ln = vecSize(a);
    if (!rn) rn = vecSize(b);
    if ((!ln && !rn) || (ln && rn && ln != rn)) return -1;
    int n = ln ? ln : rn;
    if (n == F32_LANES && op == O_MOD) return -1;
    if ((ln && !vecCan(a, n)) || (rn && !vecCan(b, n))) return -1;
    if (op == O_EQ || op == O_NE) return ln && rn ? vecCompare(op, a, b, n) : -1;
    std::vector<int> x, y;
    if (ln) x = vecComps(a, n); else a = lnum ? a : guardNum(a);
    if (rn) y = vecComps(b, n); else b = rnum ? b : guardNum(b);
    if (n == F32_LANES) {
      if (!ln) x.assign(n, f32Round(a));
      if (!rn) y.assign(n, f32Round(b));
      return vecMake(ir::packedFloats() ? fn.packedBinary(op, x, y) : vecScalarOp(op, x, y));
    }
    if (ln && rn && op <= O_DIV && ir::packedFloats()) return vecMake(fn.packedBinary(op, x, y));
    std::vector<int> r;
    for (int k = 0; k < n; k++) r.push_back(vecComp(op, ln ? x[k] : a, rn ? y[k] : b));
    return vecMake(r);
  }
  std::vector<int> vecScalarOp(int op, const std::vector<int>& x, const std::vector<int>& y) {
    std::vector<int> r;
    for (size_t k = 0; k < x.size(); ++k) r.push_back(vecComp(op, x[k], y[k]));
    return r;
  }
  std::vector<int> loadLanes(int buffer, int index) {
    auto check = [&](ir::Ins branch) { targets[seq - 1].push_back(fn.branch(branch)); };
    check({.sub = ir::C_BUFET, .a = buffer, .k = 'f'});
    int len = add({.op = ir::BUFLEN, .ty = ir::NUM, .a = buffer});
    check({.sub = ir::C_INBOUNDS, .a = index, .b = len});
    int at = add({.op = ir::INTOF, .a = index});
    int last = add({.op = ir::IADD, .a = at, .b = rawK(F32_LANES - 1)});
    int count = add({.op = ir::BUFLEN, .sub = 4, .a = buffer});
    check({.sub = ir::C_INBOUNDS, .flags = 1, .a = last, .b = count});
    int base = add({.op = ir::BUFBASE, .a = buffer});
    std::vector<int> lanes;
    if (ir::packedFloats()) {
      int offset = add({.op = ir::IBIN, .sub = O_MUL, .a = at, .b = rawK(4)});
      int lo = add({.op = ir::IADD, .a = base, .b = offset});
      int hi = add({.op = ir::IADD, .a = lo, .b = rawK(16)});
      for (int address : {lo, hi}) {
        int pack = add({.op = ir::FPACK, .ty = ir::V128, .sub = 4, .a = address});
        for (uint8_t lane = 0; lane < 4; ++lane) lanes.push_back(add({.op = ir::FLANE, .ty = ir::NUM, .sub = lane, .a = pack}));
      }
    } else {
      for (int k = 0; k < F32_LANES; ++k) {
        int i = k ? add({.op = ir::IADD, .a = at, .b = rawK(k)}) : at;
        lanes.push_back(add({.op = ir::ELEM, .ty = ir::NUM, .sub = 'f', .flags = 1, .a = base, .b = i}));
      }
    }
    return lanes;
  }
  static int swizzleAt(int sym, int* at) {  // v.x, v.zyx: the components' indices (compile.cpp's swizzleOf checked it)
    const std::string& s = symName(sym);
    const char* set = strchr("xyzw", s[0]) ? "xyzw" : "rgba";
    for (size_t k = 0; k < s.size(); k++) at[k] = int(strchr(set, s[k]) - set);
    return (int)s.size();
  }
  // vecNf(x, y, z), vec@fill(x, n), vec@put(v, f, op, e), vec@putAt(v, i, op, e) (vecHint): its components, boxed (the
  // caller ticked)
  bool vecCall(int base) {
    int what = vecHint >> 4, n = vecHint & 15;
    if (!what || what == VH_SWIZZLE || !(pass == 1 && speculate)) return false;
    int args = what == VH_MAKE ? n + 1 : what == VH_FILL ? (n == F32_LANES ? 2 : 3) : what == VH_LOAD ? 3 : 5;
    std::vector<int> a = slots(base, args);
    auto numArg = [&](int v) { return numVal(v) ? v : guardNum(v); };
    auto kOf = [&](int v, double& d) { const ir::Ins& c = fn.ins[fn.R(v)]; return c.op == ir::CONST && isNum((V)c.k) ? (d = num((V)c.k), true) : false; };
    std::vector<int> cs;
    if (what == VH_LOAD) cs = loadLanes(a[1], numArg(a[2]));
    else if (what == VH_MAKE || what == VH_FILL) {
      for (int k = 0; k < n; k++) cs.push_back(f32Round(numArg(a[what == VH_MAKE ? 1 + k : 1])));
    } else {
      double sym, mode, idx;
      if (!kOf(a[3], mode) || !vecCan(a[1], n)) return false;
      int op = vecUpdateOp((int)mode);
      int dest[4], count = 1, dynamic = -1;
      if (what == VH_SET) {
        if (!kOf(a[2], sym)) return false;
        count = swizzleAt((int)sym, dest);
        unsigned seen = 0;
        for (int j = 0; j < count; ++j) {
          unsigned bit = 1u << dest[j];
          if (seen & bit) return false;
          seen |= bit;
        }
      } else if (kOf(a[2], idx)) {
        if (idx != std::trunc(idx) || idx < 0 || idx >= n) return false;
        dest[0] = (int)idx;
      } else {
        dynamic = numArg(a[2]);
        auto fail = [&](ir::Ins guard) { targets[seq - 1].push_back(fn.branch(guard)); };
        fail({.sub = ir::C_INBOUNDS, .a = dynamic, .b = fn.konst(box((double)n))});
        fail({.sub = ir::C_WHOLE, .a = dynamic});
      }
      bool scalar = count == 1 || (op >= 0 && numVal(a[4]));
      if (!scalar && !vecCan(a[4], count)) return false;
      cs = vecComps(a[1], n);
      std::vector<int> rhs = scalar ? std::vector<int>(count, numArg(a[4])) : vecComps(a[4], count);
      if (dynamic >= 0) {
        for (int k = 0; k < n; ++k) {
          int old = cs[k];
          int miss = fn.branch({.sub = ir::C_CMP, .flags = 3, .a = dynamic, .b = fn.konst(box((double)k)), .k = O_EQ});
          int hit = fn.cur;
          int value = op < 0 ? f32Round(rhs[0]) : vecComp((int)op, old, rhs[0]);
          int done = fn.jumpFwd();
          fn.label(std::array<int, 1>{miss});
          int join = fn.label(std::array<int, 1>{done});
          std::vector<int> incoming;
          for (int pred : fn.blocks[join].preds) incoming.push_back(pred == hit ? value : old);
          cs[k] = fn.make({.op = ir::PHI, .ty = ir::NUM, .args = std::move(incoming)}, join);
        }
      } else {
        for (int j = 0; j < count; ++j) {
          int k = dest[j];
          cs[k] = op < 0 ? f32Round(rhs[j]) : vecComp((int)op, cs[k], rhs[j]);
        }
      }
    }
    return wr(0, vecMake(cs)), F->depth = base, afterCall(), true;  // (afterCall's tick: as pass 2's call has)
  }
  // Vector methods use the same f32 operation order as the runtime.
  bool vecMethodCall(int base, int sym) {
    int n = vecHint & 15, m = -1;
    if (vecHint >> 4 != VH_METHOD || !(pass == 1 && speculate)) return false;
    for (const char* nm : {"length", "dot", "distance", "normalize", "cross", "sum"}) { m++; if (sym == intern(nm)) break; }
    bool two = m == 1 || m == 2 || m == 4;
    std::vector<int> a = slots(base, two ? 2 : 1);
    if (n == VH_ANY) n = vecSize(a[0]);  // (a receiver of no known kind: one this code knows is a vector, or the call)
    if (!n || (m == 4 && n != 3) || !vecCan(a[0], n) || (two && !vecCan(a[1], n))) return false;
    std::vector<int> x = vecComps(a[0], n), y = two ? vecComps(a[1], n) : std::vector<int>{};
    auto f = [&](int o, int l, int r) { return vecComp(o, l, r); };
    auto root = [&](int v) { return f32Round(add({.op = ir::FSQRT, .ty = ir::NUM, .a = v})); };
    auto sum = [&](auto term) { int d = term(0); for (int k = 1; k < n; k++) d = f(O_ADD, d, term(k)); return d; };
    auto sq = [&](int k) { return f(O_MUL, x[k], x[k]); };
    int r;
    if (m == 5) r = sum([&](int k) { return x[k]; });
    else if (m == 0) r = root(sum(sq));
    else if (m == 1) r = sum([&](int k) { return f(O_MUL, x[k], y[k]); });
    else if (m == 2) r = root(sum([&](int k) { int e = f(O_SUB, x[k], y[k]); return f(O_MUL, e, e); }));
    else if (m == 3) {
      int l = root(sum(sq));
      std::vector<int> c;
      for (int k = 0; k < n; k++) c.push_back(f(O_DIV, x[k], l));
      r = vecMake(c);
    } else {
      auto t = [&](int i, int j) { return f(O_SUB, f(O_MUL, x[i], y[j]), f(O_MUL, x[j], y[i])); };
      r = vecMake({t(1, 2), t(2, 0), t(0, 1)});
    }
    return wr(0, r), F->depth = base, afterCall(), true;
  }
  int typedOp(int op, int a, int b, bool lnum, bool rnum) {
    if (op & O_F16) return add({.op = ir::HELPER, .sub = H_BINOP, .args = {a, b, rawK(op)}});
    if (op & O_W64) return wideOp(op, a, b, lnum, rnum);
    int base = op & 31;
    if ((op & O_F32) == O_F32) {
      if (!(pass == 1 && speculate)) return -1;
      auto side = [&](int v, bool num, bool f32) {  // (an f32's side: rounded already)
        v = num ? v : guardNum(v);
        return f32 ? f32Known(v) : f32Round(v);
      };
      int x = side(a, lnum, kindSides & 1), y = side(b, rnum, kindSides & 2);
      if (base >= O_EQ && base <= O_GE) return add({.op = ir::BIN, .sub = (uint8_t)base, .flags = 3, .a = x, .b = y});
      auto f = [&](int o, int l, int r) { return add({.op = ir::FBIN, .ty = ir::NUM, .sub = (uint8_t)o, .a = l, .b = r}); };
      if (base == O_MOD) {  // x - y * floor(x / y), each step an f32's (rt.cpp's f32Binop; floor's exact)
        int q = f32Round(f(O_DIV, x, y));
        int fl = add({.op = ir::FFLOOR, .ty = ir::NUM, .a = q});
        return f32Round(f(O_SUB, x, f32Round(f(O_MUL, y, fl))));
      }
      return f32Round(f(base, x, y));
    }
    bool sign = op & O_I32, shift = base == O_SHL || base == O_SHR;
    if (op < O_U32 || base == O_DIV || base == O_MOD || !(pass == 1 && speculate)) return -1;
    a = lnum ? a : guardNum(a), b = rnum ? b : guardNum(b);
    int kind = sign ? O_I32 : O_U32;
    int x = rawWhole(a, kindSides & 1 ? kind : 0);
    int y = rawWhole(b, !shift && (kindSides & 2) ? kind : 0);
    auto k = [&](int64_t c) { return add({.op = ir::CONST, .ty = ir::ANY, .k = c}); };
    auto inRange = [&](int v, bool known, bool count) {
      v = fn.R(v);
      const ir::Ins& c = fn.ins[v];
      bool isK = c.op == ir::CONST;
      int64_t lo = count || !sign ? 0 : -2147483648LL;
      if ((isK && c.k >= lo && c.k < lo + 4294967296LL) || (!isK && known)) return;
      int at = lo ? add({.op = ir::IBIN, .sub = O_ADD, .a = v, .b = k(-lo)}) : v;  // (unsigned: at < 2^32)
      targets[seq - 1].push_back(fn.branch({.sub = ir::C_INBOUNDS, .flags = 1, .a = at, .b = k(4294967296LL)}));
    };
    inRange(x, kindSides & 1, false), inRange(y, kindSides & 2, shift);
    if (shift) y = add({.op = ir::IBIN, .sub = O_BAND, .a = y, .b = k(31)});
    int r = add({.op = ir::IBIN, .sub = (uint8_t)base, .a = x, .b = y});
    r = add({.op = ir::IBIN, .sub = (uint8_t)(sign ? O_I32 : O_U32), .a = r, .b = r});
    return add({.op = ir::FOFI, .ty = ir::NUM, .a = r});
  }
  void binop(int op, bool lnum = false, bool rnum = false) {
    tick();
    uint8_t fed = arithFed(op);
    int a = rd(0), b = lit1();
    if (lnum) a = provenNum(a);
    if (rnum) b = provenNum(b);
    if (int r = vecOp(op, a, b, lnum, rnum); r >= 0) return wr(0, r);
    if (int r = typedOp(op, a, b, lnum, rnum); r >= 0) return wr(0, r);
    if (int r = numOp(op, a, b, lnum, rnum); r >= 0) return wr(0, r);
    if (int r = bufferVecOp(op, a, b, lnum, rnum, fed)) return wr(0, r);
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
  int bufferVecMake(const std::vector<int>& lanes) {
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
  int bufferVecOp(int op, int a, int b, bool lnum, bool rnum, uint8_t fed) {  // a op b on numbers, or 0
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
    return bufferVecMake(r);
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
    wr(0, bufferVecMake(l)), F->depth = base;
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
    return wr(0, l.size() == 1 ? l[0] : bufferVecMake(l)), true;
  }
  // v.x = e where tier 1's store only ever saw vectors (fieldSaw): checked to be an f32s that has it (a failure
  // resumes pass 2 here), and stored straight, rounded to an f32
  bool vecWrite(int64_t sym) {
    std::vector<int> at = swizzle(sym, 4);
    if (at.size() != 1) return false;  // (v.xy = w: the generic store)
    int o = rd(0), v = rd(2);
    fn.line = line();
    guard({.sub = ir::C_VEC, .flags = 3, .a = o, .k = at[0] + 1});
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
    return wr(0, l.size() == 1 ? l[0] : bufferVecMake(l)), true;
  }
  void neg(bool num) {
    tick();
    int a = rd(0);
    if (int n = vecSides & 15; n && pass == 1 && speculate && vecCan(a, n)) {  // -v: 0 - each, rounded (rt_binop's)
      std::vector<int> c = vecComps(a, n);
      for (int& x : c) x = f32Round(add({.op = ir::FBIN, .ty = ir::NUM, .sub = O_SUB, .a = fn.konst(box(0.0)), .b = x}));
      return wr(0, vecMake(c));
    }
    if (num) a = provenNum(a);
    if (!num && pass == 1 && speculate) a = guardNum(a), num = true;
    wr(0, add({.op = num ? ir::FNEG : ir::NEG, .ty = num ? ir::NUM : ir::ANY, .a = a}));
  }
  void notOp() { wr(0, add({.op = ir::NOT, .a = rd(0)})); }
  void sqrtNum() { wr(0, add({.op = ir::FSQRT, .ty = ir::NUM, .a = rd(0)})); }
  void floorNum() { wr(0, add({.op = ir::FFLOOR, .ty = ir::NUM, .a = rd(0)})); }
  void f32BitsNum() {
    int bits = add({.op = ir::F32BITS, .a = provenNum(rd(0))});
    wr(0, add({.op = ir::FOFI, .ty = ir::NUM, .a = bits}));
  }
  struct WordBits { u32 ones, possible; };
  // Low-word facts for the integer expressions we already lowered. An
  // unfamiliar value, or one beyond the analysis budget, has every bit possible.
  WordBits wordBits(int v, int& remaining) {
    if (remaining == 0 || v <= 0) return {0, UINT32_MAX};
    --remaining;
    const ir::Ins& i = fn.ins[fn.R(v)];
    if (i.op == ir::CONST && i.ty == ir::ANY) return {(u32)i.k, (u32)i.k};
    if (i.op != ir::IBIN) return {0, UINT32_MAX};
    if (i.sub == O_U32 || i.sub == O_I32) return wordBits(i.a, remaining);
    if (i.sub != O_BAND && i.sub != O_BOR && i.sub != O_SHL) return {0, UINT32_MAX};
    WordBits a = wordBits(i.a, remaining), b = wordBits(i.b, remaining);
    if (i.sub == O_BAND) return {a.ones & b.ones, a.possible & b.possible};
    if (i.sub == O_BOR) return {a.ones | b.ones, a.possible | b.possible};
    if (b.ones == b.possible && b.ones < 32) return {a.ones << b.ones, a.possible << b.ones};
    return {0, UINT32_MAX};
  }
  int f32FromWord() {
    int value = provenNum(rd(0));
    int bits = truncatedWord(value);
    if (bits < 0) bits = add({.op = ir::INTOF, .flags = 1, .a = value});
    int remaining = 64;
    if ((wordBits(bits, remaining).possible & 0x7f800000) != 0x7f800000) {
      wr(0, add({.op = ir::FROMF32BITS, .ty = ir::NUM, .a = bits}));
      return -1;
    }
    int magnitude = add({.op = ir::IBIN, .sub = O_BAND, .a = bits, .b = rawK(0x7fffffff)});
    // The builtin handles NaN payloads and their boxed representation.
    coldElse = true;
    Cond nan(fn.branch({.sub = ir::C_ICMP, .a = magnitude, .b = rawK(0x7f800000), .k = O_LE}));
    wr(0, add({.op = ir::FROMF32BITS, .ty = ir::NUM, .a = bits}));
    return elseBegin(nan, true);
  }
  void truncateSignedWord() {
    int input = provenNum(rd(0)), word = add({.op = ir::FTOI32, .a = input});
    wr(0, add({.op = ir::I32NUM, .ty = ir::NUM, .a = word, .b = input}));
  }
  Cond unsignedWordRange() {
    int v = provenNum(rd(0));
    // The runtime handles saturation, NaN and truncation to signed zero.
    coldElse = true;
    Cond outside(fn.branch({.sub = ir::C_CMP, .flags = 3, .a = v, .b = fn.konst(box(0.0)), .k = O_GT}));
    outside.push_back(fn.branch({.sub = ir::C_CMP, .flags = 3, .a = v,
                                 .b = fn.konst(box(4294967296.0)), .k = O_LT}));
    return outside;
  }
  void truncateUnsignedWord() {
    int v = add({.op = ir::INTOF, .flags = 1, .a = provenNum(rd(0))});
    int word = add({.op = ir::IBIN, .sub = O_U32, .a = v, .b = v});
    wr(0, add({.op = ir::FOFI, .ty = ir::NUM, .a = word}));
  }
  void fpAssign(int h, int op, bool rnum, bool lnum) {  // local h op= x1 (or the literal)
    tick();
    uint8_t fed = arithFed(op);
    int a = fn.read(hv(h)), b = lit1();
    if (lnum) a = provenNum(a);
    if (rnum) b = provenNum(b);
    if (int r = numOp(op, a, b, lnum, rnum); r >= 0) return fn.write(hv(h), r);
    if (int r = bufferVecOp(op, a, b, lnum, rnum, fed)) return fn.write(hv(h), r);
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
    if (op == O_EQ || op == O_NE)
      if (int v = vecOp(op, a, b, lnum, rnum); v >= 0) return one(fn.branch({.sub = ir::C_TRUTHY, .a = v}));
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
  // Where a loop is entered from tier 1's frame or pass 2 (OSR, re-entry): a local declared u32 or i32, checked once to
  // be one (whole, in range, not -0; a failure: pass 2 here), is given as that type's arithmetic gives it, so the
  // loop's phi of it is a raw integer (Passes::rangeFolds), the number made from it only where used; a u64's or i64's
  // Wide is unboxed and boxed again, so its phi is raw too (Passes::wideBoxes)
  void typedInts() {
    for (const auto& L : F->locals) {
      if (L.home < F->depth && pass == 1 && speculate) {  // a vector (declared, or vecNf(...) made it): unboxed here too
        uint64_t r = L.ty ? typeResolve(L.ty) : 0;
        int n = (r & 15) == TY_BUF && char(r >> 8) == 'f' && !(r & TY_OPT) ? int(r >> 16 & 255) : !L.ty ? L.vec : 0;
        if (((n >= 2 && n <= 4) || n == F32_LANES) && !::optSwitch("WIKA_OPT_NOVECBOX")) {
          int v = fn.read(hv(L.home));
          if (vecCan(v, n)) fn.write(hv(L.home), vecMake(vecComps(v, n)));
          continue;
        }
      }
      if (L.home >= F->depth || (L.ty & TY_OPT) || (L.ty & 15) != TY_EXT) continue;
      const TypeDesc* d = typeDesc(L.ty);
      if (d && (d->k == 'Q' || d->k == 'J')) {  // a u64 or i64: a Wide (checked), boxed again here, so it is raw after
        int v = fn.read(hv(L.home));
        targets[seq - 1].push_back(fn.branch({.sub = ir::C_KIND, .a = v, .k = (int64_t)K::Wide}));
        int x = add({.op = ir::WIDEV, .a = v});
        fn.write(hv(L.home), add({.op = ir::HELPER, .sub = (uint8_t)H_WIDE, .args = {x, rawK(d->k == 'J')}}));
        continue;
      }
      if (!d || (d->k != 'w' && d->k != 'j')) continue;
      bool i32 = d->k == 'j';
      int v = guardNum(fn.read(hv(L.home)));
      auto check = [&](ir::Ins b) { targets[seq - 1].push_back(fn.branch(b)); };
      check({.sub = ir::C_NEBITS, .a = v, .k = (int64_t)0x8000000000000000ull});
      check({.sub = ir::C_CMP, .flags = 3, .a = v, .b = fn.konst(box(i32 ? -2147483648.0 : 0.0)), .k = O_GE});
      check({.sub = ir::C_CMP, .flags = 3, .a = v, .b = fn.konst(box(i32 ? 2147483648.0 : 4294967296.0)), .k = O_LT});
      int x = rawWhole(v);
      x = add({.op = ir::IBIN, .sub = (uint8_t)(i32 ? O_I32 : O_U32), .a = x, .b = x});
      fn.write(hv(L.home), add({.op = ir::FOFI, .ty = ir::NUM, .a = x}));
    }
  }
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
      // (not a u64 or i64 local's: a Wide, which typedInts checks)
      std::set<int> wide;
      for (const auto& L : F->locals)
        if (L.home < F->depth && !(L.ty & TY_OPT) && (L.ty & 15) == TY_EXT)
          if (const TypeDesc* d = typeDesc(L.ty); d && (d->k == 'Q' || d->k == 'J')) wide.insert(L.home);
      for (int s = 0; s < F->depth && s + 128 < (int)F->facts.size(); s++)
        if ((F->facts[s + 128] || isFReg(s)) && !wide.count(s)) fn.write(1000 + s, guardNum(fn.read(1000 + s)));
#endif
      typedInts();
      in.push_back(fn.jumpFwd()), fn.label(in), osrIn = true;
    }
#if !__wasm__
    if (reentryOn && osrLoop >= 0 && !loopNest && !lp.tries && !lp.atomics && !lp.handles) {  // (an outermost loop: see reenter)
      if (pass == 1 && fn.blocks[fn.cur].live && !fn.blocks[fn.cur].ended) reentryJ[seq - 1] = fn.label(std::array<int, 0>{}, false), typedInts();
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
  bool reentryOn = !::optSwitch("WIKA_OPT_NOREENTRY");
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
  void callDirect(int base, int n, CodeUnit* stub) {  // (more than 8: lower_a64.h passes them in the window)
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
    if (!sym && !super && vecHint) {  // (its tick in both passes: pass 2 resumes at the same count)
      tick();
      if (vecCall(base)) return;
    }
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
    if (::optSwitch("WIKA_OPT_NOPOLY")) return cs;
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
    int swn = vecHint >> 4 == VH_SWIZZLE ? (vecHint & 15) == VH_ANY ? vecSize(rd(0)) : vecHint & 15 : 0;
    int at[4], k = swn ? swizzleAt((int)sym, at) : 0;
    for (int i = 0; i < k; i++) if (at[i] >= swn) swn = 0;  // (v.z of a vec2f: the field's error)
    if (!set && swn && pass == 1 && speculate && vecCan(rd(0), swn)) {  // v.x, v.xy
      std::vector<int> c = vecComps(rd(0), swn), r;
      for (int i = 0; i < k; i++) r.push_back(c[at[i]]);
      return wr(0, k == 1 ? r[0] : vecMake(r));
    }
    auto isF32 = [](const IC& c) { return (c.val >> 36 & 1) != 0; };  // an f32 field's store: the number rounded
    if (set && std::any_of(cs.begin(), cs.end(), isF32) && !std::all_of(cs.begin(), cs.end(), isF32)) cs.clear();  // (some f32, some not)
    auto vecOf = [](const IC& c) { return c.val >> 37 & 1 ? int(c.val >> 38 & 7) : 0; };
    if (set && !cs.empty() && std::any_of(cs.begin(), cs.end(), [&](const IC& c) { return vecOf(c) != vecOf(cs[0]); })) cs.clear();  // (vectors of one size, or none)
    if (!set && pass == 1 && vecField(sym)) return;
    if (fieldNever && (set ? vecWrite(sym) : vecRead(sym))) return;
    if (!cs.empty()) {
      auto fail = [&](ir::Ins b) { targets[seq - 1].push_back(fn.branch(b)); };
      int o = rd(0);
      int v = set ? rd(2) : -1;
      int vn = set && (cs[0].val >> 37 & 1) ? int(cs[0].val >> 38 & 7) : 0;  // a vector field's (rt_setf): a vector of vn
      if (set && vn) {
        if (vecSize(v) != vn) targets[seq - 1].push_back(fn.branch({.sub = ir::C_HDR, .a = v, .b = add({.op = ir::CONST, .ty = ir::ANY, .k = (int64_t)vecHeader(vn)})}));
      } else if (set && std::any_of(cs.begin(), cs.end(), [](const IC& c) { return c.val >> 32 & 1; })) v = guardNum(v);  // a number field
      if (set && std::any_of(cs.begin(), cs.end(), [](const IC& c) { return c.val >> 34 & 1; })) {  // a u32's or i32's: whole, in range
        bool i32 = false, u32 = false;  // (a site of both: what both take)
        for (const IC& c : cs) if (c.val >> 34 & 1) (c.val >> 35 & 1 ? i32 : u32) = true;
        fail({.sub = ir::C_WHOLE, .a = v});
        fail({.sub = ir::C_CMP, .flags = 3, .a = v, .b = fn.konst(box(u32 ? 0.0 : -2147483648.0)), .k = O_GE});
        fail({.sub = ir::C_CMP, .flags = 3, .a = v, .b = fn.konst(box(i32 ? 2147483648.0 : 4294967296.0)), .k = O_LT});
      }
      if (set && isF32(cs[0])) v = f32Round(v);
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
      if (!set) {
        auto size = [](const IC& c) {
          if (int n = vecSlot(c.key, (uint32_t)c.val)) return n;
          return int(c.val >> 32);  // the vector size observed when this cache entry was filled
        };
        int n = size(cs[0]);
        for (const IC& c : cs) if (size(c) != n) n = 0;
        if (n >= 2 && n <= 4) vecFields[fn.R(v)] = n;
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
  // A buffer indexed by a number (tier 1's cache saw only buffers of one type there): its number, behind checks that
  // it is one of that type and the index in range; a store of a number to f64s or f32s too
  static bool bufType(int et) { return et == 'd' || et == 'f' || et == 'i' || et == 'u' || et == 'b'; }
  int bufSite(bool set) {  // the element type, or 0 (the site's place in indexN: listSite, just before)
    size_t n = indexN - 1;
#if __wasm__
    return (void)set, (void)n, 0;
#else
    static const bool off = ::optSwitch("WIKA_OPT_NOBUF");
    if (off || pass != 1 || !speculate || !indexFeedback || n >= indexFeedback->size()) return 0;
    int ic = (*indexFeedback)[n];
    if (!ic || vm->ics[ic].key != 0) return 0;
    int et = int(vm->ics[ic].val >> 56);
    return bufType(et) && (!set || et == 'd' || et == 'f') ? et : 0;
#endif
  }
  // A var declared a buffer (every store to it checks that): its number inline with no feedback needed, in any pass
  // and on wasm too, behind checks of the index (and a store's value, and that the buffer isn't frozen); where one
  // fails, the generic INDEX on a cold way, whose result is a number too. Where pass 1 speculates, those fail to pass 2
  // (so they can leave loops).
  int declaredBuf(bool set, int& word) {
    int et = indexEt;
    if (!bufType(et) || ::optSwitch("WIKA_OPT_NODECLBUF")) return 0;
    if (!set || et == 'd' || et == 'f') return et;
    // Reuse the raw word from a fixed-width expression when the store cannot overflow.
    const ir::Ins& val = fn.ins[fn.R(rd(2))];
    if (val.op == ir::FOFI) {
      int raw = fn.R(val.a);
      const ir::Ins& bits = fn.ins[raw];
      if (et != 'b' && bits.op == ir::IBIN && bits.sub == (et == 'i' ? O_I32 : O_U32)) return word = raw, et;
    }
    if (val.op == ir::ELEM && (val.sub == et || val.sub == 'b'))
      return word = add({.op = ir::INTOF, .flags = 1, .a = fn.R(rd(2))}), et;
    if (val.op == ir::CONST && isNum((V)val.k)) {
      double d = num((V)val.k), lo = et == 'i' ? -2147483648.0 : 0.0;
      if (d >= lo && d < lo + (et == 'b' ? 256.0 : 4294967296.0) && d == std::trunc(d))
        return word = rawK((int64_t)d), et;
    }
    return pass == 1 && speculate ? et : 0;
  }
  void bufDeclared(bool set, int et, int word) {
    bool spec = pass == 1 && speculate;
    std::vector<int> cold;
    auto check = [&](ir::Ins b) { (spec ? targets[seq - 1] : cold).push_back(fn.branch(b)); };
    int l = rd(0), x = rd(1), v = set ? rd(2) : -1, x0 = x, v0 = v;
    auto num = [&](int a) {
      if (numVal(a)) return a;
      if (spec) return guardNum(a);
      return check({.sub = ir::C_ISNUM, .a = a}), add({.op = ir::NUMOF, .ty = ir::NUM, .a = a});
    };
    x = num(x);
    if (set && word < 0) v = num(v);
    // (it is one: these never fail, but keep memory safe if a reload ever changed what a var holds, and let BUFBASE
    // leave a loop; a store's: and not frozen)
    check({.sub = ir::C_KIND, .flags = set, .a = l, .k = (int64_t)K::Buf});
    check({.sub = ir::C_BUFET, .a = l, .k = et});
    if (set) check({.sub = ir::C_NOTXN});
    int base = add({.op = ir::BUFBASE, .a = l}), n = add({.op = ir::BUFLEN, .ty = ir::NUM, .a = l});
    check({.sub = ir::C_INBOUNDS, .a = x, .b = n});
    if (set && word < 0 && (et == 'i' || et == 'u' || et == 'b')) {
      check({.sub = ir::C_WHOLE, .a = v});
      word = add({.op = ir::INTOF, .a = v});
      int biased = et == 'i' ? add({.op = ir::IBIN, .sub = O_ADD, .a = word, .b = rawK(2147483648LL)}) : word;
      check({.sub = ir::C_INBOUNDS, .flags = 1, .a = biased, .b = rawK(et == 'b' ? 256 : 4294967296LL)});
    }
    if (set) add({.op = ir::SETELEM, .sub = (uint8_t)et, .a = base, .b = x, .args = {word < 0 ? v : word}});
    else fn.write(ELEMV, add({.op = ir::ELEM, .ty = ir::NUM, .sub = (uint8_t)et, .a = base, .b = x}));
    if (!cold.empty()) {
      int ok = fn.jumpFwd();
      fn.label(cold), fn.blocks[fn.cur].cold = true;
      ir::Ins i{.op = ir::INDEX, .sub = set, .a = l, .b = x0};
      if (set) i.args.push_back(v0);
      int r = add(std::move(i));
      if (!set) fn.write(ELEMV, add({.op = ir::NUMOF, .ty = ir::NUM, .flags = 1, .a = r}));  // (a buffer's: a number, or it raised)
      fn.label(std::vector<int>{ok, fn.jumpFwd()});
    }
    wr(0, set ? v0 : fn.read(ELEMV));
  }
  void index(bool set) {
    fn.line = line();
    tick();
    int list = listSite();
    if (!set && pass == 1 && speculate) {
      int value = rd(0), count = (vecHint >> 4) == VH_INDEX ? vecHint & 15 : vecSize(value);
      if (count && vecCan(value, count)) {
        int index = guardNum(rd(1));
        targets[seq - 1].push_back(fn.branch({.sub = ir::C_INBOUNDS, .a = index, .b = fn.konst(box((double)count))}));
        index = add({.op = ir::INTOF, .a = index});  // an index read truncates, as rt_geti does
        std::vector<int> parts = vecComps(value, count);
        Jumps found;
        for (int k = 0; k + 1 < count; ++k) {
          int next = fn.branch({.sub = ir::C_ICMP, .a = index, .b = rawK(k), .k = O_EQ});
          fn.write(ELEMV, parts[k]);
          found.push_back(fn.jumpFwd());
          fn.label(std::array<int, 1>{next});
        }
        fn.write(ELEMV, parts.back());
        fn.label(found);
        return wr(0, fn.read(ELEMV));
      }
    }
    int word = -1;
    if (int et = list || bufSite(set) ? 0 : declaredBuf(set, word)) return bufDeclared(set, et, word);
    if (int et = list ? 0 : bufSite(set)) {
      auto fail = [&](ir::Ins b) { targets[seq - 1].push_back(fn.branch(b)); };
      int l = rd(0), x = guardNum(rd(1)), v = set ? guardNum(rd(2)) : -1;
      fail({.sub = ir::C_KIND, .flags = set, .a = l, .k = (int64_t)K::Buf});  // (a store: and not frozen)
      fail({.sub = ir::C_BUFET, .a = l, .k = et});
      if (set) fail({.sub = ir::C_NOTXN});
      int base = add({.op = ir::BUFBASE, .a = l}), n = add({.op = ir::BUFLEN, .ty = ir::NUM, .a = l});
      fail({.sub = ir::C_INBOUNDS, .a = x, .b = n});
      if (set) return add({.op = ir::SETELEM, .sub = (uint8_t)et, .a = base, .b = x, .args = {v}}), wr(0, v);
      return wr(0, add({.op = ir::ELEM, .ty = ir::NUM, .sub = (uint8_t)et, .a = base, .b = x}));
    }
    if (int ic = list) {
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
  // x0 must have type t. A number the code proved needs no check. A u32 or i32 is checked inline, the helper (which
  // raises) only where that fails; past the check a number type's value is a number: later code needs no check of it.
  // A u64 or i64 (or an optional one, or f32?): the helper, which gives the value as it is stored (a Wide).
  void typeCheck(uint64_t t, int site, bool numFast) {
    fn.line = line();
    // A whole-number type's checks fail to pass 2 where pass 1 speculates: its tick first (both passes), before the
    // value is read, so pass 2's read meets what pass 1 had there
    char whole = wholeType(t);
    if (whole == 'w' || whole == 'j') tick();
    int v = rd(0);
    if (char w = wholeType(t); (w == 'Q' || w == 'J')) {  // a box this code made of that kind is one already
      const ir::Ins& c = fn.ins[fn.R(v)];
      if (c.op == ir::HELPER && c.sub == H_WIDE && fn.ins[fn.R(c.args[1])].k == (w == 'J')) return;
      if (c.op == ir::CONST && c.ty != ir::NUM && !(c.flags & 2) && is((V)c.k, K::Wide) && ((const Wide*)obj((V)c.k))->sign() == (w == 'J')) return;
    }
    auto arg = [&](int64_t c) { return add({.op = ir::CONST, .ty = ir::ANY, .k = c}); };
    if (uint64_t r = typeResolve(t); (r & 15) == TY_BUF && (r >> 16 & 255) && !(r & TY_OPT)) {
      int n = int(r >> 16 & 255);
      bool half = char(r >> 8) == 'h';
      if (!half && vecBoxSize(fn.ins[fn.R(v)]) == n) return;
      int other = fn.branch({.sub = ir::C_HDR, .a = v, .b = arg((int64_t)vecHeader(n, half))});
      int ok = fn.jumpFwd();
      fn.label(std::array<int, 1>{other}), fn.blocks[fn.cur].cold = true;
      wr(0, add({.op = ir::HELPER, .sub = (uint8_t)H_TYPECHK, .args = {v, arg((int64_t)t), arg(site)}}));
      fn.label(std::array<int, 2>{ok, fn.jumpFwd()});
      return;
    }
    if (convertingType(t) && !f32Type(t)) {
      return wr(0, add({.op = ir::HELPER, .sub = (uint8_t)H_TYPECHK, .args = {v, arg((int64_t)t), arg(site)}}));
    }
    if (f32Type(t)) {  // an f32: a number (the helper raises for anything else), rounded to the nearest f32
      if (numFast) v = provenNum(v);
      else if (!numVal(v)) add({.op = ir::TYPECHK, .flags = 1, .a = v, .k = (int64_t)t, .k2 = site}), v = add({.op = ir::NUMOF, .ty = ir::NUM, .flags = 1, .a = v});
      return wr(0, f32Round(v));
    }
    if (numFast && numVal(v)) return;
    if (ObjCheck c = objCheck(t); c.kind && (c.et < 0 || bufType(c.et))) {
      // a buffer of those numbers, or a list or map that passed this type before and keeps it (wika.h): inline, the
      // helper on a cold way for anything else (it raises, or takes a list or map that fits)
      std::vector<int> bad;
      if (c.cls) bad.push_back(fn.branch({.sub = ir::C_CLASS, .a = v, .k = (int64_t)c.cls}));
      else if (c.et >= 0) {
        bad.push_back(fn.branch({.sub = ir::C_KIND, .a = v, .k = (int64_t)K::Buf}));
        bad.push_back(fn.branch({.sub = ir::C_BUFET, .a = v, .k = c.et}));
      } else bad.push_back(fn.branch({.sub = ir::C_ETYPE, .a = v, .k = (int64_t)c.etype, .k2 = c.kind}));
      int ok = fn.jumpFwd();
      fn.label(bad), fn.blocks[fn.cur].cold = true;
      add({.op = ir::TYPECHK, .a = v, .k = (int64_t)t, .k2 = site});
      fn.label(std::vector<int>{ok, fn.jumpFwd()});
      return;
    }
    const TypeDesc* d = (t & 15) == TY_EXT && !(t & TY_OPT) ? typeDesc(t) : nullptr;
    char k = d && strchr("wj", d->k) ? d->k : 0;
    if (!k) {
      add({.op = ir::TYPECHK, .flags = numFast, .a = v, .k = (int64_t)t, .k2 = site});
      if (numFast) wr(0, add({.op = ir::NUMOF, .ty = ir::NUM, .flags = 1, .a = v}));  // (the helper returns only a number)
      return;
    }
    if (int c = fn.R(v); fn.ins[c].op == ir::CONST && typeAccepts(t, c ? (V)fn.ins[c].k : 0)) return;  // (a constant that fits)
    // Where pass 1 speculates, the checks fail to pass 2 (no call in the way: they can leave loops; one that keeps
    // failing gets code without speculating there); else the helper on a cold way. (The tick: above.)
    bool spec = pass == 1 && speculate;
    std::vector<int> bad;
    auto check = [&](ir::Ins b) { (spec ? targets[seq - 1] : bad).push_back(fn.branch(b)); };
    int n = v;
    if (!numVal(v)) check({.sub = ir::C_ISNUM, .a = v}), n = add({.op = ir::NUMOF, .ty = ir::NUM, .a = v});
    check({.sub = ir::C_WHOLE, .a = n});
    auto atLeast = [&](double x) { check({.sub = ir::C_CMP, .flags = 3, .a = n, .b = fn.konst(box(x)), .k = O_GE}); };
    auto below = [&](double x) { check({.sub = ir::C_CMP, .flags = 3, .a = n, .b = fn.konst(box(x)), .k = O_LT}); };
    if (k == 'w') atLeast(0), below(4294967296.0);
    else if (k == 'j') atLeast(-2147483648.0), below(2147483648.0);
    wr(0, n);
    if (bad.empty()) return;
    int ok = fn.jumpFwd();
    fn.label(bad), fn.blocks[fn.cur].cold = true;
    add({.op = ir::TYPECHK, .a = v, .k = (int64_t)t, .k2 = site});
    wr(0, add({.op = ir::NUMOF, .ty = ir::NUM, .flags = 1, .a = v}));
    fn.label(std::vector<int>{ok, fn.jumpFwd()});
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
