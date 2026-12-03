// arm64 code generator: the parser (compile.cpp) calls these to emit machine code directly.
// Registers: x0 holds the value being computed, x1/x2 the other operands; x19..x25 and d8..d15 hold locals;
// x26 = stack limit, x27 = the NaN tag, x28 = the VM block.
#pragma once
#include "compile.h"
using namespace a64;

struct Gen : CState {
  using Cond = Jumps;  // the branches taken when a condition is false
  static int fimm8(double v) {  // the 8-bit `fmov d, #imm` encoding of v, or -1: +-(16..31)/16 * 2^(-3..4)
    uint64_t b = std::bit_cast<uint64_t>(v), e = b >> 52 & 0x7ff;
    if ((b & 0xffffffffffff) || e < 0x3fc || e > 0x403) return -1;
    return int((b >> 63) << 7 | uint64_t(e < 0x400) << 6 | (e & 3) << 4 | (b >> 48 & 15));
  }

  // ---- emission ----
  int E(u32 i) {
    auto& c = F->k.c;
    if ((int)c.size() > F->label) {  // peephole, unless a branch may land between the two instructions
      u32 p = c.back();
      if ((p & 0xffe0ffe0) == mov(0, 0) && i == mov(p >> 16 & 31, p & 31)) return (int)c.size() - 1;  // mov a,b; mov b,a
      if ((p & 0xffc00000) == str(0, 0, 0) && i == (p | ldr(0, 0, 0))) return (int)c.size() - 1;  // str r,[m]; ldr r,[m]
    }
    auto& ln = F->k.lines;
    if (ln.empty() || ln.back().second != line()) ln.push_back({(int)F->k.c.size(), line()});
    return emitted++, c.push_back(i), (int)c.size() - 1;
  }
  int here() { return labels++, F->label = (int)F->k.c.size(); }  // a branch target: peepholes must not cross it
  // Which d-registers hold the same bits as x0 and x1, right here: arithmetic then reads its operands from the FP
  // registers instead of moving them over from x0/x1 (a move each way is several cycles on a loop-carried chain).
  // Valid only until the next instruction is emitted (or one is dropped) or a branch target is made.
  struct Mirror { long at = -1, labels = 0; int d[2] = {-1, -1}; } mirror;
  long labels = 0, emitted = 0;  // branch targets made, instructions emitted or dropped: in every function
  void beginFun() { mirror = {}; }
  Mirror mirrored() { return mirror.at == emitted && mirror.labels == labels ? mirror : Mirror{}; }
  int mir(u32 x) { return x < 2 ? mirrored().d[x] : -1; }
  void noteMirror(Mirror m) { m.at = emitted, m.labels = labels, mirror = m; }
  void patch(int at, int to = -1) {  // fix up a b / b.cond / cbz emitted at `at` to jump to `to` (default: here)
    u32& i = F->k.c[at];
    u32 d = u32((to < 0 ? here() : to) - at);
    i |= (i >> 26) == 5 ? d & 0x3ffffff : (d & 0x7ffff) << 5;
  }
  void helper(int h) { E(ldr(16, 28, HOFF(h))), E(blr(16)); }
  void imm(u32 r, V v) {
    if (v >= QNAN && v <= ABSENT) return (void)E(v == QNAN ? mov(r, 27) : addi(r, 27, u32(v - QNAN)));  // nil, false, true..
    bool first = true;
    for (u32 hw = 0; hw < 4; hw++)
      if (u32 part = (v >> (16 * hw)) & 0xffff) E(first ? movz(r, part, hw) : movk(r, part, hw)), first = false;
    if (first) E(movz(r, 0, 0));
  }
  void mv(u32 d, u32 s) {
    Mirror m = mirrored();
    E(mov(d, s));
    if (d < 2) m.d[d] = s < 2 ? m.d[s] : -1, noteMirror(m);
  }
  void addImm(u32 r, u32 k) { E(addi(r, r, k)); }  // r += k, as a raw integer
  void gmem(u32 r, int g, bool store = false) {  // ldr/str r, globals[g]; far slots go through x16
    u32 off = GOFF(g), base = 28;
    if (off >= 32760) E(addhi(16, 28, off >> 12)), base = 16, off &= 0xfff;
    E(store ? str(r, base, off) : ldr(r, base, off));
  }
  // right(): the left operand, kept while the right one is computed: in its slot, and when x0 mirrors a d-register,
  // in a scratch one too (d24 + nesting), read back from there if nothing between called out (which may clobber it:
  // the code between is scanned for bl and blr). So two numbers don't cross the GPRs and the stack on a loop's chain.
  // (Its store then isn't needed: a nop.)
  struct Saved { int s, d, st, at; };
  Saved saveLeft(int s) {
    int m = mir(0);
    if (m < 0 || F->fsaves == 8) return st(0, s), Saved{s, -1, 0, 0};
    int d = 24 + F->fsaves++;
    bool made = m == 0 && retarget(d);
    int at = (int)F->k.c.size();
    st(0, s);
    if (!made) E(fmovdd(d, m));
    return {s, d, at, (int)F->k.c.size()};
  }
  void loadLeft(Saved v) {
    if (v.d < 0) return ld(0, v.s);
    F->fsaves--;
    for (size_t i = v.at; i < F->k.c.size(); i++)
      if (u32 c = F->k.c[i]; (c & 0xfffffc1f) == 0xd63f0000 || (c & 0xfc000000) == 0x94000000) return ld(0, v.s);
    F->k.c[v.st] = NOP;
    Mirror m = mirrored();
    E(fmovxd(0, v.d)), m.d[0] = v.d, noteMirror(m);
  }
  void ld(u32 r, int s) { E(ldr(r, SP, s * 8)); }
  void st(u32 r, int s) { E(str(r, SP, s * 8)); }
  void addsp(u32 d, int s) {  // d = address of slot s
    u32 off = s * 8;
    if (off >> 12) E(addhi(d, SP, off >> 12)), E(addi(d, d, off & 0xfff));
    else E(addi(d, SP, off));
  }
  // Locals live in callee-saved x19..x25 while they last, then in slots.
  int home() {
    if (F->nreg < 7 && !F->noRegs) return F->maxreg = std::max(F->maxreg, ++F->nreg), -F->nreg;
    return slot();
  }
  // A local known to start as a number (or a range counter) may live in d8..d15 instead: home -(100 + d).
  // Arithmetic on it then stays in the FP unit, so `s += x` in a loop is one fadd on the loop-carried path.
  int fhome() {
    if (F->nfreg == 8 || F->noRegs) return home();
    F->maxfreg = std::max(F->maxfreg, F->nfreg + 1);
    return -(108 + F->nfreg++);
  }
  int numHome() { return home(); }
  void stn(u32 r, int h) { stl(r, h); }  // a value known to be a number  // a range loop's variable
  static bool isF(int h) { return h <= -100; }
  static u32 dOf(int h) { return u32(-h - 100); }
  static u32 regOf(int h) { return u32(18 - h); }
  void ldl(u32 r, int h) {  // (the other register keeps its mirror: `x * x + cx` stays on the FP side)
    Mirror m = mirrored();
    if (isF(h)) E(fmovxd(r, dOf(h)));
    else if (h >= 0) ld(r, h);
    else if (r != regOf(h)) E(mov(r, regOf(h)));
    if (r < 2) m.d[r] = isF(h) ? (int)dOf(h) : -1;
    noteMirror(m);
  }
  // A load that right() makes again after the right operand (see Compiler::right): drop it if it was the last
  // instruction emitted.
  void unload(u32 r, int h) {
    if (h < 0 && !isF(h) && r == regOf(h)) return;
    dropLast(isF(h) ? fmovxd(r, dOf(h)) : h >= 0 ? ldr(r, SP, h * 8) : mov(r, regOf(h)));
  }
  // When the last two instructions made d0 with an fadd/fsub/fmul/fdiv and copied it to x0 (and no branch lands
  // between): make them use d instead, so a store of the value into d needs no move on the chain
  bool retarget(u32 d) {
    auto& c = F->k.c;
    size_t n = c.size();
    if ((int)n <= F->label + 1 || n < 2 || c[n - 1] != fmovxd(0, 0)) return false;
    u32 a = c[n - 2], k = a & 0xffe0fc00;
    if ((a & 31) || (k != 0x1e600800 && k != 0x1e601800 && k != 0x1e602800 && k != 0x1e603800)) return false;
    c[n - 2] = a | d, c[n - 1] = fmovxd(0, d);
    return true;
  }
  bool dropLast(u32 i) {  // drop the last instruction emitted if it is i, and no branch lands after it
    auto& c = F->k.c;
    if ((int)c.size() <= F->label + 1 || c.back() != i) return false;
    c.pop_back(), emitted++;
    if (!F->k.lines.empty() && F->k.lines.back().first == (int)c.size()) F->k.lines.pop_back();
    return true;
  }
  void stl(u32 r, int h) {
    unprove(h);
    if (isF(h)) {
      Mirror m = mirrored();
      int s = mir(r);
      if (s == 0 && r == 0 && retarget(dOf(h))) m.d[1] = m.d[1] == 0 ? -1 : m.d[1];
      else if (s != (int)dOf(h)) E(s >= 0 ? fmovdd(dOf(h), s) : fmovdx(dOf(h), r));  // from the FP side when it has it
      for (int& d : m.d) if (d == (int)dOf(h)) d = -1;
      if (r < 2) m.d[r] = (int)dOf(h);
      noteMirror(m);
    } else if (h >= 0) st(r, h);
    else if (r != regOf(h)) E(mov(regOf(h), r));
  }
  void param(int i, int h) { i < 8 ? stl(i, h) : (E(ldr(9, 8, 8 * i)), stl(9, h)); }  // x8: the argument window
  u32 fload(int h, u32 d) { return isF(h) ? dOf(h) : (ldl(9, h), E(fmovdx(d, 9)), d); }  // the d-register holding h
  void falsy() { E(andnot1(9, 0)), E(cmp(9, 27)); }  // flags EQ <=> x0 is nil/false
  void poll() { E(ldrw(16, 28, 0)), E(cbzw(16) | 3 << 5), helper(H_POLL); }  // hot-reload safepoint
  // A step (fuel.cpp): every back-edge and function entry takes one from vm->fuel; below zero, rt_fuel raises.
  static constexpr u32 FUEL[] = {ldr(16, 28, FOFF), subsi(16, 16, 1), str(16, 28, FOFF), bcond(PL) | 3 << 5, ldr(16, 28, HOFF(H_FUEL)), blr(16)};
  void fuel() { for (u32 i : FUEL) E(i); }
  void ret() { if (F->init) ldl(0, F->selfHome); F->rets.push_back(E(B)), F->live = false; }

  // The prologue is prepended once the frame size and the callee-saved registers used are known:
  //   stp x29,x30 / mov x29,sp / sub sp / stp x19..x26 pairs below x29 / stack check (only if it calls)
  Code finish() {
    int end = (int)F->k.c.size();
    if (F->rets.empty() || F->rets.back() != end - 1 || F->label >= end) F->init ? ldl(0, F->selfHome) : (void)E(mov(0, 27));
    else F->k.c.pop_back(), F->rets.pop_back(), emitted++;  // ends in an unbranched-to `return`: fall into the epilogue
    for (int r : F->rets) patch(r);
    if (F->retTy) typeCheck(F->retTy, F->retSite, F->retTy == TY_NUM);  // the result, outside every try: see Fun::retTy
    if (F->exit) F->live = true, F->facts.reset(), F->exit();          // its spec's exit checks (they may use the frame)
    if (F->profHome >= 0) helper(H_PROFOUT);                            // wika --profile: off the shadow stack (x0: the result)
    if (F->maxd > 4000) fail("@limit function too large");
    if (F->noRegs) F->maxreg = 7, F->maxfreg = 8;
    int pairs = (F->maxreg + 1) / 2, fpairs = (F->maxfreg + 1) / 2;  // x19.. then d8.. pairs, just below x29
    u32 bytes = ((F->maxd * 8 + 15) & ~15) + 16 * (pairs + fpairs);
    if (F->effHome >= 0) ld(9, F->effHome), E(str(9, 28, EOFF)), ld(9, F->effHome + 1), E(strw(9, 28, EOFF + 16));  // the caller's effects
    for (int k = 0; k < pairs; k++) E(ldp_off(19 + 2 * k, 20 + 2 * k, 29, -16 * (k + 1)));
    for (int k = 0; k < fpairs; k++) E(ldpd(8 + 2 * k, 9 + 2 * k, 29, -16 * (pairs + k + 1)));
    E(addi(SP, 29, 0)), E(ldp_post(29, 30)), E(RET);
    std::vector<u32> pro{stp_pre(29, 30), addi(29, SP, 0)};
    if (bytes & 0xfff) pro.push_back(subi(SP, SP, bytes & 0xfff));
    if (bytes >> 12) pro.push_back(subhi(SP, SP, bytes >> 12));
    for (int k = 0; k < pairs; k++) pro.push_back(stp_off(19 + 2 * k, 20 + 2 * k, 29, -16 * (k + 1)));
    for (int k = 0; k < fpairs; k++) pro.push_back(stpd(8 + 2 * k, 9 + 2 * k, 29, -16 * (pairs + k + 1)));
    if (F->calls) pro.insert(pro.end(), {cmpsp(26), bcond(HS) | 3 << 5, ldr(16, 28, HOFF(H_STACK)), blr(16)});
    if (stepsOn) pro.insert(pro.end(), std::begin(FUEL), std::end(FUEL));
    for (size_t i = F->guard.size(); i-- > 0;) pro.insert(pro.begin(), {mvn(9, F->guard[i]), tstq(9), bcond(EQ)});  // not a number: deopt
    Code& k = F->k;
    int n = (int)pro.size();
    k.c.insert(k.c.begin(), pro.begin(), pro.end());
    for (auto& r : k.rel) r.first += n;
    for (auto& l : k.lines) l.first += n;
    for (auto& p : F->pollSites) p.first += n;
    k.lines.insert(k.lines.begin(), {0, k.lines.empty() ? prev.line : k.lines[0].second});
    if (!F->guard.empty()) {  // the deopt branch (to the tier-1 body) goes last; tierUp fills in its target
      for (size_t i = 0; i < F->guard.size(); i++) k.c[3 * i + 2] |= u32((k.c.size() - (3 * i + 2)) & 0x7ffff) << 5;
      k.c.push_back(B);
    }
    return std::move(k);
  }

  // ---- operators: x0 = left, x1 = right. Inline double fast path; everything else goes to rt_binop ----
  static constexpr u32 CC[] = {EQ, NE, MI, LS, GT, GE};  // O_EQ..O_GE after fcmp (false when unordered)
  // A number-literal right operand is not loaded into x1: the fast path materialises it straight into d1
  // (one fmov), and only the slow path boxes it into x1.
  u32 d1Right(int rd = -1) {  // the d-register holding the right operand: rd if x1 is mirrored there, else d1
    if (!hasLit && rd >= 0) return rd;
    int k = hasLit ? fimm8(lit) : -1;
    if (hasLit && k < 0 && lit != 0) imm(1, box(lit));
    E(k >= 0 ? fmovi(1, k) : fmovdx(1, hasLit && lit == 0 ? 31 : 1));  // 31: xzr, i.e. +0.0
    return 1;
  }
  // Branch to slow unless x0 and x1 are numbers; returns the d-registers holding them (from the FP registers
  // they mirror, when they do: see Mirror).
  std::pair<u32, u32> numCheck(Jumps& slow, bool lnum, bool rnum) {
    Mirror m = mirrored();
    for (u32 r = 0; r < 2; r++) if (!(r ? rnum : lnum)) E(mvn(9, r)), E(tstq(9)), slow.push_back(E(bcond(EQ)));
    int l = m.d[0], rd = hasLit ? -1 : m.d[1];
    if (lnum && rnum) {  // read from the d-registers they mirror, and nothing else reads them: their loads go
      if (rd >= 0) dropLast(fmovxd(1, rd));
      if (l >= 0) dropLast(fmovxd(0, l));
    }
    if (l < 0) l = rd == 0 ? 2 : 0, E(fmovdx(l, 0));
    return {(u32)l, d1Right(rd)};
  }
  void slowOp(const Jumps& slow, int op, int site = 0) {  // the rt_binop path, reached by the branches in slow
    for (int j : slow) patch(j);
    if (hasLit) imm(1, box(lit));
    imm(2, op | (uint64_t)site << O_SITE_SHIFT), helper(H_BINOP);  // (site: the cache its operands' shapes are noted at)
  }
  void binop(int op, bool lnum = false, bool rnum = false) {  // lnum/rnum: x0/x1 known to be numbers
    if (op >= O_BAND) return slowOp({}, op), (void)(hasLit = false);  // integer operators: in rt_binop
    Jumps slow;
    int done = -1;
    int site = arithSite(op, lnum, rnum);
    if (op != O_MOD) {
      auto [l, r] = numCheck(slow, lnum, rnum);
      if (op <= O_DIV) E(farith(op, 0, l, r)), E(fmovxd(0, 0));
      else E(fcmp(l, r)), E(addi(10, 27, 1)), E(cinc(0, 10, CC[op - O_EQ]));
      if (slow.n) done = E(B);
    }
    if (op == O_MOD || slow.n) slowOp(slow, op, site);
    if (done >= 0 && op <= O_DIV) E(fmovdx(0, 0));  // both ways in, d0 = x0
    if (done >= 0) patch(done);
    if (op <= O_DIV) noteMirror({.d = {0, -1}});
    hasLit = false;
  }
  void neg(bool num) {  // x0 = -x0: a negate when it is a number; else 0 - x0, in rt_binop (which raises)
    int d = mir(0), skip = num ? -1 : (E(mvn(9, 0)), E(tstq(9)), E(bcond(EQ)));
    if (d < 0) E(fmovdx(0, 0)), d = 0;
    E(fneg(0, d)), E(fmovxd(0, 0));
    if (skip >= 0) {
      int done = E(B);
      patch(skip), mv(1, 0), imm(0, 0), imm(2, O_SUB), helper(H_BINOP), E(fmovdx(0, 0)), patch(done);
    }
    noteMirror({.d = {0, -1}});
  }
  void notOp() { falsy(), E(addi(10, 27, 1)), E(cinc(0, 10, EQ)); }  // x0 = !x0
  int shortBegin(bool isAnd) { return falsy(), E(bcond(isAnd ? EQ : NE)); }  // && / ||: skip the right side
  void shortEnd(int j) { patch(j); }

  // ---- conditions and control flow ----
  Cond compareCond(int op, bool lnum, bool rnum) {  // `a < b {`: compare and branch, no boolean built
    Jumps no, slow;
    int site = arithSite(op, lnum, rnum);
    auto [l, r] = numCheck(slow, lnum, rnum);
    E(fcmp(l, r)), no.push_back(E(bcond(CC[op - O_EQ] ^ 1)));
    if (slow.n) {
      int yes = E(B);
      slowOp(slow, op, site), falsy(), no.push_back(E(bcond(EQ))), patch(yes);
    }
    return hasLit = false, no;
  }
  // && and || in a condition: a term's branches out join the ones before it; before the next group after ||, the
  // group so far branches to the body (patched where the condition ends) and its branches out land here
  void andBegin() {}
  void andEnd(Cond& no, Cond& t) {
    if (no.n + t.n > 12) {  // more than Jumps holds: the ones so far go through one branch
      int over = E(B), via = E(B);
      patch(over);
      for (int j : no) patch(j, via);
      no = {}, no.push_back(via);
    }
    for (int j : t) no.push_back(j);
  }
  void orBegin(Cond& no, Jumps& yes) {
    if (yes.n == 12) {
      int over = E(B), via = E(B);
      patch(over);
      for (int j : yes) patch(j, via);
      yes = {}, yes.push_back(via);
    }
    yes.push_back(E(B));
    for (int j : no) patch(j);
    no = {};
  }
  void orEnd() {}
  void condDone(Jumps& yes) { for (int j : yes) patch(j); }
  Cond numberCond() { Jumps no; E(mvn(9, 0)), E(tstq(9)), no.push_back(E(bcond(EQ))); return no; }  // x0 a number?
  void sqrtNum() {  // x0 = sqrt(x0), a number
    int d = mir(0);
    if (d < 0) E(fmovdx(0, 0)), d = 0;
    E(0x1e61c000 | u32(d) << 5), E(fmovxd(0, 0)), noteMirror({.d = {0, -1}});  // fsqrt d0, d
  }
  void floorNum() {
    int d = mir(0);
    if (d < 0) E(fmovdx(0, 0)), d = 0;
    E(frintm(0, d)), E(fmovxd(0, 0)), noteMirror({.d = {0, -1}});
  }
  Cond nonNilCond() { Jumps no; E(cmp(0, 27)), no.push_back(E(bcond(EQ))); return no; }
  Cond truthyCond() { Jumps no; falsy(), no.push_back(E(bcond(EQ))); return no; }
  void thenBegin(Cond&) {}
  int elseBegin(Cond& no, bool hasElse) {
    int e = hasElse ? E(B) : -1;
    for (int j : no) patch(j);
    return e;
  }
  void ifEnd(int e) { if (e >= 0) patch(e); }
  // A loop: top: [exit tests] body cont: step, safepoint, b top; exits and breaks land after it.
  void loopBegin(Loop& lp) { lp.top = here(); }
  void loopExit(Loop& lp, Cond& c) { for (int j : c) lp.exit.push_back(j); }
  void exitIfEnd(Loop& lp) { E(addi(9, 27, 3)), E(cmp(0, 9)), lp.exit.push_back(E(bcond(EQ))); }  // x0 == END
  void bodyBegin(Loop&) {}
  void contHere(Loop& lp) { lp.contAt = here(); }
  // A back-edge's safepoint, in tier 1, also takes the way into the optimized code (OSR) if the sampler put one at
  // vm->osr (tierUpSampled): its stub carries this frame over.
  void loopBack(Loop& lp) {
    if (stepsOn) fuel();
    if (F->profIters) imm(16, (V)(uintptr_t)F->profIters), E(movz(17, 1, 0)), E(0xF8200000 | 17 << 16 | 16 << 5 | 31);  // stadd x17, [x16]
    if (F->tier2 || lp.ord < 0 || !F->tries.empty()) return poll(), void(patch(E(B), lp.top));  // (a try's record is in the frame)
    E(ldrw(16, 28, 0)), E(cbzw(16) | 8 << 5), helper(H_POLL);
    F->pollSites.push_back({(u32)F->k.c.size(), lp.ord});
    E(addi(16, 28, OSROFF & 0xfff)), E(addhi(16, 16, OSROFF >> 12)), E(ldr(16, 16, 0)), E(cbzx(16) | 2 << 5), E(br(16));
    here(), patch(E(B), lp.top);
  }
  void loopEnd(Loop& lp) {
    for (int e : lp.exit) patch(e);
    for (int b : lp.brk) patch(b);
    for (int c : lp.cont) patch(c, lp.contAt);
  }
  void jump(Loop& lp, bool brk) { (brk ? lp.brk : lp.cont).push_back(E(B)); }
  void continueUnless(Loop& lp, Cond& c) { for (int j : c) lp.cont.push_back(j); }  // to the continue target if c is false
  void leaveTries(size_t k) { if (F->tries.size() > k) ld(9, F->tries[k]), E(str(9, 28, VM_HANDLER)); }  // unlink tries k..
  // try { } catch e { }: the record (prev, sp, fp, x26, handler pc, vm->txn, then the effect state: vm->allowed,
  // vm->hstack, vm->who with vm->budgets, vm->inv) lives in ten frame slots and is linked into vm->handler; a throw (or runtime error) unlinks
  // it, rolls back the transactions opened since, puts the effect state back, and jumps to the handler with x0 = the value.
  TryAt tryBegin() {
    if (!F->noRegs) fail("internal: try in a function not prepared for it");
    TryAt t{F->depth};
    for (int i = 0; i < 10; i++) slot();
    addsp(9, t.r), E(ldr(10, 28, VM_HANDLER)), E(str(10, 9, 0)), E(addi(10, SP, 0)), E(str(10, 9, 8));
    E(str(29, 9, 16)), E(str(26, 9, 24)), E(ldrw(10, 28, 4)), E(str(10, 9, 40));
    E(ldr(10, 28, EOFF)), E(str(10, 9, 48)), E(ldr(10, 28, EOFF + 8)), E(str(10, 9, 56)), E(ldr(10, 28, EOFF + 16)), E(str(10, 9, 64)), E(ldr(10, 28, EOFF + 24)), E(str(10, 9, 72));
    t.pc = E(ADR | 10);
    E(str(10, 9, 32)), E(str(9, 28, VM_HANDLER));
    return t;
  }
  void tryCatch(TryAt& t) { ld(9, t.r), E(str(9, 28, VM_HANDLER)), t.done = E(B), patch(t.pc); }  // unlink; the handler
  void tryEnd(TryAt& t) { patch(t.done); }
  // wika --profile (profile.cpp): the entry counts the call and pushes the function on the isolate's shadow stack, its
  // depth then kept for a catch here to cut the stack back to (x0: the value caught); finish() pops it.
  void profIn(u32 id) { F->profIters = profileIters(id), imm(0, (V)id), helper(H_PROFIN), st(0, F->profHome = slot()); }
  void profCatch() { if (F->profHome >= 0) E(mov(1, 0)), ld(0, F->profHome), helper(H_PROFTO); }
  void profLine(int line) { imm(0, (V)line), helper(H_PROFLINE); }  // the counts pass: a statement's line, for allocation sites
  // for x in a..b: the counter and end live in d8..d15 while free, so the loop-carried chain is one fadd
  void rangeTest(Loop& lp, int a, int b, int v) {
    u32 c = fload(a, 0);
    E(fcmp(c, fload(b, 1))), lp.exit.push_back(E(bcond(PL)));
    v < 0 ? (void)E(fmovxd(regOf(v), c)) : (E(fmovxd(0, c)), st(0, v));
  }
  void rangeStep(int a) {
    u32 c = fload(a, 0);
    E(FMOV1), E(farith(O_ADD, c, c, 1));
    if (!isF(a)) E(fmovxd(0, c)), stl(0, a);
  }
  bool isFReg(int h) { return isF(h); }
  void fpAssign(int h, int op, bool rnum, bool lnum) {  // local in d-register h op= x1 (lnum, rnum: known numbers)
    u32 d = dOf(h);
    int rd = mir(1);
    int site = arithSite(op, lnum, rnum);
    if (lnum && rnum) return (void)E(farith(op, d, d, d1Right(rd))), void(hasLit = false);
    Jumps slow;
    E(fmovxd(9, d)), E(mvn(9, 9)), E(tstq(9)), slow.push_back(E(bcond(EQ)));  // off the d -> d dependency chain
    if (!rnum) E(mvn(9, 1)), E(tstq(9)), slow.push_back(E(bcond(EQ)));
    E(farith(op, d, d, d1Right(rd)));
    int done = E(B);
    for (int j : slow) patch(j);
    E(fmovxd(0, d)), slowOp({}, op, site), E(fmovdx(d, 0)), patch(done);
    hasLit = false;
  }

  // ---- inline caches live in the VM block: r = its 4KB page (one instruction), lo = its offset there ----
  u32 icAt(u32 r, bool set = false) {
    u32 off = IOFF(cache(set));
    E(addhi(r, 28, off >> 12));
    return off & 0xfff;
  }
  Cond listCond() {  // x0 a list?
    Jumps no;
    isObject(no), E(ldrb(10, 9)), E(cmpwi(10, (u32)K::List)), no.push_back(E(bcond(NE)));
    return no;
  }
  void listLen() {  // x0 = the length of the list in x0 (listCond): its values' plus its bytes' (one is 0: List)
    E(andaddr(9, 0)), E(ldr(12, 9, LIST_V + 8)), E(ldr(13, 9, LIST_B + 8));
    if (!vecCount) E(ldr(11, 9, LIST_V)), E(sub(12, 12, 11)), E(lsri(12, 12, 3)), E(ldr(11, 9, LIST_B)), E(sub(13, 13, 11));
    E(addlsr(12, 12, 13, 0)), E(ucvtf(16, 12)), E(fmovxd(0, 16));
  }
  void isObject(Jumps& miss) { E(mvn(9, 0)), E(tstptr(9)), miss.push_back(E(bcond(NE))), E(andaddr(9, 0)); }  // x9 = address
  // list[i] (x0 = the list, x1 = the index; x2 = the value to store): inline when x0 is a list and 0 <= i < len,
  // which a NaN (any non-number) fails; a fraction truncates, as in rt_geti. A buffer of any type too (buffer.cpp).
  // Else, and for stores inside a transaction (which save the list or buffer first), the helper.
  void index(bool set) {
    Jumps miss;
    int ic = cache();  // its key is zeroed when the index isn't a list's fast path; a buffer's type goes in its val's top byte (the optimizing tier's feedback)
    F->indexSites.push_back(ic);
    auto missed = [&] { E(addhi(12, 28, IOFF(ic) >> 12)), E(str(31, 12, IOFF(ic) & 0xfff)); };
    isObject(miss);
    E(set ? ldrh(10, 9) : ldrb(10, 9)), E(cmpwi(10, (u32)K::List));  // a store: not typed
    int notList = E(bcond(NE));
    if (set) E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), miss.push_back(E(bcond(NE)));
    E(fmovdx(16, 1)), E(fcmpz(16)), miss.push_back(E(bcond(LT)));
    E(ldr(11, 9, LIST_V)), E(ldr(12, 9, LIST_V + 8));  // the elements; the end or the length
    if (!vecCount) E(sub(12, 12, 11)), E(lsri(12, 12, 3));
    E(ucvtf(17, 12));
    E(fcmp(16, 17));
    int notVals = E(bcond(PL));  // not below len (or unordered)
    E(fcvtzu(10, 16));
    if (set) E(strreg(2, 11, 10)), E(mov(0, 2));
    else E(ldrreg(0, 11, 10));
    int done = E(B);
    patch(notVals), bytesAt(set, miss, ic);
    int done2 = E(B);
    patch(notList), missed();
    // A buffer (a store: not FROZEN, a number): x10 = the index, below n (a dead handle's is 0); x11 = its numbers.
    E(cmpwi(10, (u32)K::Buf)), miss.push_back(E(bcond(NE)));
    if (set) E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), miss.push_back(E(bcond(NE)));
    if (set) E(mvn(12, 2)), E(tstq(12)), miss.push_back(E(bcond(EQ)));  // not a number
    E(fmovdx(16, 1)), E(fcmpz(16)), miss.push_back(E(bcond(LT)));
    E(ldr(12, 9, BUF_N)), E(ucvtf(17, 12)), E(fcmp(16, 17)), miss.push_back(E(bcond(PL)));
    E(fcvtzu(10, 16)), E(ldr(11, 9, BUF_P)), E(ldrbo(12, 9, BUF_ET));
    E(addhi(13, 28, IOFF(ic) >> 12)), E(0x39000000 | ((IOFF(ic) & 0xfff) + 15) << 10 | 13 << 5 | 12);  // strb: its cache's val's top byte = the type
    if (set) E(fmovdx(18, 2));
    // Each element type: a load widens to a double (an f32 NaN goes to the helper, which boxes it); a store of a whole
    // number type converts, and checks the conversion was exact and in range (else the helper raises).
    Jumps typeMiss, typeDone;
    for (char et : {'d', 'f', 'i', 'b', 'u'}) {
      E(cmpwi(12, (u32)et));
      int next = E(bcond(NE));
      switch (et) {
        case 'd':
          if (set) E(strreg(2, 11, 10)), E(mov(0, 2));
          else E(ldrreg(16, 11, 10)), E(fmovdx(16, 16)), E(fcmp(16, 16)), typeMiss.push_back(E(bcond(VS))), E(fmovxd(0, 16));
          break;
        case 'f':
          if (set) E(fcvtsd(18, 18)), E(strsreg(18, 11, 10)), E(mov(0, 2));
          else E(ldrsreg(16, 11, 10)), E(fcvtds(16, 16)), E(fcmp(16, 16)), typeMiss.push_back(E(bcond(VS))), E(fmovxd(0, 16));
          break;
        case 'i': case 'b':
          if (set) {
            E(fcvtzs(13, 18));
            if (et == 'i') E(cmpsxtw(13, 13)), typeMiss.push_back(E(bcond(NE)));
            else E(cmpi(13, 255)), typeMiss.push_back(E(bcond(HI)));
            E(scvtf(17, 13)), E(fcmp(18, 17)), typeMiss.push_back(E(bcond(NE)));  // a fraction, or out of range
            E(et == 'i' ? strwreg(13, 11, 10) : strbreg(13, 11, 10)), E(mov(0, 2));
          } else E(et == 'i' ? ldrswreg(13, 11, 10) : ldrbreg(13, 11, 10)), E(scvtf(17, 13)), E(fmovxd(0, 17));
          break;
        case 'u':
          if (set) {
            E(fcvtzu(13, 18)), E(lsri(14, 13, 32)), E(cmpi(14, 0)), typeMiss.push_back(E(bcond(NE)));
            E(ucvtf(17, 13)), E(fcmp(18, 17)), typeMiss.push_back(E(bcond(NE)));
            E(strwreg(13, 11, 10)), E(mov(0, 2));
          } else E(ldrwreg(13, 11, 10)), E(ucvtf(17, 13)), E(fmovxd(0, 17));
          break;
      }
      typeDone.push_back(E(B));
      patch(next);
    }
    for (int m : miss) patch(m);
    for (int m : typeMiss) patch(m);
    missed(), helper(set ? H_SETI : H_GETI), patch(done), patch(done2);
    for (int d : typeDone) patch(d);
  }
  // Element d16 (not below 0) of a list of bytes (List::bits: x9 its address; a list of values has none): x0 = it
  // (a store: = x2, if true or false). Its cache's val goes nonzero: the optimizing tier tries bytes first there.
  void bytesAt(bool set, Jumps& miss, int ic) {
    E(ldr(11, 9, LIST_B)), miss.push_back(E(cbzx(11)));
    E(addhi(12, 28, IOFF(ic) >> 12)), E(str(9, 12, (IOFF(ic) & 0xfff) + 8));
    E(ldr(12, 9, LIST_B + 8));
    if (!vecCount) E(sub(12, 12, 11));
    E(ucvtf(17, 12)), E(fcmp(16, 17)), miss.push_back(E(bcond(PL)));
    E(fcvtzu(10, 16));
    if (set) E(sub(12, 2, 27)), E(subi(12, 12, 1)), E(cmpi(12, 1)), miss.push_back(E(bcond(HI))), E(strbreg(12, 11, 10)), E(mov(0, 2));
    else E(ldrbreg(10, 11, 10)), E(addlsr(0, 27, 10, 0)), E(addi(0, 0, 1));
  }
  // x.push(v), x in slot base, v in x0: appended inline when x is an untyped list with spare capacity and no transaction
  // is open (l_push saves the list first); the result is x. Else the method call.
  void listPush(int base) {
    Jumps miss;
    ld(1, base), E(mvn(9, 1)), E(tstptr(9)), miss.push_back(E(bcond(NE))), E(andaddr(9, 1));
    E(ldrh(10, 9)), E(cmpwi(10, (u32)K::List)), miss.push_back(E(bcond(NE)));  // a list, not typed
    E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), miss.push_back(E(bcond(NE)));
    E(ldr(11, 9, LIST_V + 8)), E(ldr(12, 9, LIST_V + 16)), E(cmp(11, 12));
    int full = E(bcond(HS));  // full (or a list of bytes, whose values have no room)
    if (vecCount) E(ldr(12, 9, LIST_V)), E(strreg(0, 12, 11)), E(addi(11, 11, 1));
    else E(strpost(0, 11, 8));
    E(str(11, 9, LIST_V + 8)), E(mov(0, 1));
    int done = E(B);
    patch(full), pushByte(miss);
    int done2 = E(B);
    for (int m : miss) patch(m);
    st(0, slot()), callWindow(base, 1, S_push, false), patch(done), patch(done2);
  }
  // x0 (true or false) onto list x1 of bytes with room (List::bits; x9 its address): x0 = x1
  void pushByte(Jumps& miss) {
    E(ldr(11, 9, LIST_B + 8)), E(ldr(12, 9, LIST_B + 16)), E(cmp(11, 12)), miss.push_back(E(bcond(HS)));
    E(sub(12, 0, 27)), E(subi(12, 12, 1)), E(cmpi(12, 1)), miss.push_back(E(bcond(HI)));
    if (vecCount) E(ldr(10, 9, LIST_B)), E(strbreg(12, 10, 11));
    else E(strbreg(12, 11, 31));
    E(addi(11, 11, 1)), E(str(11, 9, LIST_B + 8)), E(mov(0, 1));
  }
  void field(int64_t sym, bool set) {  // x0 = object (x2 = value to store); result in x0
    Jumps miss;
    u32 ic = set ? 3 : 2, lo = icAt(ic, set);
    F->fieldSites.push_back({sym, lastIC, set});
    isObject(miss);
    E(ldr(10, 9, 0)), E(ldr(11, ic, lo)), E(cmp(10, 11)), miss.push_back(E(bcond(NE)));  // same class and slot count
    E(set ? ldr(11, ic, lo + 8) : ldrw(11, ic, lo + 8)), E(ldr(10, 9, INST_SLOTS));
    if (set) {  // bit 32 of the slot: a `num` field (rt_setf), so the value must be a number
      E(tbz32(11, 4)), E(mvn(12, 2)), E(tstq(12)), miss.push_back(E(bcond(EQ)));
      {  // bit 34: a u32's (bit 35: an i32's) whole and in range
        int nw = E(tbzhi(11, 34));
        E(fmovdx(16, 2)), E(fcvtzs(12, 16)), E(scvtf(17, 12)), E(fcmp(16, 17)), miss.push_back(E(bcond(NE)));
        int isU = E(tbzhi(11, 35));
        E(cmpsxtw(12, 12)), miss.push_back(E(bcond(NE)));
        int d = E(B);
        patch(isU), E(lsri(16, 12, 32)), miss.push_back(E(cbnzx(16)));
        patch(d), patch(nw);
      }
      {  // bit 36: an f32's, rounded to the nearest f32
        int nf = E(tbzhi(11, 36));
        E(fmovdx(16, 2)), E(fcvtsd(16, 16)), E(fcvtds(16, 16)), E(fmovxd(2, 16)), patch(nf);
      }
      E(tbz33(11, 2)), E(str(0, 28, EOFF + 32));  // bit 33: a store from outside to a class with invariants (vm->invObj)
      E(strregw(2, 10, 11)), E(mov(0, 2));
    }
    else E(ldrreg(10, 10, 11)), E(addi(12, 27, 4)), E(cmp(10, 12)), miss.push_back(E(bcond(EQ))), E(mov(0, 10));  // ABSENT: slow
    int done = E(B);
    for (int m : miss) patch(m);
    if (lo) E(addi(ic, ic, lo));
    imm(1, sym), helper(set ? H_SETF : H_GETF), patch(done);
  }
  // A method of a class with invariants: link its record (slots rec, rec + 1) into vm->inv; x0 = self, and then
  // whether this is an outside call. invLeave unlinks it.
  void invEnter(int rec) { addsp(1, rec), helper(H_INVENTER); }
  void invLeave(int rec) { ld(9, rec), E(str(9, 28, EOFF + 24)); }
  // After a store from outside an object: x1 = vm->invObj (rt_setf: the object, whose invariants must hold now), which
  // is cleared; nothing (0): jump to invPendingEnd.
  int invPendingBegin() { E(ldr(1, 28, EOFF + 32)); int j = E(cbzx(1)); E(str(31, 28, EOFF + 32)); return j; }
  void invPendingEnd(int j) { patch(j); }
  void typeCheck(uint64_t t, int site, bool numFast) {  // x0 must have type t (a number: no call when numFast)
    if (f32Type(t)) {  // an f32: a number (the helper raises for anything else), rounded to the nearest f32
      if (!numFast) {
        int skip = (E(mvn(9, 0)), E(tstq(9)), E(bcond(NE)));
        imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
        patch(skip);
      }
      int d = mir(0);
      if (d < 0) E(fmovdx(0, 0)), d = 0;
      E(fcvtsd(0, d)), E(fcvtds(0, 0)), E(fmovxd(0, 0)), noteMirror({.d = {0, -1}});
      return;
    }
    if (char k = wholeType(t); k == 'w' || k == 'j') {  // a u32 or i32: inline, the helper (which raises) where it fails
      E(mvn(9, 0)), E(tstq(9));
      int notNum = E(bcond(EQ));
      E(fmovdx(16, 0)), E(fcvtzs(9, 16)), E(scvtf(17, 9)), E(fcmp(16, 17));
      int frac = E(bcond(NE)), ok;
      if (k == 'w') E(lsri(10, 9, 32)), ok = E(cbzx(10));
      else E(cmpsxtw(9, 9)), ok = E(bcond(EQ));
      patch(notNum), patch(frac);
      imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
      return patch(ok);
    }
    if (ObjCheck c = objCheck(t); c.kind) {  // a buffer, a list or map that keeps its type: inline (wika.h)
      int notPtr, other, ok;
      E(mvn(9, 0)), E(tstptr(9)), notPtr = E(bcond(NE)), E(andaddr(9, 0));
      if (c.cls) E(ldrb(10, 9)), E(cmpwi(10, (u32)K::Inst)), other = E(bcond(NE)), E(ldr(10, 9, INST_CLS)), imm(11, (V)c.cls), E(cmp(10, 11));
      else if (c.et >= 0) E(ldrb(10, 9)), E(cmpwi(10, (u32)K::Buf)), other = E(bcond(NE)), E(ldrbo(10, 9, BUF_ET)), E(cmpwi(10, (u32)c.et));
      else E(ldrh(10, 9)), E(cmpwi(10, (u32)c.kind | 1 << 8)), other = E(bcond(NE)), E(ldr(10, 9, c.off)), imm(11, c.etype), E(cmp(10, 11));
      ok = E(bcond(EQ));
      patch(notPtr), patch(other);
      imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
      return patch(ok);
    }
    int skip = numFast ? (E(mvn(9, 0)), E(tstq(9)), E(bcond(NE))) : -1;
    imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
    if (skip >= 0) patch(skip);
  }
  // A function that declares effects: its caller must be allowed them (else rt_effect raises), and until it returns
  // only they are allowed. vm->allowed = (level + 1) << EFF_LEVEL | mask; vm->who = site. The old values go to two slots.
  void effectsIn(uint64_t mask, int site) {
    int s = F->effHome = slot();
    slot();
    E(ldr(9, 28, EOFF)), imm(10, mask), E(bicsz(10, 9));  // any declared effect not allowed?
    int ok = E(bcond(EQ));
    imm(0, (V)site), helper(H_EFFECT), patch(ok);
    st(9, s), E(ldrw(11, 28, EOFF + 16)), st(11, s + 1);
    E(lsri(11, 9, EFF_LEVEL)), E(addi(11, 11, 1)), E(orrlsl(10, 10, 11, EFF_LEVEL)), E(str(10, 28, EOFF));
    imm(11, (V)site), E(strw(11, 28, EOFF + 16));
  }
  void cloEnv() { ldl(9, F->cloHome), E(andaddr(9, 9)); }  // x9 = this closure object
  void capLoad(int i) { cloEnv(), E(ldr(0, 9, CLO_ENV + 8 * i)); }
  void capStore(int i) {  // inside a transaction, rt_capset saves the closure first
    cloEnv(), E(ldrw(16, 28, 4));
    int fast = E(cbzw(16));
    E(mov(1, 9)), E(movz(2, i, 0)), helper(H_CAPSET);
    int done = E(B);
    patch(fast), E(str(0, 9, CLO_ENV + 8 * i)), patch(done);
  }

  // ---- calls: arguments go to consecutive slots (the "window"); x0..x7 carry the first 8, x8 points at all ----
  void args(int base, int n) {  // x0..x7 = the first 8; x8 = the window, read only for parameters past the 8th
    if (n > 8) addsp(8, base);
    for (int i = 0; i < n && i < 8; i++) ld(i, base + i);
  }
  void callWindow(int base, int n, int sym, bool super) {  // window[0] = callee or receiver
    Jumps miss;
    int have = -1;
    if (sym && !super) {  // method call: inline cache on the receiver's class id
      u32 lo = icAt(4);
      F->callSites.push_back({sym, lastIC, false});
      ld(0, base), isObject(miss);
      E(ldrw(10, 9, 4)), E(ldrw(11, 4, lo + 4)), E(cmpw(10, 11)), miss.push_back(E(bcond(NE)));
      E(ldr(9, 4, lo + 8)), have = E(B);
      for (int m : miss) patch(m);
      if (lo) E(addi(4, 4, lo));
    } else imm(4, 0);
    addsp(0, base), imm(1, n), imm(2, sym);
    super ? gmem(3, global(F->cls).slot) : imm(3, 0);
    helper(H_PREP), E(mov(9, 0));
    if (have >= 0) patch(have);
    args(base, n + 1), E(blr(9)), F->depth = base, F->calls = true;
  }
  // C(args) for a top-level class C. Its inline cache holds the class value and its init's code (filled by
  // rt_prep, cleared on reload). On a hit the instance is allocated right here: bump the run of C's size
  // class (C keeps its header, run offset and cell size current), fill the slots with ABSENT, call init.
  void constructCall(int base, int n) {  // window[0] = the class
    Jumps miss;
    u32 lo = icAt(4);
    F->ctorSites.push_back(lastIC);  // (the optimizing tier's feedback)
    ld(0, base), E(ldr(9, 4, lo)), E(cmp(0, 9)), miss.push_back(E(bcond(NE)));
    E(andaddr(9, 0)), E(addi(17, 9, CLS_IHDR)), E(ldar(17, 17));  // x17: the header, first (see reshape)
    E(ldr(10, 9, CLS_IRUN));                                      // w10: run offset; x10 >> 32: cell size
    E(addxw(11, 28, 10)), E(ldp_off(12, 13, 11, 0));             // x12, x13 = run cur, end
    E(addlsr(14, 12, 10, 32)), E(cmp(14, 13)), miss.push_back(E(bcond(HI)));
    E(str(14, 11, 0)), E(addi(15, 12, 24));
    E(str(17, 12, 0)), E(stp_off(9, 15, 12, 8)), E(addi(16, 27, 4));  // header; cls, slots; x16 = ABSENT
    int fill = here();                                            // every slot, and any rounding slack after them
    E(strpost(16, 15, 8)), E(cmp(15, 14)), patch(E(bcond(LO)), fill);
    E(orrptr(0, 12)), st(0, base), E(ldr(9, 4, lo + 8));
    int have = E(B);
    for (int m : miss) patch(m);
    if (lo) E(addi(4, 4, lo));
    addsp(0, base), imm(1, n), imm(2, 0), imm(3, 0), helper(H_PREP), E(mov(9, 0));
    patch(have);
    args(base, n + 1), E(blr(9)), F->depth = base, F->calls = true;
  }
  void callDirect(int base, int n, CodeUnit* stub) {  // a known top-level fn: `bl` to its body (relinked on reload); last arg in x0
    if (n > 8) st(0, slot());
    else if (n > 1) E(mov(n - 1, 0));
    args(base, n > 8 ? n : n - 1), F->k.rel.push_back({here(), stub}), E(BL), F->depth = base, F->calls = true;
  }
  void closure(Fn* fn, int base, int n) {  // a closure of fn over the n values in slots base..
    int c = sizeClass(CLO_ENV + 8 * n), done = -1;
    if (c < NCLS && sizeClasses[c] < 4096) {  // allocate inline from the size class's run
      E(ldp_off(12, 13, 28, ROFF(c))), E(addi(14, 12, sizeClasses[c])), E(cmp(14, 13));
      int full = E(bcond(HI));
      E(str(14, 28, ROFF(c))), E(movz(10, (u32)K::Clo, 0)), E(str(10, 12, 0));
      imm(10, (V)fn), E(str(10, 12, 8)), imm(10, n), E(str(10, 12, 16));  // fn; n (and the padding after it)
      for (int i = 0; i < n; i++) ld(10, base + i), E(str(10, 12, CLO_ENV + 8 * i));
      E(orrptr(0, 12)), done = E(B), patch(full);
    }
    imm(0, box(fn)), imm(1, n), addsp(2, base), helper(H_CLOSURE), F->depth = base;
    if (done >= 0) patch(done);
  }
  // wika test --changed: a body sets its owner's mark (any nonzero word: here, the mark's own address) on entry.
  void traceTouch(uint64_t* mark) { imm(16, (V)(uintptr_t)mark), E(str(16, 16, 0)); }
  // Each function counts its calls; at HOT, rt_hot sees which arguments are numbers and calls tierUp.
  void hotCounter(void* tier, int first, const std::vector<int>& homes) {
    u32 lo = icAt(16);
    ((Tier*)tier)->hotIc = lastIC;
    u32 hot = hotCalls();
    E(ldr(17, 16, lo + 8)), E(addi(17, 17, 1)), E(str(17, 16, lo + 8)), E(cmpi(17, hot));
    int j = E(bcond(NE));
    for (int i = first; i < (int)homes.size() && i - first < 7; i++) ldl(1 + i - first, homes[i]);
    imm(0, (V)tier), helper(H_HOT), patch(j);
  }
};
