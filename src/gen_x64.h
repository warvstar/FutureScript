// x86_64 code generator: the parser (compile.cpp) calls these to emit machine code directly, as it does gen_a64.h's.
// Registers: the value being computed and the other operands are 0, 1, 2... (R[]: rdi, rsi, rdx, rcx, r8, r9, System
// V's argument registers, so a helper takes them where they are); rbx, r12, r13 hold locals; r14 = the NaN tag,
// r15 = the VM block; rax, r10, r11 are scratch, and r11 points at a call's window. A call returns in rax, which
// goes to rdi. Numbers are computed in xmm0 and xmm1 (no vector register is callee-saved: none holds a local).
// See docs/x86-64.md.
#pragma once
#include "compile.h"
#include <cmath>
#include "x64.h"
using namespace x64;

struct Gen : CState, Asm<Gen> {
  using Cond = Jumps;  // the branches taken when a condition is false
  static constexpr u32 R[6] = {RDI, RSI, RDX, RCX, R8, R9};
  static constexpr u32 LOC[3] = {RBX, R12, R13};
  static constexpr int NLOC = 3;

  // ---- emission ----
  std::vector<Word>& code() { return F->k.c; }
  void insBegin() {
    auto& ln = F->k.lines;
    if (ln.empty() || ln.back().second != line()) ln.push_back({(int)F->k.c.size(), line()});
  }
  void beginFun() {}
  int here() { return F->label = pos(); }  // a branch target
  void patch(int at, int to = -1) { rel(F->k.c.data() + at, (to < 0 ? here() : to) - at); }  // a branch ending at `at`
  void callHelper(int h) { call(mem(R15, HOFF(h))); }
  void helper(int h) { callHelper(h), mov(RDI, RAX); }
  void immP(u32 r, V v) {
    if (v == QNAN) return mov(r, R14);
    if (v > QNAN && v <= ABSENT) return lea(r, mem(R14, int32_t(v - QNAN)));  // false, true, ...
    if (v == 0) return alu(XOR, r, r, false);
    movi(r, v);
  }
  void imm(u32 r, V v) { immP(R[r], v); }
  void mv(u32 d, u32 s) { mov(R[d], R[s]); }
  void addImm(u32 r, u32 k) { alui(ADD, R[r], (int32_t)k); }  // r += k, as a raw integer
  void gmem(u32 r, int g, bool store = false) { store ? Asm::st(mem(R15, GOFF(g)), R[r]) : Asm::ld(R[r], mem(R15, GOFF(g))); }
  M slotM(int s) { return mem(RSP, 8 * s); }
  void ld(u32 r, int s) { Asm::ld(R[r], slotM(s)); }
  void st(u32 r, int s) { Asm::st(slotM(s), R[r]); }
  void addsp(u32 d, int s) { lea(R[d], slotM(s)); }
  struct Saved { int s, d, st, at; };  // (right(): the left operand, kept in its slot)
  Saved saveLeft(int s) { return st(0, s), Saved{s, -1, 0, 0}; }
  void loadLeft(Saved v) { ld(0, v.s); }
  // Locals live in callee-saved rbx, r12, r13 while they last, then in slots.
  int home() {
    if (F->nreg < NLOC && !F->noRegs) return F->maxreg = std::max(F->maxreg, ++F->nreg), -F->nreg;
    return slot();
  }
  int fhome() { return home(); }  // (no vector register keeps its value across a call: numbers are boxed like the rest)
  int numHome() { return home(); }
  void stn(u32 r, int h) { stl(r, h); }
  static bool isF(int) { return false; }
  bool isFReg(int) { return false; }
  static u32 regOf(int h) { return LOC[-h - 1]; }
  void ldlP(u32 r, int h) { h >= 0 ? Asm::ld(r, slotM(h)) : mov(r, regOf(h)); }
  void stlRaw(u32 r, int h) { h >= 0 ? Asm::st(slotM(h), r) : mov(regOf(h), r); }
  void ldl(u32 r, int h) { ldlP(R[r], h); }
  void stl(u32 r, int h) { unprove(h), stlRaw(R[r], h); }
  void unload(u32, int) {}
  void param(int i, int h) {
    if (i < ARG_REGS) return stl(i, h);
    Asm::ld(R10, mem(R11, 8 * i)), unprove(h), stlRaw(R10, h);  // r11: the argument window
  }
  void fpAssign(int, int, bool, bool) { fail("internal: no FP-register locals on x86_64"); }
  // Is r a number (not a boxed value)? Its bits outside QNAN's: jz goes where it isn't
  void numTest(u32 r, u32 t = RAX) { mov(t, r), notr(t), test(t, R14); }  // (t: a scratch register)
  int notNumber(u32 r, u32 t = RAX) { return numTest(r, t), jcc(E); }
  void falsy() { mov(RAX, RDI), alui(AND, RAX, -2), alu(CMP, RAX, R14); }  // ZF <=> rdi is nil or false
  void boolOf(Cc c) { setcc(c, RAX), movzx8(RAX, RAX), lea(RDI, mem(R14, RAX, 0, 1)); }  // rdi = c ? true : false
  void poll() {  // hot-reload safepoint
    alui(CMP, mem(R15, 0), 0, false);
    int skip = jcc(E);
    callHelper(H_POLL), patch(skip);
  }
  // A step (fuel.cpp): every back-edge and function entry takes one from vm->fuel; below zero, rt_fuel raises.
  template <class A> static void fuelIn(A& a) {
    a.alui(SUB, mem(R15, FOFF), 1);
    int skip = a.jcc(NS);
    a.call(mem(R15, HOFF(H_FUEL)));
    rel(a.out().data() + skip, a.pos() - skip);
  }
  void fuel() { fuelIn(*this); }
  void profIn(u32 id) { F->profIters = profileIters(id), imm(0, (V)id), helper(H_PROFIN), st(0, F->profHome = slot()); }
  void profCatch() { if (F->profHome >= 0) mv(1, 0), ld(0, F->profHome), helper(H_PROFTO); }
  void profLine(int line) { imm(0, (V)line), helper(H_PROFLINE); }
  void ret() { if (F->init) ldl(0, F->selfHome); F->rets.push_back(jmp()), F->live = false; }

  // The prologue is prepended once the frame size and the callee-saved registers used are known:
  //   [entry guards] push rbp / mov rbp, rsp / sub rsp / save rbx, r12, r13 below rbp / stack check (only if it calls)
  // padded to 4 bytes (so a direct call's rel32 stays 4-aligned). A guarded body ends in its deopt jump, 8-aligned.
  struct Pro : Asm<Pro> {
    std::vector<Word> c;
    std::vector<Word>& code() { return c; }
    void insBegin() {}
  };
  Code finish() {
    int end = pos();
    if (F->rets.empty() || F->rets.back() != end || F->label >= end) F->init ? ldl(0, F->selfHome) : mov(RDI, R14);
    else {  // ends in an unbranched-to `return`: fall into the epilogue
      F->k.c.resize(end - 5), F->rets.pop_back();
      if (!F->k.lines.empty() && F->k.lines.back().first >= pos()) F->k.lines.pop_back();
    }
    for (int r : F->rets) patch(r);
    if (F->retTy) typeCheck(F->retTy, F->retSite, F->retTy == TY_NUM);  // the result, outside every try: see Fun::retTy
    if (F->exit) F->live = true, F->facts.reset(), F->exit();          // its spec's exit checks (they may use the frame)
    if (F->profHome >= 0) helper(H_PROFOUT);
    if (F->maxd > 4000) fail("@limit function too large");
    if (F->noRegs) F->maxreg = NLOC;
    int saves = F->maxreg;
    int32_t bytes = ((F->maxd * 8 + 15) & ~15) + ((saves * 8 + 15) & ~15);
    if (F->effHome >= 0) {  // the caller's effects
      Asm::ld(RAX, slotM(F->effHome)), Asm::st(mem(R15, EOFF), RAX);
      Asm::ld(RAX, slotM(F->effHome + 1)), st32(mem(R15, EOFF + 16), RAX);
    }
    for (int k = 0; k < saves; k++) Asm::ld(LOC[k], mem(RBP, -8 * (k + 1)));
    mov(RAX, RDI), leave(), Asm::ret();
    Pro p;
    std::vector<int> guards;
    for (u32 g : F->guard) p.mov(RAX, R[g]), p.notr(RAX), p.test(RAX, R14), guards.push_back(p.jcc(E));  // not a number: deopt
    p.push(RBP), p.mov(RBP, RSP);
    if (bytes) p.alui(SUB, RSP, bytes);
    for (int k = 0; k < saves; k++) p.st(mem(RBP, -8 * (k + 1)), LOC[k]);
    if (F->calls) {
      p.alu(CMP, RSP, mem(R15, offsetof(VM, limit)));
      int ok = p.jcc(AE);
      p.call(mem(R15, HOFF(H_STACK)));
      rel(p.c.data() + ok, p.pos() - ok);
    }
    if (stepsOn) fuelIn(p);
    while (p.c.size() % 4) p.nop();
    Code& k = F->k;
    int n = (int)p.c.size();
    k.c.insert(k.c.begin(), p.c.begin(), p.c.end());
    for (auto& r : k.rel) r.first += n;
    for (auto& l : k.lines) l.first += n;
    for (auto& s : F->pollSites) s.first += n;
    k.lines.insert(k.lines.begin(), {0, k.lines.empty() ? prev.line : k.lines[0].second});
    if (!guards.empty()) {  // the deopt jump (to the tier-1 body) goes last; tierUp fills in its target
      while (k.c.size() % 8) k.c.push_back(0xcc);
      for (int g : guards) rel(k.c.data() + g, (int)k.c.size() - g);
      for (uint8_t x : {0xe9, 0, 0, 0, 0, 0xcc, 0xcc, 0xcc}) k.c.push_back(x);
    }
    return std::move(k);
  }

  // ---- operators: rdi = left, rsi = right. Inline double fast path; everything else goes to rt_binop ----
  // A number-literal right operand is not loaded into rsi: the fast path materialises it straight into xmm1, and only
  // the slow path boxes it into rsi.
  void rightX() {
    if (!hasLit) return movq(1, RSI);
    if (lit == 0 && !std::signbit(lit)) return xorpd(1, 1);
    movi(RAX, box(lit)), movq(1, RAX);
  }
  void numCheck(Jumps& slow, bool lnum, bool rnum) {  // to slow unless rdi and rsi are numbers; then xmm0, xmm1 hold them
    if (!lnum) slow.push_back(notNumber(RDI));
    if (!rnum && !hasLit) slow.push_back(notNumber(RSI));
    movq(0, RDI), rightX();
  }
  void slowOp(const Jumps& slow, int op) {  // the rt_binop path, reached by the branches in slow
    for (int j : slow) patch(j);
    if (hasLit) imm(1, box(lit));
    imm(2, op), helper(H_BINOP);
  }
  // ucomisd sets ZF, PF and CF as an unsigned compare would (all three: unordered, a NaN). Each comparison is made
  // so that a NaN makes it false: < and <= compare the other way round.
  Cc compare(int op) {
    bool swap = op == O_LT || op == O_LE;
    swap ? ucomisd(1, 0) : ucomisd(0, 1);
    return op == O_EQ ? E : op == O_NE ? NE : op == O_LT || op == O_GT ? A : AE;
  }
  static constexpr Sd ARITH[] = {ADDSD, SUBSD, MULSD, DIVSD};
  void binop(int op, bool lnum = false, bool rnum = false) {  // lnum/rnum: rdi/rsi known to be numbers
    if (op >= O_BAND) return slowOp({}, op), (void)(hasLit = false);  // integer operators: in rt_binop
    Jumps slow;
    int done = -1;
    if (op != O_MOD) {
      numCheck(slow, lnum, rnum);
      if (op <= O_DIV) sd(ARITH[op], 0, 1), movqx(RDI, 0);
      else {
        Cc c = compare(op);
        if (op == O_EQ) setcc(E, RAX), setcc(NP, RCX), and8(RAX, RCX), movzx8(RAX, RAX), lea(RDI, mem(R14, RAX, 0, 1));
        else if (op == O_NE) setcc(NE, RAX), setcc(P, RCX), or8(RAX, RCX), movzx8(RAX, RAX), lea(RDI, mem(R14, RAX, 0, 1));
        else boolOf(c);
      }
      if (slow.n) done = jmp();
    }
    if (op == O_MOD || slow.n) slowOp(slow, op);
    if (done >= 0) patch(done);
    hasLit = false;
  }
  void neg(bool num) {  // rdi = -rdi: its sign flipped when it is a number; else 0 - rdi, in rt_binop (which raises)
    int skip = num ? -1 : notNumber(RDI);
    btc(RDI, 63);
    if (skip >= 0) {
      int done = jmp();
      patch(skip), mv(1, 0), imm(0, 0), imm(2, O_SUB), helper(H_BINOP), patch(done);
    }
  }
  void notOp() { falsy(), boolOf(E); }  // rdi = !rdi
  int shortBegin(bool isAnd) { return falsy(), jcc(isAnd ? E : NE); }  // && / ||: skip the right side
  void shortEnd(int j) { patch(j); }

  // ---- conditions and control flow ----
  Cond compareCond(int op, bool lnum, bool rnum) {  // `a < b {`: compare and branch, no boolean built
    Jumps no, slow;
    numCheck(slow, lnum, rnum);
    Cc c = compare(op);
    if (op == O_EQ) no.push_back(jcc(NE)), no.push_back(jcc(P));
    else if (op == O_NE) {
      int unordered = jcc(P);  // (a NaN: they differ)
      no.push_back(jcc(E)), patch(unordered);
    } else no.push_back(jcc(Cc(c ^ 1)));
    if (slow.n) {
      int yes = jmp();
      slowOp(slow, op), falsy(), no.push_back(jcc(E)), patch(yes);
    }
    return hasLit = false, no;
  }
  // && and || in a condition: a term's branches out join the ones before it; before the next group after ||, the
  // group so far branches to the body (patched where the condition ends) and its branches out land here
  void andBegin() {}
  void andEnd(Cond& no, Cond& t) {
    if (no.n + t.n > 12) {  // more than Jumps holds: the ones so far go through one branch
      int over = jmp(), via = jmp();
      patch(over);
      for (int j : no) patch(j, via - 5);
      no = {}, no.push_back(via);
    }
    for (int j : t) no.push_back(j);
  }
  void orBegin(Cond& no, Jumps& yes) {
    if (yes.n == 12) {
      int over = jmp(), via = jmp();
      patch(over);
      for (int j : yes) patch(j, via - 5);
      yes = {}, yes.push_back(via);
    }
    yes.push_back(jmp());
    for (int j : no) patch(j);
    no = {};
  }
  void orEnd() {}
  void condDone(Jumps& yes) { for (int j : yes) patch(j); }
  Cond numberCond() { return Jumps(notNumber(RDI)); }  // rdi a number?
  void sqrtNum() { movq(0, RDI), sd(SQRTSD, 0, 0), movqx(RDI, 0); }  // rdi = sqrt(rdi), a number
  void floorNum() { movq(0, RDI), floorsd(0, 0), movqx(RDI, 0); }
  Cond nonNilCond() { alu(CMP, RDI, R14); return Jumps(jcc(E)); }
  Cond truthyCond() { falsy(); return Jumps(jcc(E)); }
  void thenBegin(Cond&) {}
  int elseBegin(Cond& no, bool hasElse) {
    int e = hasElse ? jmp() : -1;
    for (int j : no) patch(j);
    return e;
  }
  void ifEnd(int e) { if (e >= 0) patch(e); }
  // A loop: top: [exit tests] body cont: step, safepoint, jmp top; exits and breaks land after it.
  void loopBegin(Loop& lp) { lp.top = here(); }
  void loopExit(Loop& lp, Cond& c) { for (int j : c) lp.exit.push_back(j); }
  void exitIfEnd(Loop& lp) { lea(RAX, mem(R14, 3)), alu(CMP, RDI, RAX), lp.exit.push_back(jcc(E)); }  // rdi == END
  void bodyBegin(Loop&) {}
  void contHere(Loop& lp) { lp.contAt = here(); }
  // A back-edge's safepoint. In tier 1 the sampler's ticks are taken here too (rt_poll: its return address is the
  // loop's, pollSites), and the way into optimized code (OSR) if the sampler put one at vm->osr (tierUpSampled): its
  // stub carries this frame over (lower_x64.h osrStub).
  void loopBack(Loop& lp) {
    if (F->profIters) {
      immP(RAX, (V)(uintptr_t)F->profIters);
      b(0xf0);  // lock add qword ptr [rax], 1
      alui(ADD, mem(RAX, 0), 1);
    }
    if (stepsOn) fuel();
    if (F->tier2 || lp.ord < 0 || !F->tries.empty()) return poll(), void(patch(jmp(), lp.top));  // (a try's record is in the frame)
    alui(CMP, mem(R15, 0), 0, false);
    int skip = jcc(E);
    callHelper(H_POLL);
    F->pollSites.push_back({(u32)pos(), lp.ord});
    Asm::ld(RAX, mem(R15, OSROFF)), test(RAX, RAX);
    int none = jcc(E);
    jmp(RAX);
    patch(skip), patch(none), patch(jmp(), lp.top);
  }
  void loopEnd(Loop& lp) {
    for (int e : lp.exit) patch(e);
    for (int b : lp.brk) patch(b);
    for (int c : lp.cont) patch(c, lp.contAt);
  }
  void jump(Loop& lp, bool brk) { (brk ? lp.brk : lp.cont).push_back(jmp()); }
  void continueUnless(Loop& lp, Cond& c) { for (int j : c) lp.cont.push_back(j); }  // to the continue target if c is false
  void leaveTries(size_t k) { if (F->tries.size() > k) Asm::ld(RAX, slotM(F->tries[k])), Asm::st(mem(R15, VM_HANDLER), RAX); }  // unlink tries k..
  // try { } catch e { }: the record (prev, sp, fp, the stack limit, handler pc, vm->txn, then the effect state:
  // vm->allowed, vm->hstack, vm->who with vm->budgets, vm->inv) lives in ten frame slots and is linked into
  // vm->handler; a throw (or runtime error) unlinks it, rolls back the transactions opened since, puts the effect state
  // back, and jumps to the handler with rdi = the value (arch::enterHandler).
  TryAt tryBegin() {
    if (!F->noRegs) fail("internal: try in a function not prepared for it");
    TryAt t{F->depth};
    for (int i = 0; i < 10; i++) slot();
    lea(RAX, slotM(t.r));
    Asm::ld(R10, mem(R15, VM_HANDLER)), Asm::st(mem(RAX, 0), R10), Asm::st(mem(RAX, 8), RSP), Asm::st(mem(RAX, 16), RBP);
    Asm::ld(R10, mem(R15, offsetof(VM, limit))), Asm::st(mem(RAX, 24), R10);
    ld32(R10, mem(R15, offsetof(VM, txn))), Asm::st(mem(RAX, 40), R10);
    for (int i = 0; i < 4; i++) Asm::ld(R10, mem(R15, EOFF + 8 * i)), Asm::st(mem(RAX, 48 + 8 * i), R10);
    M handler = ripRel();
    lea(R10, handler), t.pc = pos();
    Asm::st(mem(RAX, 32), R10), Asm::st(mem(R15, VM_HANDLER), RAX);
    return t;
  }
  void tryCatch(TryAt& t) { Asm::ld(RAX, slotM(t.r)), Asm::st(mem(R15, VM_HANDLER), RAX), t.done = jmp(), patch(t.pc); }  // unlink; the handler
  void tryEnd(TryAt& t) { patch(t.done); }
  // for x in a..b: the counter is compared with the end, and stepped, as doubles
  void rangeTest(Loop& lp, int a, int b, int v) {
    ldlP(RAX, a), movq(0, RAX), ldlP(R10, b), movq(1, R10);
    ucomisd(1, 0), lp.exit.push_back(jcc(BE));  // not below the end (or a NaN)
    stlRaw(RAX, v);
  }
  void rangeStep(int a) {
    ldlP(RAX, a), movq(0, RAX), movi(RAX, box(1.0)), movq(1, RAX), sd(ADDSD, 0, 1), movqx(RDI, 0), stl(0, a);
  }

  // ---- inline caches live in the VM block: [r15 + IOFF(ic)] ----
  M icM(int ic, int off = 0) { return mem(R15, (int32_t)IOFF(ic) + off); }
  void isObject(Jumps& miss, u32 src = RDI) {  // rax = its address
    mov(RAX, src), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), miss.push_back(jcc(NE));
    addr(RAX, src);
  }
  Cond listCond() {  // rdi a list?
    Jumps no;
    isObject(no), ld8(R10, mem(RAX)), alui(CMP, R10, (int32_t)K::List, false), no.push_back(jcc(NE));
    return no;
  }
  void listLen() {  // rdi = the length of the list in rdi (listCond): its values' plus its bytes' (one is 0: List)
    addr(RAX, RDI), Asm::ld(R10, mem(RAX, LIST_V + 8)), Asm::ld(R11, mem(RAX, LIST_B + 8));
    if (!vecCount) alu(SUB, R10, mem(RAX, LIST_V)), shift(SHR, R10, 3), alu(SUB, R11, mem(RAX, LIST_B));
    alu(ADD, R10, R11), cvtsi2sd(0, R10), movqx(RDI, 0);
  }
  // The index in rsi, a number not below 0, as an integer in rcx; jumps to miss otherwise (a NaN: anything not a
  // number). xmm2 holds it as a double.
  void indexOf(Jumps& miss) {
    movq(2, RSI), xorpd(3, 3), ucomisd(2, 3), miss.push_back(jcc(B));  // below 0, or unordered
  }
  // rdi[rsi] (rdx: the value to store): inline when rdi is a list and 0 <= i < len, which a NaN (any non-number)
  // fails; a fraction truncates, as in rt_geti. A buffer of any type too (buffer.cpp). Else, and for stores inside a
  // transaction (which save the list or buffer first), the helper.
  void index(bool set) {
    Jumps miss;
    int ic = cache();  // its key is zeroed when the index isn't a list's fast path (the optimizing tier's feedback)
    F->indexSites.push_back(ic);
    auto missed = [&] { sti(icM(ic), 0); };
    isObject(miss);
    set ? ld16(R10, mem(RAX)) : ld8(R10, mem(RAX));
    alui(CMP, R10, (int32_t)K::List, false);  // a store: not typed
    int notList = jcc(NE);
    if (set) alui(CMP, mem(R15, offsetof(VM, txn)), 0, false), miss.push_back(jcc(NE));
    indexOf(miss);
    Asm::ld(R11, mem(RAX, LIST_V)), Asm::ld(R10, mem(RAX, LIST_V + 8));  // the elements; the end or the length
    if (!vecCount) alu(SUB, R10, R11), shift(SHR, R10, 3);
    cvtsi2sd(3, R10), ucomisd(3, 2);
    int notVals = jcc(BE);  // not below len
    cvttsd2si(RCX, 2);
    if (set) Asm::st(mem(R11, RCX, 3), RDX), mov(RDI, RDX);
    else Asm::ld(RDI, mem(R11, RCX, 3));
    int done = jmp();
    patch(notVals), bytesAt(set, miss, ic);
    int done2 = jmp();
    patch(notList), missed();
    // A buffer (a store: not FROZEN, a number): rcx = the index, below n (a dead handle's is 0); r11 = its numbers.
    alui(CMP, R10, (int32_t)K::Buf, false), miss.push_back(jcc(NE));
    if (set) alui(CMP, mem(R15, offsetof(VM, txn)), 0, false), miss.push_back(jcc(NE));
    if (set) miss.push_back(notNumber(RDX, R10));  // (rax: the buffer)
    indexOf(miss);
    Asm::ld(R10, mem(RAX, BUF_N)), cvtsi2sd(3, R10), ucomisd(3, 2), miss.push_back(jcc(BE));
    cvttsd2si(RCX, 2), Asm::ld(R11, mem(RAX, BUF_P)), ld8(R10, mem(RAX, BUF_ET));
    st8(icM(ic, 15), R10);  // its cache's val's top byte: the type (the optimizing tier's feedback)
    if (set) movq(4, RDX);
    // Each element type: a load widens to a double (an f32 NaN goes to the helper, which boxes it); a store of a whole
    // number type converts, and checks the conversion was exact and in range (else the helper raises).
    Jumps typeMiss, typeDone;
    for (char et : {'d', 'f', 'i', 'b', 'u'}) {
      alui(CMP, R10, et, false);
      int next = jcc(NE);
      switch (et) {
        case 'd':
          if (set) Asm::st(mem(R11, RCX, 3), RDX), mov(RDI, RDX);
          else movsd(0, mem(R11, RCX, 3)), ucomisd(0, 0), typeMiss.push_back(jcc(P)), movqx(RDI, 0);
          break;
        case 'f':
          if (set) cvtsd2ss(4, 4), movss(mem(R11, RCX, 2), 4), mov(RDI, RDX);
          else movss(0, mem(R11, RCX, 2)), cvtss2sd(0, 0), ucomisd(0, 0), typeMiss.push_back(jcc(P)), movqx(RDI, 0);
          break;
        case 'i': case 'b':
          if (set) {
            cvttsd2si(RAX, 4);  // (0x8000...: a NaN or out of range, which neither check below passes)
            if (et == 'i') movsxd(R10, RAX), alu(CMP, R10, RAX), typeMiss.push_back(jcc(NE));
            else alui(CMP, RAX, 255), typeMiss.push_back(jcc(A));
            cvtsi2sd(5, RAX), ucomisd(4, 5), typeMiss.push_back(jcc(NE)), typeMiss.push_back(jcc(P));  // a fraction
            et == 'i' ? st32(mem(R11, RCX, 2), RAX) : st8(mem(R11, RCX, 0), RAX);
            mov(RDI, RDX);
          } else {
            et == 'i' ? lds32(RAX, mem(R11, RCX, 2)) : ld8(RAX, mem(R11, RCX, 0));
            cvtsi2sd(0, RAX), movqx(RDI, 0);
          }
          break;
        case 'u':
          if (set) {
            cvttsd2si(RAX, 4), mov(R10, RAX), shift(SHR, R10, 32), typeMiss.push_back(jcc(NE));  // (negative: high bits)
            cvtsi2sd(5, RAX), ucomisd(4, 5), typeMiss.push_back(jcc(NE)), typeMiss.push_back(jcc(P));
            st32(mem(R11, RCX, 2), RAX), mov(RDI, RDX);
          } else ld32(RAX, mem(R11, RCX, 2)), cvtsi2sd(0, RAX), movqx(RDI, 0);
          break;
      }
      typeDone.push_back(jmp());
      patch(next);
    }
    for (int m : miss) patch(m);
    for (int m : typeMiss) patch(m);
    missed(), helper(set ? H_SETI : H_GETI), patch(done), patch(done2);
    for (int d : typeDone) patch(d);
  }
  void movsxd(u32 d, u32 s) { rr(0, 1, {0x63}, d, s); }
  // Element xmm2 (not below 0) of a list of bytes (List::bits: rax its address; a list of values has none): rdi = it
  // (a store: = rdx, if true or false). Its cache's val goes nonzero: the optimizing tier tries bytes first there.
  void bytesAt(bool set, Jumps& miss, int ic) {
    Asm::ld(R11, mem(RAX, LIST_B)), test(R11, R11), miss.push_back(jcc(E));
    Asm::st(icM(ic, 8), RAX);
    Asm::ld(R10, mem(RAX, LIST_B + 8));
    if (!vecCount) alu(SUB, R10, R11);
    cvtsi2sd(3, R10), ucomisd(3, 2), miss.push_back(jcc(BE));
    cvttsd2si(RCX, 2);
    if (set) {
      mov(R10, RDX), alu(SUB, R10, R14), alui(SUB, R10, 1), alui(CMP, R10, 1), miss.push_back(jcc(A));
      st8(mem(R11, RCX, 0), R10), mov(RDI, RDX);
    } else ld8(RAX, mem(R11, RCX, 0)), lea(RDI, mem(R14, RAX, 0, 1));
  }
  // x.push(v), x in slot base, v in rdi: appended inline when x is an untyped list with spare capacity and no
  // transaction is open (l_push saves the list first); the result is x. Else the method call.
  void listPush(int base) {
    Jumps miss;
    ld(1, base), isObject(miss, RSI);
    ld16(R10, mem(RAX)), alui(CMP, R10, (int32_t)K::List, false), miss.push_back(jcc(NE));  // a list, not typed
    alui(CMP, mem(R15, offsetof(VM, txn)), 0, false), miss.push_back(jcc(NE));
    Asm::ld(R10, mem(RAX, LIST_V + 8)), alu(CMP, R10, mem(RAX, LIST_V + 16));
    int full = jcc(AE);  // full (or a list of bytes, whose values have no room)
    if (vecCount) Asm::ld(R11, mem(RAX, LIST_V)), Asm::st(mem(R11, R10, 3), RDI), alui(ADD, R10, 1);
    else Asm::st(mem(R10), RDI), alui(ADD, R10, 8);
    Asm::st(mem(RAX, LIST_V + 8), R10), mov(RDI, RSI);
    int done = jmp();
    patch(full), pushByte(miss);
    int done2 = jmp();
    for (int m : miss) patch(m);
    st(0, slot()), callWindow(base, 1, S_push, false), patch(done), patch(done2);
  }
  // rdi (true or false) onto list rsi of bytes with room (List::bits; rax its address): rdi = rsi
  void pushByte(Jumps& miss) {
    Asm::ld(R10, mem(RAX, LIST_B + 8)), alu(CMP, R10, mem(RAX, LIST_B + 16)), miss.push_back(jcc(AE));
    mov(R11, RDI), alu(SUB, R11, R14), alui(SUB, R11, 1), alui(CMP, R11, 1), miss.push_back(jcc(A));
    if (vecCount) Asm::ld(RCX, mem(RAX, LIST_B)), st8(mem(RCX, R10, 0), R11);
    else st8(mem(R10), R11);
    alui(ADD, R10, 1), Asm::st(mem(RAX, LIST_B + 8), R10), mov(RDI, RSI);
  }
  void field(int64_t sym, bool set) {  // rdi = object (rdx = value to store); result in rdi
    Jumps miss;
    int ic = cache(set);
    F->fieldSites.push_back({sym, lastIC, set});
    isObject(miss);
    Asm::ld(R10, mem(RAX)), alu(CMP, R10, icM(ic)), miss.push_back(jcc(NE));  // same class and slot count
    if (set) Asm::ld(R11, icM(ic, 8));
    else ld32(R11, icM(ic, 8));
    Asm::ld(R10, mem(RAX, INST_SLOTS));
    if (set) {  // bit 32 of the slot: a `num` field (rt_setf), so the value must be a number
      bt(R11, 32);
      int any = jcc(AE);
      miss.push_back(notNumber(RDX)), patch(any);
      {  // bit 34: a u32's (bit 35: an i32's) whole and in range
        bt(R11, 34);
        int nw = jcc(AE);
        movq(0, RDX), cvttsd2si(RCX, 0), xorpd(1, 1), cvtsi2sd(1, RCX), ucomisd(0, 1), miss.push_back(jcc(NE)), miss.push_back(jcc(P));
        bt(R11, 35);
        int isU = jcc(AE);
        mov(RAX, RCX), shift(SHL, RAX, 32), shift(SAR, RAX, 32), alu(CMP, RAX, RCX), miss.push_back(jcc(NE));
        int d = jmp();
        patch(isU), mov(RAX, RCX), shift(SHR, RAX, 32), test(RAX, RAX), miss.push_back(jcc(NE));
        patch(d), patch(nw);
      }
      bt(R11, 36);  // an f32's, rounded to the nearest f32
      int nf = jcc(AE);
      movq(0, RDX), cvtsd2ss(0, 0), cvtss2sd(0, 0), movqx(RDX, 0), patch(nf);
      bt(R11, 33);  // a store from outside to a class with invariants (vm->invObj)
      int own = jcc(AE);
      Asm::st(mem(R15, EOFF + 32), RDI), patch(own);
      mov32(R11, R11), Asm::st(mem(R10, R11, 3), RDX), mov(RDI, RDX);
    } else {
      Asm::ld(R10, mem(R10, R11, 3)), lea(RAX, mem(R14, 4)), alu(CMP, R10, RAX), miss.push_back(jcc(E));  // ABSENT: slow
      mov(RDI, R10);
    }
    int done = jmp();
    for (int m : miss) patch(m);
    lea(set ? RCX : RDX, icM(ic)), imm(1, sym), helper(set ? H_SETF : H_GETF), patch(done);
  }
  // A method of a class with invariants: link its record (slots rec, rec + 1) into vm->inv; rdi = self, and then
  // whether this is an outside call. invLeave unlinks it.
  void invEnter(int rec) { addsp(1, rec), helper(H_INVENTER); }
  void invLeave(int rec) { Asm::ld(RAX, slotM(rec)), Asm::st(mem(R15, EOFF + 24), RAX); }
  // After a store from outside an object: rsi = vm->invObj (rt_setf: the object, whose invariants must hold now),
  // which is cleared; nothing (0): jump to invPendingEnd.
  int invPendingBegin() {
    Asm::ld(RSI, mem(R15, EOFF + 32)), test(RSI, RSI);
    int j = jcc(E);
    sti(mem(R15, EOFF + 32), 0);
    return j;
  }
  void invPendingEnd(int j) { patch(j); }
  void typeCheck(uint64_t t, int site, bool numFast) {  // rdi must have type t (a number: no call when numFast)
    if (f32Type(t)) {  // an f32: a number (the helper raises for anything else), rounded to the nearest f32
      if (!numFast) {
        int skip = (numTest(RDI), jcc(NE));
        imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
        patch(skip);
      }
      movq(0, RDI), cvtsd2ss(0, 0), cvtss2sd(0, 0), movqx(RDI, 0);
      return;
    }
    if (char k = wholeType(t); k == 'w' || k == 'j') {  // a u32 or i32: inline, the helper (which raises) where it fails
      numTest(RDI);
      int notNum = jcc(E);
      movq(0, RDI), cvttsd2si(RAX, 0), xorpd(1, 1), cvtsi2sd(1, RAX), ucomisd(0, 1);
      int frac = jcc(NE), nan = jcc(P);
      mov(R10, RAX);
      if (k == 'w') shift(SHR, R10, 32), test(R10, R10);
      else shift(SHL, R10, 32), shift(SAR, R10, 32), alu(CMP, R10, RAX);
      int ok = jcc(E);
      patch(notNum), patch(frac), patch(nan);
      imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
      return patch(ok);
    }
    if (ObjCheck c = objCheck(t); c.kind) {  // a buffer, a list or map that keeps its type: inline (wika.h)
      mov(RAX, RDI), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false);
      int notPtr = jcc(NE), other;
      addr(RAX, RDI);
      if (c.cls) ld8(R10, mem(RAX)), alui(CMP, R10, (int32_t)K::Inst, false), other = jcc(NE), Asm::ld(R10, mem(RAX, INST_CLS)), immP(R11, (V)c.cls), alu(CMP, R10, R11);
      else if (c.et >= 0) ld8(R10, mem(RAX)), alui(CMP, R10, (int32_t)K::Buf, false), other = jcc(NE), ld8(R10, mem(RAX, BUF_ET)), alui(CMP, R10, c.et, false);
      else ld16(R10, mem(RAX)), alui(CMP, R10, c.kind | 1 << 8, false), other = jcc(NE), immP(R10, c.etype), alu(CMP, R10, mem(RAX, c.off));
      int ok = jcc(E);
      patch(notPtr), patch(other);
      imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
      return patch(ok);
    }
    int skip = numFast ? (numTest(RDI), jcc(NE)) : -1;
    imm(1, t), imm(2, (V)site), helper(H_TYPECHK);
    if (skip >= 0) patch(skip);
  }
  // A function that declares effects: its caller must be allowed them (else rt_effect raises), and until it returns
  // only they are allowed. vm->allowed = (level + 1) << EFF_LEVEL | mask; vm->who = site. The old values go to two slots.
  void effectsIn(uint64_t mask, int site) {
    int s = F->effHome = slot();
    slot();
    movi(R10, mask), Asm::ld(RAX, mem(R15, EOFF)), notr(RAX), test(RAX, R10);  // any declared effect not allowed?
    int ok = jcc(E);
    imm(0, (V)site), helper(H_EFFECT), patch(ok);
    Asm::ld(RAX, mem(R15, EOFF)), Asm::st(slotM(s), RAX), ld32(R11, mem(R15, EOFF + 16)), Asm::st(slotM(s + 1), R11);
    movi(R10, mask), shift(SHR, RAX, EFF_LEVEL), alui(ADD, RAX, 1), shift(SHL, RAX, EFF_LEVEL), alu(OR, RAX, R10);
    Asm::st(mem(R15, EOFF), RAX);
    movi(R11, (V)site), st32(mem(R15, EOFF + 16), R11);
  }
  void cloEnv() { ldlP(RAX, F->cloHome), addr(RAX, RAX); }  // rax = this closure object
  void capLoad(int i) { cloEnv(), Asm::ld(RDI, mem(RAX, CLO_ENV + 8 * i)); }
  void capStore(int i) {  // inside a transaction, rt_capset saves the closure first
    cloEnv(), alui(CMP, mem(R15, offsetof(VM, txn)), 0, false);
    int fast = jcc(E);
    mov(RSI, RAX), movi(RDX, (u32)i), helper(H_CAPSET);
    int done = jmp();
    patch(fast), Asm::st(mem(RAX, CLO_ENV + 8 * i), RDI), patch(done);
  }

  // ---- calls: arguments go to consecutive slots (the "window"); R[] carry the first 6, r11 points at all ----
  void args(int base, int n) {  // R[] = the first 6; r11 = the window, read only for parameters past the 6th
    if (n > ARG_REGS) lea(R11, slotM(base));
    for (int i = 0; i < n && i < ARG_REGS; i++) ld(i, base + i);
  }
  void callWindow(int base, int n, int sym, bool super) {  // window[0] = callee or receiver
    Jumps miss;
    int have = -1;
    if (sym && !super) {  // method call: inline cache on the receiver's class id
      int ic = cache();
      F->callSites.push_back({sym, lastIC, false});
      ld(0, base), isObject(miss);
      ld32(R10, mem(RAX, 4)), alu(CMP, R10, icM(ic, 4), false), miss.push_back(jcc(NE));
      Asm::ld(RAX, icM(ic, 8)), have = jmp();
      for (int m : miss) patch(m);
      lea(R8, icM(ic));
    } else imm(4, 0);
    addsp(0, base), imm(1, n), imm(2, sym);
    super ? gmem(3, global(F->cls).slot) : imm(3, 0);
    callHelper(H_PREP);
    if (have >= 0) patch(have);
    args(base, n + 1), call(RAX), mov(RDI, RAX), F->depth = base, F->calls = true;
  }
  // C(args) for a top-level class C. Its inline cache holds the class value and its init's code (filled by
  // rt_prep, cleared on reload). On a hit the instance is allocated right here: bump the run of C's size
  // class (C keeps its header, run offset and cell size current), fill the slots with ABSENT, call init.
  void constructCall(int base, int n) {  // window[0] = the class
    Jumps miss;
    int ic = cache();
    F->ctorSites.push_back(lastIC);
    ld(0, base), alu(CMP, RDI, icM(ic)), miss.push_back(jcc(NE));
    addr(R10, RDI), Asm::ld(R11, mem(R10, CLS_IHDR));  // r11: the header, first (see reshape; x86_64 loads acquire)
    Asm::ld(RAX, mem(R10, CLS_IRUN));                   // eax: run offset; rax >> 32: cell size
    mov32(RCX, RAX), alu(ADD, RCX, R15);                // rcx = the run
    Asm::ld(RDX, mem(RCX)), shift(SHR, RAX, 32), alu(ADD, RAX, RDX), alu(CMP, RAX, mem(RCX, 8)), miss.push_back(jcc(A));
    Asm::st(mem(RCX), RAX), lea(RSI, mem(RDX, 24));
    Asm::st(mem(RDX), R11), Asm::st(mem(RDX, 8), R10), Asm::st(mem(RDX, 16), RSI), lea(R9, mem(R14, 4));  // header; cls, slots; r9 = ABSENT
    int fill = here();  // every slot, and any rounding slack after them
    Asm::st(mem(RSI), R9), alui(ADD, RSI, 8), alu(CMP, RSI, RAX), patch(jcc(B), fill);
    mov(RDI, RDX), boxPtr(RDI), st(0, base), Asm::ld(RAX, icM(ic, 8));
    int have = jmp();
    for (int m : miss) patch(m);
    lea(R8, icM(ic)), addsp(0, base), imm(1, n), imm(2, 0), imm(3, 0), callHelper(H_PREP);
    patch(have);
    args(base, n + 1), call(RAX), mov(RDI, RAX), F->depth = base, F->calls = true;
  }
  void callDirect(int base, int n, CodeUnit* stub) {  // a known top-level fn: `call` its body (relinked on reload); last arg in rdi
    if (n > ARG_REGS) st(0, slot());
    else if (n > 1) mv(n - 1, 0);
    args(base, n > ARG_REGS ? n : n - 1);
    while ((pos() + 1) % 4) nop();  // the rel32 4-aligned: relinking it is one aligned store
    F->k.rel.push_back({here(), stub}), call(), mov(RDI, RAX), F->depth = base, F->calls = true;
  }
  void closure(Fn* fn, int base, int n) {  // a closure of fn over the n values in slots base..
    int c = sizeClass(CLO_ENV + 8 * n), done = -1;
    if (c < NCLS && sizeClasses[c] < 4096) {  // allocate inline from the size class's run
      Asm::ld(R10, mem(R15, ROFF(c))), lea(RAX, mem(R10, (int32_t)sizeClasses[c])), alu(CMP, RAX, mem(R15, ROFF(c) + 8));
      int full = jcc(A);
      Asm::st(mem(R15, ROFF(c)), RAX), sti(mem(R10), (int32_t)K::Clo);
      movi(RAX, (V)fn), Asm::st(mem(R10, 8), RAX), sti(mem(R10, 16), n);  // fn; n (and the padding after it)
      for (int i = 0; i < n; i++) Asm::ld(RAX, slotM(base + i)), Asm::st(mem(R10, CLO_ENV + 8 * i), RAX);
      mov(RDI, R10), boxPtr(RDI), done = jmp(), patch(full);
    }
    imm(0, box(fn)), imm(1, n), addsp(2, base), helper(H_CLOSURE), F->depth = base;
    if (done >= 0) patch(done);
  }
  // wika test --changed: a body sets its owner's mark (any nonzero word: here, the mark's own address) on entry.
  void traceTouch(uint64_t* mark) { movi(RAX, (V)(uintptr_t)mark), Asm::st(mem(RAX), RAX); }
  // Each function counts its calls; at HOT, rt_hot sees which arguments are numbers and calls tierUp.
  void hotCounter(void* tier, int first, const std::vector<int>& homes) {
    int ic = cache();
    static const int hot = getenv("WIKA_HOT") ? std::clamp(atoi(getenv("WIKA_HOT")), 1, 4095) : HOT;  // (testing tiers)
    Asm::ld(RAX, icM(ic, 8)), alui(ADD, RAX, 1), Asm::st(icM(ic, 8), RAX), alui(CMP, RAX, hot);
    int j = jcc(NE);
    for (int i = first; i < (int)homes.size() && i - first < ARG_REGS - 1; i++) ldl(1 + i - first, homes[i]);
    imm(0, (V)tier), callHelper(H_HOT), patch(j);
  }
};
