// The optimizing tier's x86_64 lowering: an ir::Func (gen_ir.h) to machine code that tier 1's conventions can call
// and be called from (gen_x64.h: arguments in rdi, rsi, rdx, rcx, r8, r9 and the window r11; r14 the tag, r15 the VM
// block; rbx, r12, r13 callee-saved; the result in rax). Allocation is lower_alloc.h's; this is step 5, emission.
//
// Registers: rdi, rsi, rdx carry operands into calls, helpers and generic operations (rcx, r8, r9 a call's others);
// rax, r10, r11, rcx and xmm0..xmm3 are temporaries. Allocated: r8, r9 and xmm4..xmm15 (scratch: saved around a
// helper), and rbx, r12, r13 (callee-saved). System V keeps no vector register across a call, and neither does this:
// a number live across one is in a frame slot (as on arm64, where that was faster anyway).
#pragma once
#include "lower_alloc.h"
#include "x64.h"

namespace lower {
using namespace x64;

struct Lower : Alloc, Asm<Lower> {
  Code k;
  int line = 0;
  std::vector<std::pair<int, int>> fix;  // (a branch's end, block) to patch
  std::vector<int> deopts;               // guard branches to the deopt jump
  static constexpr u32 ARG[6] = {RDI, RSI, RDX, RCX, R8, R9};
  static constexpr Sd ARITH[] = {ADDSD, SUBSD, MULSD, DIVSD};
  static bool cheapConst(uint64_t bits) { return (bits >= QNAN && bits <= ABSENT) || (int64_t)bits == (int32_t)bits || bits <= 0xffffffff; }
  static const Machine& machine() {
    static const int xs[] = {R8, R9}, xc[] = {RBX, R12, R13}, ds[] = {4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    static const Machine m{{xs, std::size(xs)}, {xc, std::size(xc)}, {ds, std::size(ds)}, {nullptr, 0}, 14, cheapConst};
    return m;
  }
  explicit Lower(ir::Func& fn) : Alloc(fn, machine()) {
    vectorLanes = simdLanes();
    const char* simd = getenv("WIKA_SIMD");
    vectorSums = !simd || *simd != '0';
  }
  // How many doubles a VLOOP does at once: 8 with AVX-512 (F, DQ and VL: vpmovm2q, EVEX's 256-bit forms), 4 with
  // AVX2, else none (WIKA_SIMD=0, 4 or 8: at most that many; never more than the CPU has)
  static int simdLanes() {
    static int n = [] {
      __builtin_cpu_init();
      int most = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vl") ? 8
                 : __builtin_cpu_supports("avx2") ? 4 : 0;
      if (const char* e = getenv("WIKA_SIMD"); e && *e) return std::min(most, atoi(e) >= 8 ? 8 : atoi(e) >= 4 ? 4 : 0);
      return most;
    }();
    return n;
  }

  // ---- emission (Asm's) ----
  std::vector<Word>& code() { return k.c; }
  void insBegin() {
    auto& ln = k.lines;
    if (ln.empty() || ln.back().second != line) ln.push_back({(int)k.c.size(), line});
  }
  int cur() { return (int)k.c.size(); }
  void patchTo(int end, int to) { rel(k.c.data() + end, to - end); }  // a branch ending at end
  void patchHere(int end) { patchTo(end, cur()); }
  void branchTo(int end, int b) { fix.push_back({end, b}); }
  M slot(int n) { return mem(RSP, (int32_t)slotOff(n)); }
  M win(int i) { return mem(RSP, 8 * i); }
  M icM(int ic, int off = 0) { return mem(R15, (int32_t)IOFF(ic) + off); }
  uint64_t kOf(int v) { return v ? (uint64_t)f.ins[v].k : 0; }

  void imm(u32 r, uint64_t v) {
    if (v == QNAN) return mov(r, R14);
    if (v > QNAN && v <= ABSENT) return lea(r, mem(R14, int32_t(v - QNAN)));
    if (!v) return alu(XOR, r, r, false);
    movi(r, v);
  }
  void dimm(u32 x, uint64_t v) { if (!v) return xorpd(x, x); imm(RAX, v), movq(x, RAX); }  // (through rax)
  // a value into a register of a class: where it is, or the temporary
  u32 getX(int v, u32 t) {
    if (isConst(v)) return imm(t, kOf(v)), t;
    Loc l = loc[v];
    if (l.k == Loc::X) return l.n;
    if (l.k == Loc::D) return movqx(t, l.n), t;
    if (l.k == Loc::MEM && copied(v)) return ty[v] == ir::NUM ? (movqx(t, copyReg[v]), t) : (u32)copyReg[v];
    if (l.k == Loc::MEM) return ld(t, slot(l.n)), t;
    return t;
  }
  u32 getD(int v, u32 t) {
    if (isConst(v)) return dimm(t, kOf(v)), t;
    Loc l = loc[v];
    if (l.k == Loc::D) return l.n;
    if (l.k == Loc::X) return movq(t, l.n), t;
    if (l.k == Loc::MEM && copied(v)) return ty[v] == ir::NUM ? (u32)copyReg[v] : (movq(t, copyReg[v]), t);
    if (l.k == Loc::MEM) return movsd(t, slot(l.n)), t;
    return t;
  }
  u32 dstX(int v) { return loc[v].k == Loc::X ? loc[v].n : loc[v].k == Loc::MEM && ty[v] != ir::NUM && copied(v) ? copyReg[v] : RAX; }
  u32 dstD(int v) { return loc[v].k == Loc::D ? loc[v].n : loc[v].k == Loc::MEM && ty[v] == ir::NUM && copied(v) ? copyReg[v] : 0; }
  void putX(int v, u32 r) {  // v was computed into general register r
    Loc l = loc[v];
    if (l.k == Loc::X) mov(l.n, r);
    else if (l.k == Loc::D) movq(l.n, r);
    else if (l.k == Loc::MEM) {
      st(slot(l.n), r);
      if (copied(v)) ty[v] == ir::NUM ? movq(copyReg[v], r) : mov(copyReg[v], r);
    }
  }
  void putD(int v, u32 x) {
    Loc l = loc[v];
    if (l.k == Loc::D && (u32)l.n != x) movapd(l.n, x);
    else if (l.k == Loc::X) movqx(l.n, x);
    else if (l.k == Loc::MEM) {
      movsd(slot(l.n), x);
      if (copied(v)) ty[v] != ir::NUM ? movqx(copyReg[v], x) : x != (u32)copyReg[v] ? movapd(copyReg[v], x) : (void)0;
    }
  }
  void loadPacked(u32 x, M from) { rm(0, 0, {0x0f, 0x10}, x, from); }
  void storePacked(M to, u32 x) { rm(0, 0, {0x0f, 0x11}, x, to); }
  u32 getPacked(int v, u32 tmp) {
    Loc l = loc[v];
    if (l.k == Loc::D) return l.n;
    loadPacked(tmp, slot(l.n));
    return tmp;
  }
  void putPacked(int v, u32 x) {
    Loc l = loc[v];
    if (l.k == Loc::MEM) storePacked(slot(l.n), x);
    else if ((u32)l.n != x) movapd(l.n, x);
  }

  // Parallel moves: values into locations, all at once (a cycle goes through r10).
  struct Move { Loc dst; int v; Loc src; };
  void move1(Loc d, Loc s) {
    if (d == s) return;
    if (d.k == Loc::X) {
      if (s.k == Loc::X) mov(d.n, s.n);
      else if (s.k == Loc::D) movqx(d.n, s.n);
      else ld(d.n, slot(s.n));
    } else if (d.k == Loc::D) {
      if (s.k == Loc::X) movq(d.n, s.n);
      else if (s.k == Loc::D) movapd(d.n, s.n);
      else movsd(d.n, slot(s.n));
    } else {
      if (s.k == Loc::X) st(slot(d.n), s.n);
      else if (s.k == Loc::D) movsd(slot(d.n), s.n);
      else ld(RAX, slot(s.n)), st(slot(d.n), RAX);
    }
  }
  void moveConst(Loc d, int v) {
    uint64_t bits = kOf(v);
    if (d.k == Loc::X) imm(d.n, bits);
    else if (d.k == Loc::D) dimm(d.n, bits);
    else imm(RAX, bits), st(slot(d.n), RAX);
  }
  void moves(std::vector<Move> ms) {  // sources given as locations
    while (!ms.empty()) {
      bool progress = false;
      for (size_t i = 0; i < ms.size(); i++) {
        bool blocked = false;
        for (size_t j = 0; j < ms.size(); j++) if (j != i && ms[j].src == ms[i].dst) blocked = true;
        if (blocked) continue;
        move1(ms[i].dst, ms[i].src), ms.erase(ms.begin() + i), progress = true;
        break;
      }
      if (progress) continue;
      Loc t{Loc::X, R10}, was = ms[0].src;  // a cycle: park one source
      move1(t, was);
      for (auto& mv : ms) if (mv.src == was) mv.src = t;
    }
  }
  void parallel(std::vector<Move> ms) {
    std::vector<Move> consts;
    for (size_t i = 0; i < ms.size();) {
      Move& mv = ms[i];
      if (mv.v == 0 || mv.dst.k == Loc::NONE) { ms.erase(ms.begin() + i); continue; }
      if (isConst(mv.v)) { consts.push_back(mv), ms.erase(ms.begin() + i); continue; }
      mv.src = loc[mv.v];
      if (mv.src == mv.dst || mv.src.k == Loc::NONE) { ms.erase(ms.begin() + i); continue; }
      i++;
    }
    moves(ms);
    for (auto& mv : consts) moveConst(mv.dst, mv.v);
  }
  void args(const std::vector<int>& vs) {  // into rdi, rsi, ...
    std::vector<Move> ms;
    for (size_t i = 0; i < vs.size(); i++) if (vs[i] >= 0) ms.push_back({{Loc::X, (int)ARG[i]}, vs[i], {}});
    parallel(ms);
  }
  // Slow paths emitted after the function's blocks, as if where they were made (here, line)
  struct Later { int here, line; std::function<void()> f; };
  std::vector<Later> laters;
  void later(std::function<void()> fn) { laters.push_back({here, line, std::move(fn)}); }
  // The scratch registers live across `here`, stored in the save area: a helper call doesn't make them spill.
  std::vector<Loc> saveLive() {
    std::vector<Loc> live;
    for (size_t v = 1; v < loc.size(); v++)
      if (scratch(loc[v]) && liveAt((int)v, here)) live.push_back(ty[v] == ir::V128 ? Loc{Loc::PACKED_SAVE, loc[v].n} : loc[v]);
    for (size_t v = 1; v < copyReg.size(); v++)
      if (copyReg[v] >= 0 && liveAt(int(copyReg.size() + v), here)) live.push_back({ty[v] == ir::NUM ? Loc::D : Loc::X, copyReg[v]});
    for (size_t i = 0; i < live.size(); i++) {
      if (live[i].k == Loc::PACKED_SAVE) storePacked(mem(RSP, (int32_t)packedSaveOff(live[i].n)), live[i].n);
      else if (live[i].k == Loc::X) st(win(wslots + (int)i), live[i].n);
      else movsd(win(wslots + (int)i), live[i].n);
    }
    return live;
  }
  void restoreLive(const std::vector<Loc>& live) {
    for (size_t i = 0; i < live.size(); i++) {
      if (live[i].k == Loc::PACKED_SAVE) loadPacked(live[i].n, mem(RSP, (int32_t)packedSaveOff(live[i].n)));
      else if (live[i].k == Loc::X) ld(live[i].n, win(wslots + (int)i));
      else movsd(live[i].n, win(wslots + (int)i));
    }
  }
  void callH(int h) { call(mem(R15, HOFF(h))); }
  void helper(int h) { auto live = saveLive(); callH(h), restoreLive(live); }
  void toWindow(int i, int v) {  // window[i] = v
    if (isConst(v)) imm(RAX, kOf(v)), st(win(i), RAX);
    else if (loc[v].k == Loc::X) st(win(i), loc[v].n);
    else if (loc[v].k == Loc::D) movsd(win(i), loc[v].n);
    else if (loc[v].k == Loc::MEM) ld(RAX, slot(loc[v].n)), st(win(i), RAX);
  }
  void fromWindow(int n) {  // rdi.. = window[0..], r11 = the window (read past the 6th)
    if (n > ARG_REGS) lea(R11, win(0));
    for (int i = 0; i < n && i < ARG_REGS; i++) ld(ARG[i], win(i));
  }
  void numTest(u32 r, u32 t = RAX) { mov(t, r), notr(t), test(t, R14); }  // ZF: r is not a number
  void isObject(std::vector<int>& miss, u32 src) {  // rax = its address (src isn't rax)
    mov(RAX, src), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), miss.push_back(jcc(NE));
    addr(RAX, src);
  }
  // window[0..n] (the receiver or callee first) through rt_prep (r8: the inline cache, or 0), then the call: tier
  // 1's callWindow. The registers it uses are free: this is a call, or (a push's slow path) they were saved.
  void callWindow(int n, int sym, bool super, int ic, int64_t superSlot) {
    std::vector<int> miss;
    int have = -1;
    if (sym && !super) {
      ld(RDI, win(0)), isObject(miss, RDI);
      ld32(R10, mem(RAX, 4)), alu(CMP, R10, icM(ic, 4), false), miss.push_back(jcc(NE));
      ld(RAX, icM(ic, 8)), have = jmp();
      for (int j : miss) patchHere(j);
      lea(R8, icM(ic));
    } else alu(XOR, R8, R8, false);
    lea(RDI, win(0)), imm(RSI, (uint64_t)n), imm(RDX, (uint64_t)sym);
    if (super) ld(RCX, mem(R15, (int32_t)GOFF((int)superSlot)));
    else alu(XOR, RCX, RCX, false);
    callH(H_PREP);
    if (have >= 0) patchHere(have);
    fromWindow(n + 1), call(RAX);
  }
  // C(args): tier 1's constructCall. On an inline cache hit the instance is allocated here (see gen_x64.h).
  void construct(int n, int ic) {
    std::vector<int> miss;
    ld(RDI, win(0)), alu(CMP, RDI, icM(ic)), miss.push_back(jcc(NE));
    addr(R10, RDI), ld(R11, mem(R10, CLS_IHDR)), ld(RAX, mem(R10, CLS_IRUN));
    mov32(RCX, RAX), alu(ADD, RCX, R15);
    ld(RDX, mem(RCX)), shift(SHR, RAX, 32), alu(ADD, RAX, RDX), alu(CMP, RAX, mem(RCX, 8)), miss.push_back(jcc(A));
    st(mem(RCX), RAX), lea(RSI, mem(RDX, 24));
    st(mem(RDX), R11), st(mem(RDX, 8), R10), st(mem(RDX, 16), RSI), lea(R9, mem(R14, 4));
    int fill = cur();
    st(mem(RSI), R9), alui(ADD, RSI, 8), alu(CMP, RSI, RAX), patchTo(jcc(B), fill);
    mov(RDI, RDX), boxPtr(RDI), st(win(0), RDI), ld(RAX, icM(ic, 8));
    int have = jmp();
    for (int j : miss) patchHere(j);
    lea(R8, icM(ic)), lea(RDI, win(0)), imm(RSI, (uint64_t)n), alu(XOR, RDX, RDX, false), alu(XOR, RCX, RCX, false), callH(H_PREP);
    patchHere(have);
    fromWindow(n + 1), call(RAX);
  }
  void callDirect(void* stub) {  // the rel32 4-aligned: relinking it is one aligned store
    while ((cur() + 1) % 4) nop();
    k.rel.push_back({cur(), stub}), call();
  }

  // ---- comparisons of doubles: ucomisd, made so that a NaN makes each false (< and <= the other way round) ----
  Cc fcmp(int op, u32 a, u32 b) {
    bool swap = op == O_LT || op == O_LE;
    swap ? ucomisd(b, a) : ucomisd(a, b);
    return op == O_EQ ? E : op == O_NE ? NE : op == O_LT || op == O_GT ? A : AE;
  }
  void fbool(int op, u32 a, u32 b, u32 d) {  // d = a op b, true or false
    Cc c = fcmp(op, a, b);
    if (op == O_EQ) setcc(E, RAX), setcc(NP, RCX), and8(RAX, RCX);
    else if (op == O_NE) setcc(NE, RAX), setcc(P, RCX), or8(RAX, RCX);
    else setcc(c, RAX);
    movzx8(RAX, RAX), lea(d, mem(R14, RAX, 0, 1));
  }
  struct Cnd { Cc c = E; int kind = 0; };  // kind 1: == of doubles (ZF and not PF); 2: != (not ZF, or PF); 3: always
  Cnd fcnd(int op, u32 a, u32 b) { Cc c = fcmp(op, a, b); return {c, op == O_EQ ? 1 : op == O_NE ? 2 : 0}; }
  void jumpIf(Cnd c, int b) {
    if (c.kind == 3) return branchTo(jmp(), b);
    if (c.kind == 1) { int o = jcc(P); branchTo(jcc(E), b), patchHere(o); return; }
    if (c.kind == 2) return branchTo(jcc(P), b), branchTo(jcc(NE), b);
    branchTo(jcc(c.c), b);
  }
  void jumpIfNot(Cnd c, int b) {
    if (c.kind == 3) return;
    if (c.kind == 1) return branchTo(jcc(P), b), branchTo(jcc(NE), b);
    if (c.kind == 2) { int o = jcc(P); branchTo(jcc(E), b), patchHere(o); return; }
    branchTo(jcc(Cc(c.c ^ 1)), b);
  }

  void emit(int v, int next) {
    Ins& i = f.ins[v];
    line = i.line, here = Alloc::pos[v];
    bool dead = loc[v].k == Loc::NONE;  // (a pure operation whose result nothing uses)
    switch (i.op) {
      case ir::CONST:
        if (!isConst(v) && loc[v].k != Loc::NONE) moveConst(loc[v], v);  // a hoisted constant
        return;
      case ir::UNDEF: case ir::PARAM: case ir::PHI: return;
      case ir::FPACK: {
        if (dead) return;
        if (i.a >= 0) {
          u32 base = getX(i.a, RAX);
          if (i.sub == 4) loadPacked(0, mem(base));
          else {
            movsd(0, mem(base));  // loads two lanes and zeros the upper half
            if (i.sub == 3) movss(1, mem(base, 8)), rr(0x66, 0, {0x0f, 0x3a, 0x21}, 0, 1), b(32);
          }
          return putPacked(v, 0);
        }
        xorpd(0, 0);
        for (u32 lane = 0; lane < i.args.size(); ++lane) {
          cvtsd2ss(1, getD(i.args[lane], 1));
          rr(0x66, 0, {0x0f, 0x3a, 0x21}, 0, 1), b(uint8_t(lane << 4));  // insertps
        }
        return putPacked(v, 0);
      }
      case ir::FPACKOP: {
        if (dead) return;
        u32 a = getPacked(i.a, 0), b = getPacked(i.b, 1);
        if (a != 0) movapd(0, a);
        rr(0, 0, {0x0f, ARITH[i.sub]}, 0, b);
        return putPacked(v, 0);
      }
      case ir::FLANE: {
        if (dead) return;
        u32 a = getPacked(i.a, 0), d = dstD(v);
        if (i.sub) {
          if (a != 0) movapd(0, a);
          rr(0, 0, {0x0f, 0xc6}, 0, 0), b(i.sub);  // shufps: the selected lane goes in lane zero
          a = 0;
        }
        cvtss2sd(d, a);
        return putD(v, d);
      }
      case ir::FBIN: {
        if (dead) return;
        u32 a = getD(i.a, 0), b = getD(i.b, 1), d = dstD(v);
        auto op = [&](u32 x, u32 y) { i.ty == ir::F32 ? ss(ARITH[i.sub], x, y) : sd(ARITH[i.sub], x, y); };  // (F32: addss ...)
        if (d == b && d != a) {
          if (i.sub == O_ADD || i.sub == O_MUL) op(d, a);
          else movapd(1, b), a != 0 ? movapd(0, a) : (void)0, op(0, 1), d = 0;
        } else {
          if (d != a) movapd(d, a);
          op(d, b);
        }
        return putD(v, d);
      }
      case ir::FNEG: {
        if (dead) return;
        u32 a = getD(i.a, 0), d = dstD(v);
        imm(RAX, i.ty == ir::F32 ? 0x80000000ull : 0x8000000000000000ull), movq(1, RAX);  // (F32: a single's sign)
        if (d != a) movapd(d, a);
        xorpd(d, 1);
        return putD(v, d);
      }
      case ir::FSQRT: {
        if (dead) return;
        u32 a = getD(i.a, 0), d = dstD(v);
        sd(SQRTSD, d, a);
        return putD(v, d);
      }
      case ir::FFLOOR: {
        if (dead) return;
        u32 a = getD(i.a, 0), d = dstD(v);
        i.ty == ir::F32 ? floorss(d, a) : floorsd(d, a);
        return putD(v, d);
      }
      case ir::FROUND: {
        if (dead) return;
        u32 a = getD(i.a, 0), d = dstD(v);
        cvtsd2ss(d, a);
        if (i.ty != ir::F32) cvtss2sd(d, d);
        return putD(v, d);
      }
      case ir::FWIDEN: {
        if (dead) return;
        u32 a = getD(i.a, 0), d = dstD(v);
        cvtss2sd(d, a);
        return putD(v, d);
      }
      case ir::WIDEV: {
        if (dead) return;
        u32 a = getX(i.a, RAX), d = dstX(v);
        addr(R11, a), ld(d, mem(R11, 8));
        return putX(v, d);
      }
      case ir::FMOD: {  // a - b * floor(a / b), as rt_binop (xmm2: the scratch between)
        if (dead) return;
        u32 a = getD(i.a, 0), b = getD(i.b, 1), d = dstD(v);
        movapd(2, a), sd(DIVSD, 2, b), floorsd(2, 2), sd(MULSD, 2, b);
        if (d != a) movapd(d, a);
        sd(SUBSD, d, 2);
        return putD(v, d);
      }
      case ir::IBIN: {
        if (dead) return;
        u32 a = getX(i.a, RAX), b = getX(i.b, R10), d = dstX(v);
        mov(R11, a);
        if (i.sub == O_U32) mov32(R11, R11);
        else if (i.sub == O_I32) rr(0, 1, {0x63}, R11, R11);  // movsxd
        else if (i.sub == O_MUL) rr(0, 1, {0x0f, 0xaf}, R11, b);  // imul r11, b
        else if (i.sub == O_SHL || i.sub == O_SHR) mov(RCX, b), shiftCl(i.sub == O_SHL ? SHL : i.flags & 2 ? SHR : SAR, R11);
        else alu(i.sub == O_ADD ? ADD : i.sub == O_SUB ? SUB : i.sub == O_BAND ? AND : i.sub == O_BOR ? OR : XOR, R11, b);
        mov(d, R11);
        return putX(v, d);
      }
      case ir::BIN: {
        if (i.flags == 3 && i.sub >= O_EQ && i.sub <= O_GE) {
          if (dead) return;
          u32 a = getD(i.a, 0), b = getD(i.b, 1), d = dstX(v);
          fbool(i.sub, a, b, d);
          return putX(v, d);
        }
        args({i.a, i.b});
        binop(i.sub, i.flags);
        return putX(v, RAX);
      }
      case ir::NEG: {
        args({i.a});
        numTest(RDI);
        int skip = jcc(E);
        mov(RAX, RDI), btc(RAX, 63);
        int done = jmp();
        patchHere(skip), mov(RSI, RDI), alu(XOR, RDI, RDI, false), imm(RDX, O_SUB), helper(H_BINOP), patchHere(done);
        return putX(v, RAX);
      }
      case ir::NOT: {
        u32 a = getX(i.a, RAX), d = dstX(v);
        mov(RAX, a), alui(AND, RAX, -2), alu(CMP, RAX, R14), setcc(E, RAX), movzx8(RAX, RAX), lea(d, mem(R14, RAX, 0, 1));
        return putX(v, d);
      }
      case ir::ADDI: {
        if ((int64_t)i.k != (int32_t)i.k) no("a large raw add");
        u32 a = getX(i.a, RAX), d = dstX(v);
        lea(d, mem(a, (int32_t)i.k));
        return putX(v, d);
      }
      case ir::IADD: {
        if (dead) return;
        u32 a = getX(i.a, RAX), d = dstX(v);
        Alu op = i.flags & 1 ? SUB : ADD;
        if (int c = R(i.b); isConst(c) && (int64_t)kOf(c) == (int32_t)kOf(c)) mov(d, a), alui(op, d, (int32_t)kOf(c));
        else {
          u32 b = getX(i.b, R10);
          if (d == b && d != a) {
            if (op == ADD) alu(ADD, d, a);
            else mov(R11, a), alu(SUB, R11, b), d = R11;
          } else mov(d, a), alu(op, d, b);
        }
        return putX(v, d);
      }
      case ir::INTOF: {  // (a whole number: C_WHOLE checked it)
        if (dead) return;
        u32 a = getD(i.a, 0), d = dstX(v);
        cvttsd2si(d, a);
        return putX(v, d);
      }
      case ir::FOFI: {
        if (dead) return;
        u32 a = getX(i.a, RAX), d = dstD(v);
        xorpd(d, d), cvtsi2sd(d, a);
        return putD(v, d);
      }
      case ir::GLOAD: { u32 d = dstX(v); ld(d, mem(R15, (int32_t)GOFF((int)i.k))); return putX(v, d); }
      case ir::GSTORE: st(mem(R15, (int32_t)GOFF((int)i.k)), getX(i.a, RAX)); return;
      case ir::CALL: case ir::CALLW: case ir::CONSTRUCT: {
        bool cold = f.blocks[i.block].cold;  // live scratch registers saved around it (they don't spill: see intervals())
        bool window = cold || i.op != ir::CALL || i.args.size() > ARG_REGS;
        if (window) for (size_t j = 0; j < i.args.size(); j++) toWindow((int)j, i.args[j]);
        std::vector<Loc> live;
        if (cold) live = saveLive();
        if (i.op == ir::CALLW) callWindow((int)i.args.size() - 1, (int)i.k, i.flags & 1, i.ic, i.k2);
        else if (i.op == ir::CONSTRUCT) construct((int)i.args.size() - 1, i.ic);
        else {
          if (window) fromWindow((int)i.args.size());
          else args(i.args);
          callDirect((void*)(uintptr_t)i.k);
        }
        if (cold) restoreLive(live);
        return putX(v, RAX);
      }
      case ir::COLLECT: {
        for (size_t j = 0; j < i.args.size(); j++) toWindow((int)j, i.args[j]);
        auto live = saveLive();
        if (i.sub == H_CLOSURE) lea(RDX, win(0)), imm(RSI, (uint64_t)i.k), imm(RDI, (uint64_t)i.k2);  // rt_closure(fn, n, w)
        else lea(RDI, win(0)), imm(RSI, (uint64_t)i.k);
        callH(i.sub), restoreLive(live);
        return putX(v, RAX);
      }
      case ir::VECLANE: {
        if (dead) return;
        addr(R10, getX(i.a, R10)), ld(R10, mem(R10, offsetof(Buf, p)));
        u32 dst = dstD(v);
        movss(dst, mem(R10, 4 * (int32_t)i.k)), cvtss2sd(dst, dst);
        return putD(v, dst);
      }
      case ir::VECSET: {
        u32 src = getD(i.b, 0);
        addr(R10, getX(i.a, R10)), ld(R10, mem(R10, offsetof(Buf, p)));
        cvtsd2ss(1, src), movss(mem(R10, 4 * (int32_t)i.k), 1);
        return;
      }
      case ir::F32BITS: {
        if (dead) return;
        u32 value = getD(i.a, 0), result = dstX(v);
        cvtsd2ss(1, value);
        movdx(result, 1);
        return putX(v, result);
      }
      case ir::FROMF32BITS: {
        if (dead) return;
        u32 bits = getX(i.a, RAX), result = dstD(v);
        movd(result, bits);
        if (i.ty != ir::F32) cvtss2sd(result, result);
        return putD(v, result);
      }
      case ir::F32R: {
        if (dead) return;
        u32 src = getD(i.a, 0), dst = dstD(v);
        cvtsd2ss(dst, src), cvtss2sd(dst, dst);
        return putD(v, dst);
      }
      case ir::VECMAKE: case ir::NEWINST: {
        if (dead) return;
        auto live = saveLive();
        if (i.op == ir::NEWINST) mov(RDI, getX(i.a, RDI)), callH(H_NEWINST);
        else args(i.args), callH(H_BUFVEC2 + (int)i.k - 2);
        restoreLive(live);
        return putX(v, RAX);
      }
      case ir::NUMOF: {
        if (dead) return;
        u32 d = dstD(v), a = getD(i.a, d);
        return putD(v, a);
      }
      case ir::VMLOAD: {
        u32 d = dstX(v);
        i.flags & 2 ? ld32(d, mem(R15, (int32_t)i.k)) : ld(d, mem(R15, (int32_t)i.k));
        return putX(v, d);
      }
      case ir::VMSTORE: {
        M at = mem(R15, (int32_t)i.k);
        if (i.a < 0) i.flags & 2 ? sti32(at, 0) : sti(at, 0);
        else { u32 r = getX(i.a, RAX); i.flags & 2 ? st32(at, r) : st(at, r); }
        return;
      }
      case ir::CAPLOAD: {
        if (dead) return;
        addr(R10, getX(i.a, R10));
        u32 d = dstX(v);
        ld(d, mem(R10, int32_t(CLO_ENV + 8 * i.k)));
        return putX(v, d);
      }
      case ir::CAPSTORE: {  // as tier 1's capStore: straight in, unless a transaction is open
        addr(R10, getX(i.a, R10));
        u32 val = getX(i.b, R11);
        alui(CMP, mem(R15, offsetof(VM, txn)), 0, false);
        int fast = jcc(E);
        auto live = saveLive();
        mov(RDI, val), mov(RSI, R10), imm(RDX, (uint64_t)i.k), callH(H_CAPSET), restoreLive(live);
        int done = jmp();
        patchHere(fast), st(mem(R10, int32_t(CLO_ENV + 8 * i.k)), val), patchHere(done);
        return;
      }
      case ir::FUEL: {  // a step, as tier 1's (gen_x64.h), with what is live saved around rt_fuel
        alui(SUB, mem(R15, FOFF), 1);
        int ok = jcc(NS);
        helper(H_FUEL), patchHere(ok);
        return;
      }
      case ir::EFFIN: {  // any declared effect the caller may not do raises; then only they, a level deeper
        ld(RAX, mem(R15, EOFF)), imm(R10, (uint64_t)i.k), mov(R11, RAX), notr(R11), test(R11, R10);
        int ok = jcc(E);
        auto live = saveLive();
        imm(RDI, (uint64_t)i.k2), callH(H_EFFECT), restoreLive(live), patchHere(ok);
        ld(RAX, mem(R15, EOFF)), mov(R11, RAX), shift(SHR, R11, EFF_LEVEL), alui(ADD, R11, 1), shift(SHL, R11, EFF_LEVEL);
        imm(R10, (uint64_t)i.k), alu(OR, R10, R11), st(mem(R15, EOFF), R10);
        imm(R11, (uint64_t)i.k2), st32(mem(R15, EOFF + 16), R11);
        return putX(v, RAX);
      }
      case ir::SLOTS: {
        if (dead) return;
        u32 a = getX(i.a, RAX), d = dstX(v);
        if (i.flags & 1) addr(d, a), alui(ADD, d, (int32_t)sizeof(Inst));  // (inline: just after the instance)
        else addr(R10, a), ld(d, mem(R10, INST_SLOTS));
        return putX(v, d);
      }
      case ir::VECBASE: {
        if (dead) return;
        u32 a = getX(i.a, RAX), d = dstX(v);
        addr(d, a), alui(ADD, d, (int32_t)VEC_C);
        return putX(v, d);
      }
      case ir::GETSLOT: {
        if (dead) return;
        u32 s = getX(i.a, R10);
        if (loc[v].k == Loc::D) movsd(loc[v].n, mem(s, int32_t(8 * i.k)));
        else { u32 d = dstX(v); ld(d, mem(s, int32_t(8 * i.k))), putX(v, d); }
        return;
      }
      case ir::SETSLOT: {
        u32 s = getX(i.a, R10);
        if (!isConst(i.b) && loc[i.b].k == Loc::D) movsd(mem(s, int32_t(8 * i.k)), loc[i.b].n);
        else st(mem(s, int32_t(8 * i.k)), getX(i.b, R11));
        return;
      }
      case ir::LISTBASE: {
        if (dead) return;
        u32 a = getX(i.a, RAX), d = dstX(v);
        addr(R10, a), ld(d, mem(R10, i.sub ? LIST_B : LIST_V));
        return putX(v, d);
      }
      case ir::LISTLEN: {  // (sub 0: the values' length plus the bytes', one of them 0; sub | 4: a raw integer)
        if (dead) return;
        int which = i.sub & 3;
        bool raw = i.sub & 4;
        addr(R11, getX(i.a, RAX));
        auto len = [&](u32 r, int at, uint8_t sh) {
          ld(r, mem(R11, at + 8));
          if (!vecCount) { alu(SUB, r, mem(R11, at)); if (sh) shift(SHR, r, sh); }
        };
        if (which != 2) len(RCX, LIST_V, 3);
        if (which != 1) len(R10, LIST_B, 0);
        if (which == 0) alu(ADD, RCX, R10);
        u32 n = which == 2 ? R10 : RCX;
        if (raw) { u32 d = dstX(v); mov(d, n); return putX(v, d); }
        u32 d = dstD(v);
        xorpd(d, d), cvtsi2sd(d, n);
        return putD(v, d);
      }
      case ir::VLOOP: return vloop(i, v);
      case ir::BUFBASE: case ir::BUFLEN: {
        if (dead) return;
        addr(R10, getX(i.a, R10));
        if (i.op == ir::BUFBASE || (i.sub & 4)) { u32 d = dstX(v); ld(d, mem(R10, i.op == ir::BUFBASE ? BUF_P : BUF_N)); return putX(v, d); }
        u32 d = dstD(v);
        ld(RCX, mem(R10, BUF_N)), xorpd(d, d), cvtsi2sd(d, RCX);
        return putD(v, d);
      }
      case ir::ELEM: case ir::SETELEM: {
        if (dead && i.op == ir::ELEM) return;
        u32 base = getX(i.a, R10), x = R11;  // the index (flags 1: a raw integer already)
        if (i.flags & 1) x = getX(i.b, R11);
        else cvttsd2si(R11, getD(i.b, 0));
        if (i.sub > 1) return bufElem(i, v, base, x);
        if (i.op == ir::SETELEM && i.sub) {  // a byte: 0 false, 1 true
          int c = R(i.args[0]);
          if (isConst(c)) imm(RAX, (V)kOf(c) == TRUE_ ? 1 : 0);
          else mov(RAX, getX(c, RAX)), alu(SUB, RAX, R14), alui(SUB, RAX, 1);
          return st8(mem(base, x, 0), RAX);
        }
        if (i.op == ir::SETELEM) {
          int a = R(i.args[0]);
          if (!isConst(a) && loc[a].k == Loc::D) return movsd(mem(base, x, 3), loc[a].n);
          return st(mem(base, x, 3), getX(a, RCX));
        }
        u32 d = dstX(v);
        if (i.sub && (i.flags & 2)) ld8(d, mem(base, x, 0));
        else if (i.sub) ld8(RAX, mem(base, x, 0)), lea(d, mem(R14, RAX, 0, 1));
        else ld(d, mem(base, x, 3));
        return putX(v, d);
      }
      case ir::OSRLOAD: {  // (in the entry, after the prologue: the stub before it filled vm->osrBuf)
        if (dead) return;
        M at = mem(R15, int32_t(OSROFF + 8 + (i.k < 0 ? 0 : osrAt.at(v))));
        if (loc[v].k == Loc::D) movsd(loc[v].n, at);
        else { u32 d = dstX(v); ld(d, at), putX(v, d); }
        return;
      }
      case ir::TRYBEGIN: {  // the record, as tier 1's tryBegin (gen_x64.h); a throw resumes at the landing
        lea(RAX, slot(tryBase + 10 * (int)i.k));
        ld(R10, mem(R15, VM_HANDLER)), st(mem(RAX, 0), R10), st(mem(RAX, 8), RSP), st(mem(RAX, 16), RBP);
        ld(R10, mem(R15, offsetof(VM, limit))), st(mem(RAX, 24), R10);
        ld32(R10, mem(R15, offsetof(VM, txn))), st(mem(RAX, 40), R10);
        for (int w = 0; w < 4; w++) ld(R10, mem(R15, EOFF + 8 * w)), st(mem(RAX, 48 + 8 * w), R10);
        lea(R10, ripRel()), branchTo(cur(), (int)i.k2);
        st(mem(RAX, 32), R10), st(mem(R15, VM_HANDLER), RAX);
        return;
      }
      case ir::TRYEND: ld(RAX, slot(tryBase + 10 * (int)i.k)), st(mem(R15, VM_HANDLER), RAX); return;
      case ir::INVENTER: {  // rt_inventer(self, the record)
        auto live = saveLive();
        args({i.a});
        lea(RSI, slot(invBase + 2 * invAt.at(i.k))), callH(H_INVENTER), restoreLive(live);
        return putX(v, RAX);
      }
      case ir::INVLEAVE: ld(RAX, slot(invBase + 2 * invAt.at(i.k))), st(mem(R15, EOFF + 24), RAX); return;
      case ir::TSTORE: st(slot(copyBase + copyAt.at(i.k)), getX(i.a, RAX)); return;
      case ir::TLOAD: { if (dead) return; u32 d = dstX(v); ld(d, slot(copyBase + copyAt.at(i.k))); return putX(v, d); }
      case ir::CAUGHT: if (!dead) putX(v, RDI); return;  // (arch::enterHandler: the value thrown in rdi)
      case ir::FIELD: field(i); return putX(v, RAX);
      case ir::INDEX: index(i); return putX(v, RAX);
      case ir::LISTPUSH:
        if (!i.args.empty()) return pushEnd(i, v);
        listPush(i);
        return putX(v, RAX);
      case ir::LISTEND: {  // a list's bytes' end, or 0
        if (dead) return;
        u32 a = getX(i.a, R11), d = dstX(v);
        mov(R10, a), shift(SHR, R10, 50), alui(CMP, R10, 0x3fff, false);
        int np = jcc(NE);
        addr(R10, a), ld16(R11, mem(R10)), alui(CMP, R11, (int32_t)K::List, false);
        int nl = jcc(NE);
        ld(d, mem(R10, LIST_B + 8));
        int done = jmp();
        patchHere(np), patchHere(nl), alu(XOR, d, d, false), patchHere(done);
        return putX(v, d);
      }
      case ir::TYPECHK: {
        args({i.a});
        int skip = -1;
        if (i.flags & 1) numTest(RDI), skip = jcc(NE);
        auto live = saveLive();
        imm(RSI, (uint64_t)i.k), imm(RDX, (uint64_t)i.k2), callH(H_TYPECHK), restoreLive(live);
        if (skip >= 0) patchHere(skip);
        return;
      }
      case ir::HELPER: {  // (saved first: its arguments may go to registers that hold live values)
        auto live = saveLive();
        args(i.args), callH(i.sub), restoreLive(live);
        return putX(v, RAX);
      }
      case ir::POLL: {  // (the call out of line, after the function: the loop goes on with no branch taken)
        alui(CMP, mem(R15, 0), 0, false);
        int go = jcc(NE), back = cur();
        later([this, go, back] { patchHere(go), helper(H_POLL), patchTo(jmp(), back); });
        return;
      }
      case ir::JMP: {
        int s = i.block == -1 ? -1 : f.blocks[i.block].succ[0];
        phiMoves(i.block, s);
        if (int tb = s != next && s >= 0 && s != i.block && at[s] < at[i.block] && !::optSwitch("WIKA_OPT_NOCHAIN") ? testOnly(s) : -1;
            tb >= 0 && tb != i.block)
          return branch(f.ins[f.blocks[tb].code.back()], next);  // (the head's test, here: `here` stays this jump's)
        if (s != next) branchTo(jmp(), s);
        return;
      }
      case ir::RET: mov(RAX, getX(i.a, RAX)), epilogue(); return;
      case ir::BRANCH: return branch(i, next);
      default: no("an operation");
    }
  }
  // A vectorized loop (Passes::vectorize): rax the counter, rcx the bound, r10, r11, rdx, rsi the buffers; the scratch
  // registers saved (as around a helper), so every vector register is free. Numbers from before the loop and constants
  // go below rsp (the red zone: no call here) and are broadcast from there; each value made in the body has a register
  // until its last use. The body is laid out up to 4 times over (each copy its own registers, the next vectors along),
  // then once over for what is left; fewer than 2 vectors to do, or too many values for the registers, or no AVX: it
  // does nothing (the loop does every iteration).
  void vloop(Ins& i, int v) {
    const ir::VLoop& vl = f.vloops[i.k];
    int lanes = vectorLanes * (vl.single ? 2 : 1), width = vectorLanes * 64, nregs = width == 512 ? 32 : 16;
    size_t n = vl.nodes.size();
    using VN = ir::VNode;
    auto shared = [&](size_t j) { return vl.nodes[j].op == VN::INV || vl.nodes[j].op == VN::CONST; };
    bool neg = false, masked = false, checks = false, floatIn = false, u32in = false, f32out = false;
    std::vector<int> last(n, -1), reg(n, -1), rz(n, -1), scale = vl.scales();
    for (size_t j = 0; j < n; j++) {
      const VN& d = vl.nodes[j];
      for (int o : {d.a, d.b, d.c}) if (o >= 0) last[o] = (int)j;
      neg |= d.op == VN::NEG;
      masked |= d.op == VN::STORE && d.c >= 0;
      checks |= d.op == VN::CHECK;
      floatIn |= d.op == VN::LOAD && (d.sub == 'f' || d.sub == 'd');
      u32in |= d.op == VN::LOAD && d.sub == 'u';
      f32out |= d.op == VN::STORE && d.sub == 'f' && !vl.single;
    }
    // shared registers (numbers from before the loop, constants), then one copy's: a value's register free after its
    // last use
    int nshared = 0, nrz = 0;
    for (size_t j = 0; j < n; j++) if (shared(j)) reg[j] = nshared++, rz[j] = nrz++;
    std::vector<std::pair<int, uint64_t>> consts;  // (register, bits): broadcast from the red zone, after the nodes'
    auto constant = [&](bool want, uint64_t bits) { return want ? consts.push_back({nshared, bits}), nshared++ : -1; };
    int sign = constant(neg, vl.single ? 0x80000000ull : 0x8000000000000000ull), qnan = constant(checks, QNAN);
    int nan = constant(floatIn, vl.single ? 0x7fc00000ull : 0x7ff8000000000000ull);
    int two32 = constant(u32in && width == 256, 0x41f0000000000000ull);  // 2^32 (AVX2 has no u32 to double)
    nrz += (int)consts.size();
    // scratch: a masked store's (the numbers there, the lanes not stored kept), a check's, a conversion's
    int old = masked || checks || f32out || ((floatIn || u32in) && width == 256) ? nshared++ : -1;
    // AVX-512: masks in k registers (k2..k7; k1 is the conversions' and checks' own), a pool of their own
    bool kmode = width == 512 && !vl.single;
    auto isMask = [&](int j) { auto o = vl.nodes[j].op; return kmode && (o == VN::CMP || o == VN::AND || o == VN::ANDN || o == VN::OR); };
    std::vector<char> busy(nregs, 0), kbusy(6, 0);
    int peak = 0, kpeak = 0;
    for (size_t j = 0; j < n; j++) {
      const VN& d = vl.nodes[j];
      if (shared(j)) continue;
      for (int o : {d.a, d.b, d.c})
        if (o >= 0 && last[o] == (int)j && !shared(o)) (isMask(o) ? kbusy : busy)[reg[o]] = 0;
      if (d.op == VN::STORE || d.op == VN::CHECK) continue;
      auto& pool = isMask((int)j) ? kbusy : busy;
      int r = 0;
      while (r < (int)pool.size() && pool[r]) r++;
      if (r == (int)pool.size()) return putX(v, getX(i.args[0], RAX));
      pool[r] = 1, reg[j] = r;
      (isMask((int)j) ? kpeak : peak) = std::max(isMask((int)j) ? kpeak : peak, r + 1);
    }
    int copies = peak ? std::min({4, (nregs - nshared) / peak, kpeak ? 6 / kpeak : 4}) : 0;
    if (lanes == 0 || copies < 1 || nrz > 16) return putX(v, getX(i.args[0], RAX));
    for (size_t j = 0; j < n; j++) if (!shared(j) && reg[j] >= 0 && !isMask((int)j)) reg[j] += nshared;
    auto red = [](int k) { return mem(RSP, -8 * (k + 1)); };
    static const u32 BASE[] = {R10, R11, RDX, RSI};
    mov(RCX, getX(i.args[1], RCX)), mov(RAX, getX(i.args[0], RAX));
    mov(RDI, RCX), alu(SUB, RDI, RAX), alui(CMP, RDI, 2 * lanes);
    std::vector<int> skip{jcc(L)};
    for (int64_t e : vl.epochs) epochIs((u32)e), skip.push_back(jcc(NE));
    int ninv = (int)i.args.size() - 2 - vl.nbase - vl.nzero - vl.nnum, after = 2 + vl.nbase + ninv;
    for (int k = 0; k < vl.nzero; k++) {
      u32 z = getX(i.args[after + k], RDI);
      test(z, z), skip.push_back(jcc(NE));
    }
    for (int k = 0; k < vl.nnum; k++)  // (r14: QNAN, the boxing bits)
      mov(R10, getX(i.args[after + vl.nzero + k], R10)), alu(AND, R10, R14), alu(CMP, R10, R14), skip.push_back(jcc(E));
    for (size_t j = 0; j < n; j++) {
      const VN& d = vl.nodes[j];
      if (d.op == VN::INV) {
        u32 src = getD(i.args[2 + vl.nbase + d.k], 0);
        if (vl.single) cvtsd2ss(0, src), movss(red(rz[j]), 0);
        else movsd(red(rz[j]), src);
      } else if (d.op == VN::CONST) {
        uint64_t bits = (uint64_t)d.k;
        if (vl.single) bits = std::bit_cast<uint32_t>((float)std::bit_cast<double>(bits));
        imm(RDI, bits), st(red(rz[j]), RDI);
      }
    }
    for (size_t k = 0; k < consts.size(); k++) imm(RDI, consts[k].second), st(red(nrz - 1 - (int)k), RDI);
    for (int j = 0; j < vl.nbase; j++) mov(BASE[j], getX(i.args[2 + j], BASE[j]));
    auto live = saveLive();
    std::vector<int> done;
    // a buffer written that overlaps another: nothing (each lane would read before the others write)
    std::vector<char> stored(vl.nbase, 0);
    for (const VN& d : vl.nodes) if (d.op == VN::STORE) stored[d.k] = 1;
    for (int s = 0; s < vl.nbase; s++)
      for (int t = 0; t < vl.nbase && stored[s]; t++) {
        if (t == s || (stored[t] && t < s)) continue;
        std::vector<int> fine;
        if (scale[s] == scale[t]) alu(CMP, BASE[s], BASE[t]), fine.push_back(jcc(E));
        lea(R8, mem(BASE[s], RCX, scale[s])), alu(CMP, BASE[t], R8), fine.push_back(jcc(AE));
        lea(R9, mem(BASE[t], RCX, scale[t])), alu(CMP, BASE[s], R9), fine.push_back(jcc(AE));
        done.push_back(jmp());
        for (int at : fine) patchHere(at);
      }
    auto broadcast = [&](int dst, M m) {
      if (vl.single) vbroadcastss(width, dst, m);
      else vbroadcastsd(width, dst, m);
    };
    for (size_t j = 0; j < n; j++) if (rz[j] >= 0) broadcast(reg[j], red(rz[j]));
    for (size_t k = 0; k < consts.size(); k++) broadcast(consts[k].first, red(nrz - 1 - (int)k));
    evex = width == 512;
    int half = width / 2;
    static const uint8_t PD[] = {0x58, 0x5c, 0x59, 0x5e};
    // copy c of nodes [from, to): the vectors c*lanes along, its registers c*peak along. Each copy's checks come
    // before any copy's stores (nodes [0, pre)): a check failing stops VLOOP before the copies.
    size_t pre = 0;
    for (size_t j = 0; j < n; j++) if (vl.nodes[j].op == VN::CHECK) pre = j + 1;
    auto body = [&](int c, size_t from, size_t to) {
      auto R = [&](int j) { return j < 0 || shared(j) ? reg[j] : reg[j] + c * peak; };
      auto K = [&](int j) { return u32(2 + reg[j] + c * kpeak); };
      auto at = [&](int k) { return mem(BASE[k], RAX, scale[k], (c * lanes) << scale[k]); };
      for (size_t j = from; j < to; j++) {
        const VN& d = vl.nodes[j];
        switch (d.op) {
          case VN::LOAD:
            switch (d.sub) {
              case 'f':
                if (vl.single) vmovups(width, R(j), at(d.k)), vcanonps(width, R(j), nan, old);
                else vcvtps2pd(width, R(j), at(d.k)), vcanon(width, R(j), nan, old);
                break;
              case 'd': vmovupd(width, R(j), at(d.k)), vcanon(width, R(j), nan, old); break;
              case 'i': vcvtdq2pd(width, R(j), at(d.k)); break;
              case 'u':
                if (width == 512) vcvtudq2pd(width, R(j), at(d.k));
                else vcvtdq2pd(width, R(j), at(d.k)), vpd(width, 0x58, old, R(j), two32), vblend(width, R(j), R(j), old, R(j));  // (2^31 up: read as negative)
                break;
              case 'b': vpmovzxbd(half, R(j), at(d.k)), vcvtdq2pd(width, R(j), R(j)); break;
              default: vmovupd(width, R(j), at(d.k));
            }
            break;
          case VN::STORE:
            if (vl.single) vmovups(width, at(d.k), R(d.a));
            else if (d.sub == 'f') vcvtpd2ps(width, old, R(d.a)), vmovups(half, at(d.k), old);
            else if (d.c < 0) vmovupd(width, at(d.k), R(d.a));
            else if (kmode) vmovupdk(at(d.k), R(d.a), K(d.c));
            else vmovupd(width, old, at(d.k)), vblend(width, old, R(d.c), R(d.a), old), vmovupd(width, at(d.k), old);
            break;
          case VN::CMP: kmode ? kcmppd(K(j), d.sub, R(d.a), R(d.b)) : vcmppd(width, d.sub, R(j), R(d.a), R(d.b)); break;
          case VN::AND: case VN::ANDN: case VN::OR:
            if (!kmode) vlogic(width, d.op - VN::AND, R(j), R(d.a), R(d.b));
            else if (d.op == VN::ANDN && shared(d.b)) knot(K(j), K(d.a));  // (~a & all ones)
            else klogic(d.op - VN::AND, K(j), K(d.a), K(d.b));
            break;
          case VN::SEL: kmode ? kblend(R(j), K(d.a), R(d.b), R(d.c)) : vblend(width, R(j), R(d.a), R(d.b), R(d.c)); break;
          case VN::CHECK: vanyboxed(width, R(d.a), qnan, old), done.push_back(jcc(NE)); break;
          case VN::BIN:
            if (vl.single) vps(width, PD[d.sub], R(j), R(d.a), R(d.b));
            else vpd(width, PD[d.sub], R(j), R(d.a), R(d.b));
            break;
          case VN::NEG: vxorpd(width, R(j), R(d.a), sign); break;
          case VN::SQRT:
            if (vl.single) vps(width, 0x51, R(j), 0, R(d.a));
            else vsqrtpd(width, R(j), R(d.a));
            break;
          default: break;
        }
      }
    };
    // copies vectors at a time; a safepoint asked for: the loop's own takes it
    lea(R8, mem(RCX, -copies * lanes));
    int top = cur();
    alu(CMP, RAX, R8);
    int rest = jcc(G);
    for (int c = 0; c < copies; c++) body(c, 0, pre);
    for (int c = 0; c < copies; c++) body(c, pre, n);
    alui(ADD, RAX, copies * lanes);
    alui(CMP, mem(R15, 0), 0, false), done.push_back(jcc(NE));
    patchTo(jmp(), top);
    patchHere(rest);
    if (copies > 1) {  // then one at a time (fewer than copies: no safepoint)
      lea(R8, mem(RCX, -lanes));
      int top1 = cur();
      alu(CMP, RAX, R8), done.push_back(jcc(G));
      body(0, 0, n);
      alui(ADD, RAX, lanes);
      patchTo(jmp(), top1);
    }
    for (int at : done) patchHere(at);
    evex = false;
    vzeroupper();
    restoreLive(live);
    for (int at : skip) patchHere(at);
    putX(v, RAX);
  }
  // A buffer's number: element x of base, of type i.sub (an f32 NaN made the one NaN: its bits widened may look boxed)
  void bufElem(Ins& i, int v, u32 base, u32 x) {
    if (i.op == ir::SETELEM) {
      if (i.sub == 'b') return st8(mem(base, x, 0), getX(i.args[0], RAX));
      if (i.sub == 'i' || i.sub == 'u') return st32(mem(base, x, 2), getX(i.args[0], RAX));
      u32 val = getD(i.args[0], 1);
      if (i.sub == 'd') movsd(mem(base, x, 3), val);
      else cvtsd2ss(2, val), movss(mem(base, x, 2), 2);
      return;
    }
    if (i.flags & ir::ELEM_RAW_WORD) {
      u32 d = dstX(v);
      if (i.sub == 'i') lds32(d, mem(base, x, 2));
      else if (i.sub == 'u') ld32(d, mem(base, x, 2));
      else ld8(d, mem(base, x, 0));
      return putX(v, d);
    }
    u32 d = dstD(v);
    switch (i.sub) {
      case 'd': case 'f': {
        bool single = i.ty == ir::F32;
        if (i.sub == 'd') movsd(d, mem(base, x, 3));
        else {
          movss(d, mem(base, x, 2));
          if (!single) cvtss2sd(d, d);
        }
        if (single) ucomiss(d, d); else ucomisd(d, d);
        int nan = jcc(P), back = cur();
        later([this, nan, back, d, single] { patchHere(nan), dimm(d, single ? 0x7fc00000ull : 0x7ff8000000000000ull), patchTo(jmp(), back); });
        break;
      }
      case 'i': lds32(RAX, mem(base, x, 2)), xorpd(d, d), cvtsi2sd(d, RAX); break;
      case 'u': ld32(RAX, mem(base, x, 2)), xorpd(d, d), cvtsi2sd(d, RAX); break;
      default: ld8(RAX, mem(base, x, 0)), xorpd(d, d), cvtsi2sd(d, RAX); break;
    }
    putD(v, d);
  }
  // rdi = the object (rdx = the value to store): tier 1's field; the result in rax
  void field(Ins& i) {
    bool set = i.sub;
    args({i.a, -1, set ? i.b : -1});
    std::vector<int> miss;
    isObject(miss, RDI);
    ld(R10, mem(RAX)), alu(CMP, R10, icM(i.ic)), miss.push_back(jcc(NE));  // same class and slot count
    if (set) ld(R11, icM(i.ic, 8));
    else ld32(R11, icM(i.ic, 8));
    ld(R10, mem(RAX, INST_SLOTS));
    if (set) {  // bit 32 of the slot: a `num` field, so the value must be a number
      bt(R11, 32);
      int any = jcc(AE);
      numTest(RDX), miss.push_back(jcc(E)), patchHere(any);
      {  // bit 34: a u32's (bit 35: an i32's) whole and in range
        bt(R11, 34);
        int nw = jcc(AE);
        movq(0, RDX), cvttsd2si(RCX, 0), xorpd(1, 1), cvtsi2sd(1, RCX), ucomisd(0, 1), miss.push_back(jcc(NE)), miss.push_back(jcc(P));
        bt(R11, 35);
        int isU = jcc(AE);
        mov(RAX, RCX), shift(SHL, RAX, 32), shift(SAR, RAX, 32), alu(CMP, RAX, RCX), miss.push_back(jcc(NE));
        int d = jmp();
        patchHere(isU), mov(RAX, RCX), shift(SHR, RAX, 32), test(RAX, RAX), miss.push_back(jcc(NE));
        patchHere(d), patchHere(nw);
      }
      bt(R11, 33);  // a store from outside to a class with invariants (vm->invObj)
      int own = jcc(AE);
      st(mem(R15, EOFF + 32), RDI), patchHere(own);
      mov32(R11, R11), st(mem(R10, R11, 3), RDX), mov(RAX, RDX);
    } else ld(R10, mem(R10, R11, 3)), lea(RAX, mem(R14, 4)), alu(CMP, R10, RAX), miss.push_back(jcc(E)), mov(RAX, R10);  // ABSENT: slow
    int done = jmp();
    for (int j : miss) patchHere(j);
    auto live = saveLive();
    lea(set ? RCX : RDX, icM(i.ic)), imm(RSI, (uint64_t)i.k), callH(set ? H_SETF : H_GETF), restoreLive(live);
    patchHere(done);
  }
  // rdi[rsi] (= rdx): tier 1's index (gen_x64.h), its xmm2..5 here xmm0..3; the result in rax
  void index(Ins& i) {
    bool set = i.sub;
    args({i.a, i.b, set ? i.args[0] : -1});
    std::vector<int> miss;
    auto indexOf = [&] { movq(0, RSI), xorpd(1, 1), ucomisd(0, 1), miss.push_back(jcc(B)); };  // below 0, or unordered
    isObject(miss, RDI);
    set ? ld16(R10, mem(RAX)) : ld8(R10, mem(RAX));
    alui(CMP, R10, (int32_t)K::List, false);
    int notList = jcc(NE);
    if (set) alui(CMP, mem(R15, offsetof(VM, txn)), 0, false), miss.push_back(jcc(NE));
    indexOf();
    ld(R11, mem(RAX, LIST_V)), ld(R10, mem(RAX, LIST_V + 8));
    if (!vecCount) alu(SUB, R10, R11), shift(SHR, R10, 3);
    cvtsi2sd(1, R10), ucomisd(1, 0);
    int notVals = jcc(BE);
    cvttsd2si(RCX, 0);
    if (set) st(mem(R11, RCX, 3), RDX), mov(RAX, RDX);
    else ld(RAX, mem(R11, RCX, 3));
    int done = jmp();
    patchHere(notVals);  // a list of bytes (List::bits), whose values' length is 0
    ld(R11, mem(RAX, LIST_B)), test(R11, R11), miss.push_back(jcc(E));
    ld(R10, mem(RAX, LIST_B + 8));
    if (!vecCount) alu(SUB, R10, R11);
    cvtsi2sd(1, R10), ucomisd(1, 0), miss.push_back(jcc(BE));
    cvttsd2si(RCX, 0);
    if (set) mov(R10, RDX), alu(SUB, R10, R14), alui(SUB, R10, 1), alui(CMP, R10, 1), miss.push_back(jcc(A)), st8(mem(R11, RCX, 0), R10), mov(RAX, RDX);
    else ld8(RAX, mem(R11, RCX, 0)), lea(RAX, mem(R14, RAX, 0, 1));
    int done2 = jmp();
    patchHere(notList);
    alui(CMP, R10, (int32_t)K::Buf, false), miss.push_back(jcc(NE));
    if (set) alui(CMP, mem(R15, offsetof(VM, txn)), 0, false), miss.push_back(jcc(NE));
    if (set) numTest(RDX, R10), miss.push_back(jcc(E));  // (rax: the buffer)
    indexOf();
    ld(R10, mem(RAX, BUF_N)), cvtsi2sd(1, R10), ucomisd(1, 0), miss.push_back(jcc(BE));
    cvttsd2si(RCX, 0), ld(R11, mem(RAX, BUF_P)), ld8(R10, mem(RAX, BUF_ET));
    if (set) movq(2, RDX);
    std::vector<int> typeMiss, typeDone;
    for (char et : {'d', 'f', 'i', 'b', 'u'}) {
      alui(CMP, R10, et, false);
      int nx = jcc(NE);
      switch (et) {
        case 'd':
          if (set) st(mem(R11, RCX, 3), RDX), mov(RAX, RDX);
          else movsd(0, mem(R11, RCX, 3)), ucomisd(0, 0), typeMiss.push_back(jcc(P)), movqx(RAX, 0);
          break;
        case 'f':
          if (set) cvtsd2ss(2, 2), movss(mem(R11, RCX, 2), 2), mov(RAX, RDX);
          else movss(0, mem(R11, RCX, 2)), cvtss2sd(0, 0), ucomisd(0, 0), typeMiss.push_back(jcc(P)), movqx(RAX, 0);
          break;
        case 'i': case 'b':
          if (set) {
            cvttsd2si(RAX, 2);  // (0x8000...: a NaN or out of range, which neither check below passes)
            if (et == 'i') rr(0, 1, {0x63}, R10, RAX), alu(CMP, R10, RAX), typeMiss.push_back(jcc(NE));  // movsxd r10, eax
            else alui(CMP, RAX, 255), typeMiss.push_back(jcc(A));
            cvtsi2sd(3, RAX), ucomisd(2, 3), typeMiss.push_back(jcc(NE)), typeMiss.push_back(jcc(P));  // a fraction
            et == 'i' ? st32(mem(R11, RCX, 2), RAX) : st8(mem(R11, RCX, 0), RAX);
            mov(RAX, RDX);
          } else {
            et == 'i' ? lds32(RAX, mem(R11, RCX, 2)) : ld8(RAX, mem(R11, RCX, 0));
            cvtsi2sd(0, RAX), movqx(RAX, 0);
          }
          break;
        case 'u':
          if (set) {
            cvttsd2si(RAX, 2), mov(R10, RAX), shift(SHR, R10, 32), typeMiss.push_back(jcc(NE));  // (negative: high bits)
            cvtsi2sd(3, RAX), ucomisd(2, 3), typeMiss.push_back(jcc(NE)), typeMiss.push_back(jcc(P));
            st32(mem(R11, RCX, 2), RAX), mov(RAX, RDX);
          } else ld32(RAX, mem(R11, RCX, 2)), cvtsi2sd(0, RAX), movqx(RAX, 0);
          break;
      }
      typeDone.push_back(jmp());
      patchHere(nx);
    }
    for (int j : miss) patchHere(j);
    for (int j : typeMiss) patchHere(j);
    helper(set ? H_SETI : H_GETI), patchHere(done), patchHere(done2);
    for (int d : typeDone) patchHere(d);
  }
  // a.push(b): rdi = the value, rsi = the list. Unchecked (flags 1): a list, untyped, with no transaction open, as
  // tier 1's. Then the values' way and the bytes' (sub 1: the bytes' first); the other, and the method, out of line.
  void pushWay(bool bytes, bool isBool, std::vector<int>& nx) {  // r11: the list's address; rax = rsi after
    int at = bytes ? LIST_B : LIST_V;
    ld(R10, mem(R11, at + 8)), alu(CMP, R10, mem(R11, at + 16)), nx.push_back(jcc(AE));
    if (bytes) {
      mov(RCX, RDI), alu(SUB, RCX, R14), alui(SUB, RCX, 1);
      if (!isBool) alui(CMP, RCX, 1), nx.push_back(jcc(A));
      if (vecCount) ld(RAX, mem(R11, LIST_B)), st8(mem(RAX, R10, 0), RCX);
      else st8(mem(R10), RCX);
      alui(ADD, R10, 1);
    } else if (vecCount) ld(RAX, mem(R11, LIST_V)), st(mem(RAX, R10, 3), RDI), alui(ADD, R10, 1);
    else st(mem(R10), RDI), alui(ADD, R10, 8);
    st(mem(R11, at + 8), R10), mov(RAX, RSI);
  }
  void pushSlow(int ic) {  // the method, as tier 1's: window [list, value]
    auto live = saveLive();
    st(win(0), RSI), st(win(1), RDI), callWindow(1, S_push, false, ic, 0), restoreLive(live);
  }
  void listPush(Ins& i) {
    args({i.b, i.a});
    std::vector<int> miss, second;
    if (!(i.flags & 1)) {
      mov(RAX, RSI), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), miss.push_back(jcc(NE)), addr(R11, RSI);
      ld16(R10, mem(R11)), alui(CMP, R10, (int32_t)K::List, false), miss.push_back(jcc(NE));
      alui(CMP, mem(R15, offsetof(VM, txn)), 0, false), miss.push_back(jcc(NE));
    } else addr(R11, RSI);
    int c = R(i.b);
    bool first = i.sub, isBool = isConst(c) && ((V)kOf(c) == TRUE_ || (V)kOf(c) == FALSE_);
    pushWay(first, isBool, second);
    int back = cur();
    later([this, miss, second, first, isBool, back, ic = i.ic] {
      for (int j : second) patchHere(j);
      std::vector<int> slow = miss;
      pushWay(!first, isBool, slow);
      patchTo(jmp(), back);
      for (int j : slow) patchHere(j);
      pushSlow(ic), patchTo(jmp(), back);
    });
  }
  // A push whose bytes' end is carried (Passes::pushEnds): no reload of it; the new end is v's. Out of line: the
  // values' way, or the method, then the end read again.
  void pushEnd(Ins& i, int v) {
    addr(R11, getX(i.a, R11));
    u32 e = getX(i.args[0], R10), d = dstX(v);
    int c = R(i.b);
    alu(CMP, e, mem(R11, LIST_B + 16));
    int full = jcc(AE);
    imm(RCX, isConst(c) && (V)kOf(c) == TRUE_ ? 1 : 0), st8(mem(e), RCX);
    lea(d, mem(e, 1)), st(mem(R11, LIST_B + 8), d);
    putX(v, d);
    int back = cur();
    later([this, full, back, v, list = i.a, val = i.b, ic = i.ic] {
      patchHere(full);
      args({val, list}), addr(R11, RSI);
      std::vector<int> slow;
      pushWay(false, true, slow);
      int again = jmp();
      for (int j : slow) patchHere(j);
      pushSlow(ic);
      patchHere(again);
      u32 d2 = dstX(v), lr = getX(list, R11);
      addr(R11, lr), ld(d2, mem(R11, LIST_B + 8)), putX(v, d2);
      patchTo(jmp(), back);
    });
  }
  // rdi op rsi into rax, as tier 1's binop: inline when both are numbers, else rt_binop
  void binop(int op, int known) {
    if (op >= O_BAND || op == O_MOD) return (void)(imm(RDX, (uint64_t)op), helper(H_BINOP));
    std::vector<int> slow;
    for (u32 r = 0; r < 2; r++) if (!(known >> r & 1)) numTest(ARG[r]), slow.push_back(jcc(E));
    movq(0, RDI), movq(1, RSI);
    if (op <= O_DIV) sd(ARITH[op], 0, 1), movqx(RAX, 0);
    else fbool(op, 0, 1, RAX);
    if (slow.empty()) return;
    int done = jmp();
    for (int s : slow) patchHere(s);
    imm(RDX, (uint64_t)op), helper(H_BINOP), patchHere(done);
  }
  void epochIs(u32 e) { ld(R10, mem(R15, POFF)), alui(CMP, mem(R10, 0), (int32_t)e, false); }  // ZF: no poll ran code since epoch e
  void branch(Ins& i, int next) {
    int t = f.blocks[i.block].succ[0], fl = f.blocks[i.block].succ[1];
    Cnd cc;
    switch (i.sub) {
      case ir::C_ICMP: {
        static constexpr Cc ICC[] = {E, NE, L, LE, G, GE}, UCC[] = {E, NE, B, BE, A, AE};
        u32 a = getX(i.a, RAX);
        if (int c = R(i.b); isConst(c) && (int64_t)kOf(c) == (int32_t)kOf(c)) alui(CMP, a, (int32_t)kOf(c));
        else alu(CMP, a, getX(i.b, R10));
        cc = {(i.flags & 2 ? UCC : ICC)[i.k - O_EQ]};
        break;
      }
      case ir::C_CMP:
        if (i.flags == 3) { u32 a = getD(i.a, 0), b = getD(i.b, 1); cc = fcnd((int)i.k, a, b); break; }
        {  // tier 1's compareCond: inline when both are numbers, else rt_binop and a truth test
          args({i.a, i.b});
          std::vector<int> slow;
          for (u32 r = 0; r < 2; r++) if (!(i.flags >> r & 1)) numTest(ARG[r]), slow.push_back(jcc(E));
          movq(0, RDI), movq(1, RSI);
          jumpIfNot(fcnd((int)i.k, 0, 1), fl), branchTo(jmp(), t);
          for (int s : slow) patchHere(s);
          imm(RDX, (uint64_t)i.k), helper(H_BINOP), alui(AND, RAX, -2), alu(CMP, RAX, R14), cc = {NE};
        }
        break;
      case ir::C_TRUTHY: { u32 a = getX(i.a, RAX); mov(RAX, a), alui(AND, RAX, -2), alu(CMP, RAX, R14), cc = {NE}; break; }
      case ir::C_NONNIL: alu(CMP, getX(i.a, RAX), R14), cc = {NE}; break;
      case ir::C_ISNUM:
        if (int a = R(i.a); !isConst(a) && loc[a].k == Loc::D) {  // (a slot read into a vector register: types())
          // a number is ordered with itself; a NaN may be one too (not tagged), which the bits tell, out of line
          u32 d = (u32)loc[a].n;
          ucomisd(d, d);
          int nan = jcc(P), back = cur();
          later([this, nan, back, d, fl] { patchHere(nan), movqx(RAX, d), notr(RAX), test(RAX, R14), branchTo(jcc(E), fl), patchTo(jmp(), back); });
          if (t != next) branchTo(jmp(), t);
          return;
        }
        numTest(getX(i.a, R11)), cc = {NE};
        break;
      case ir::C_NEBITS:
        if (int a = R(i.a); !isConst(a) && loc[a].k == Loc::D && !isNum((V)i.k)) {  // (ABSENT, of a slot read: types())
          // a number is ordered with itself, so not k's bits; a NaN is compared out of line
          u32 d = (u32)loc[a].n;
          ucomisd(d, d);
          int nan = jcc(P), back = cur();
          later([this, nan, back, d, fl, bits = (uint64_t)i.k] {
            patchHere(nan), movqx(RAX, d), imm(R10, bits), alu(CMP, RAX, R10), branchTo(jcc(E), fl), patchTo(jmp(), back);
          });
          if (t != next) branchTo(jmp(), t);
          return;
        }
        {
          u32 x = getX(i.a, RAX);
          imm(R10, (uint64_t)i.k), alu(CMP, x, R10), cc = {NE};
        }
        break;
      case ir::C_NONZERO: { u32 a = getX(i.a, RAX); test(a, a), cc = {i.flags & 1 ? E : NE}; break; }  // (flags 1: zero)
      case ir::C_ORDERED: {  // two at a time: unordered (PF) if either is a NaN
        size_t n = i.args.size();
        for (size_t j = 0; j < n; j += 2) {
          u32 a = getD(i.args[j], 0), b = j + 1 < n ? getD(i.args[j + 1], 1) : a;
          ucomisd(a, b), branchTo(jcc(P), fl);
        }
        cc = {E, 3};
        break;
      }
      case ir::C_WHOLE: {  // converts back to itself (not a NaN, no fraction), and its top 11 bits are all one sign
        u32 x = getD(i.a, 0);
        cvttsd2si(RAX, x), xorpd(1, 1), cvtsi2sd(1, RAX), ucomisd(x, 1);
        if (i.flags & 1) { branchTo(jcc(P), fl), cc = {E}; break; }  // (-2^63 <= a < 2^63: out of range converts to -2^63)
        branchTo(jcc(NE), fl), branchTo(jcc(P), fl);
        shift(SAR, RAX, 53), alui(ADD, RAX, 1), alui(CMP, RAX, 1), cc = {BE};
        break;
      }
      case ir::C_BOOL: { u32 a = getX(i.a, RAX); mov(RAX, a), alu(SUB, RAX, R14), alui(SUB, RAX, 1), alui(CMP, RAX, 1), cc = {BE}; break; }
      case ir::C_HDR: {
        u32 a = getX(i.a, R11);
        mov(RAX, a), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), branchTo(jcc(NE), fl), addr(RAX, a), ld(R10, mem(RAX));
        alu(CMP, R10, getX(i.b, R11)), cc = {E};
        break;
      }
      case ir::C_NOTXN: alui(CMP, mem(R15, offsetof(VM, txn)), 0, false), cc = {E}; break;
      case ir::C_BUFET: {  // an object, a buffer, of that type
        u32 a = getX(i.a, R11);
        mov(RAX, a), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), branchTo(jcc(NE), fl), addr(RAX, a);
        ld8(R10, mem(RAX)), alui(CMP, R10, (int32_t)K::Buf, false), branchTo(jcc(NE), fl);
        ld8(R10, mem(RAX, BUF_ET)), alui(CMP, R10, (int32_t)i.k, false), cc = {E};
        break;
      }
      case ir::C_CLASS: {  // (a reload keeps the Class)
        u32 a = getX(i.a, R11);
        mov(RAX, a), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), branchTo(jcc(NE), fl), addr(RAX, a);
        ld8(R10, mem(RAX)), alui(CMP, R10, (int32_t)K::Inst, false), branchTo(jcc(NE), fl);
        ld(R10, mem(RAX, INST_CLS)), imm(R11, (uint64_t)i.k), alu(CMP, R10, R11), cc = {E};
        break;
      }
      case ir::C_CLASS_ID: case ir::C_VEC: {
        u32 a = getX(i.a, R11);
        mov(RAX, a), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), branchTo(jcc(NE), fl), addr(RAX, a);
        ld8(R10, mem(RAX)), alui(CMP, R10, (int32_t)(i.sub == ir::C_VEC ? K::Buf : K::Class), false), branchTo(jcc(NE), fl);
        if (i.sub == ir::C_VEC) {
          ld16(R10, mem(RAX, offsetof(Buf, et))), alui(CMP, R10, 'f', false), branchTo(jcc(NE), fl);
          if (i.flags & 2) ld8(R10, mem(RAX, 1)), alui(AND, R10, FROZEN, false), branchTo(jcc(NE), fl);
          ld(R10, mem(RAX, offsetof(Buf, n))), alui(CMP, R10, (int32_t)i.k);
          cc = {i.flags & 1 ? AE : E};
        } else {
          ld32(R10, mem(RAX, offsetof(Class, id))), alui(CMP, R10, (int32_t)i.k, false);
          cc = {E};
        }
        break;
      }
      case ir::C_ETYPE: {  // (kind and flags in one halfword, then the etype)
        u32 a = getX(i.a, R11);
        mov(RAX, a), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), branchTo(jcc(NE), fl), addr(RAX, a);
        ld16(R10, mem(RAX)), alui(CMP, R10, (int32_t)i.k2 | 1 << 8, false), branchTo(jcc(NE), fl);
        imm(R10, (uint64_t)i.k), alu(CMP, R10, mem(RAX, i.k2 == (int64_t)K::List ? LIST_ETYPE : MAP_ETYPE)), cc = {E};
        break;
      }
      case ir::C_KIND: {
        u32 a = getX(i.a, R11);
        mov(RAX, a), shift(SHR, RAX, 50), alui(CMP, RAX, 0x3fff, false), branchTo(jcc(NE), fl), addr(RAX, a);
        i.flags & 1 ? ld16(R10, mem(RAX)) : ld8(R10, mem(RAX));
        alui(CMP, R10, (int32_t)i.k, false), cc = {E};
        break;
      }
      case ir::C_INBOUNDS: {
        if (i.flags & 1) { u32 x = getX(i.a, RAX), n = getX(i.b, R10); alu(CMP, x, n), cc = {B}; break; }  // (unsigned: no negatives)
        u32 x = getD(i.a, 0), n = getD(i.b, 1);
        xorpd(2, 2), ucomisd(x, 2), branchTo(jcc(B), fl);  // below 0, or a NaN
        ucomisd(n, x), cc = {A};                            // (unordered: not above)
        break;
      }
      case ir::C_ENTRY: if (t != next) branchTo(jmp(), t); return;
      case ir::C_EPOCH:  // (no way to pass 2: nothing to check)
        if (fl < 0) { if (t != next) branchTo(jmp(), t); return; }
        epochIs((u32)i.k), cc = {E};
        break;
      case ir::C_POLL: {  // the safepoint, then (if it ran) whether it ran code: both out of line
        alui(CMP, mem(R15, 0), 0, false);
        int go = jcc(NE), back = cur();
        if (fl < 0) later([this, go, back] { patchHere(go), helper(H_POLL), patchTo(jmp(), back); });
        else later([this, go, back, fl, epoch = (u32)i.k] { patchHere(go), helper(H_POLL), epochIs(epoch), branchTo(jcc(NE), fl), patchTo(jmp(), back); });
        if (t != next) branchTo(jmp(), t);
        return;
      }
      default: no("a condition");
    }
    if (t == next) jumpIfNot(cc, fl);
    else if (fl == next) jumpIf(cc, t);
    else jumpIf(cc, t), branchTo(jmp(), fl);
  }
  void phiMoves(int b, int s) {
    if (s < 0) return;
    auto ps = phis(s);
    if (ps.empty()) return;
    int idx = int(std::find(f.blocks[s].preds.begin(), f.blocks[s].preds.end(), b) - f.blocks[s].preds.begin());
    std::vector<Move> ms;
    for (int ph : ps) if (loc[ph].k != Loc::NONE) ms.push_back({loc[ph], R(f.ins[ph].args[idx]), {}});
    parallel(ms);
  }
  // The frame: rbp, then the callee-saved registers used, then (from rsp up) the window, the save area, the spills
  int frame() { return (((spillBase() + spills) * 8 + 15) & ~15) + ((maxX * 8 + 15) & ~15); }
  void epilogue() {
    for (int j = 0; j < maxX; j++) ld(m.xc.r[j], mem(RBP, -8 * (j + 1)));
    leave(), ret();
  }
  // OSR's stub, ahead of the prologue, run in place of the rest of a tier-1 frame's loop safepoint (gen_x64.h
  // loopBack): what the entry reads (OSRLOAD) from tier 1's homes (rbx, r12, r13: variables 19..21) and frame slots to
  // vm->osrBuf, then tier 1's caller's registers back, and its frame gone. The prologue then makes this code's frame
  // in its place, as if called.
  std::map<int, int> osrAt;
  void osrStub() {
    std::vector<int> toPrologue;
    for (auto [loop, block] : f.osrEntries) {
      std::vector<int> values;
      for (int v : f.blocks[block].code)
        if (f.ins[v].op == ir::OSRLOAD && f.fwd[v] < 0 && f.ins[v].k >= 0) values.push_back(v);
      if (values.size() + 1 > OSRMAX) no("OSR: too many values live at the loop's top");
      k.osrAt.push_back({loop, cur()});
      sti(mem(R15, OSROFF), 0);
      sti(mem(R15, OSROFF + 8), loop);
      for (size_t j = 0; j < values.size(); ++j) {
        int var = (int)f.ins[values[j]].k, at = 8 * (int)(j + 1);
        osrAt[values[j]] = at;
        M slot = mem(R15, OSROFF + 8 + at);
        if (var >= 1000) ld(RAX, mem(RSP, 8 * (var - 1000))), st(slot, RAX);
        else if (var >= 19 && var < 19 + (int)m.xc.n) st(slot, m.xc.r[var - 19]);
        else no("OSR: a value tier 1 keeps elsewhere");
      }
      for (int j = 0; j < f.osrPairs; j++) ld(m.xc.r[j], mem(RBP, -8 * (j + 1)));
      leave();
      toPrologue.push_back(jmp());
    }
    for (int branch : toPrologue) patchHere(branch);
  }
  void prologue() {
    here = 0;  // (the parameters' copies: copied())
    for (u32 g : f.guard) numTest(ARG[g]), deopts.push_back(jcc(E));
    int bytes = frame();
    push(RBP), mov(RBP, RSP);
    if (bytes) alui(SUB, RSP, bytes);
    for (int j = 0; j < maxX; j++) st(mem(RBP, -8 * (j + 1)), m.xc.r[j]);
    if (anyCall) {
      alu(CMP, RSP, mem(R15, offsetof(VM, limit)));
      int ok = jcc(AE);
      callH(H_STACK), patchHere(ok);
    }
    std::vector<Move> ms;  // the arguments, from rdi.. (and the window) into their places
    std::vector<std::pair<int, int>> window;
    for (int v : f.blocks[0].code)
      if (f.ins[v].op == ir::PARAM && loc[v].k != Loc::NONE) {
        Loc in{Loc::X, (int)ARG[f.ins[v].k < ARG_REGS ? f.ins[v].k : 0]};
        if (f.ins[v].k < ARG_REGS) {
          ms.push_back({loc[v], -1, in});
          if (copyReg[v] >= 0) ms.push_back({{ty[v] == ir::NUM ? Loc::D : Loc::X, copyReg[v]}, -1, in});
        } else window.push_back({v, (int)f.ins[v].k});
      }
    moves(ms);  // then the window's (r11, which nothing allocated or those moves touch)
    for (auto& [v, n] : window) ld(RAX, mem(R11, 8 * n)), putX(v, RAX);
    if (anyTry) for (auto& [var, j] : copyAt) sti(slot(copyBase + j), 0);  // (a copy not made yet: 0)
  }

  // Where two ways meet goes right after the likely one when the other is marked unlikely, which then jumps back; a
  // branch whose false way is cold runs on into its true way (as lower_a64.h's).
  void chain() {
    std::vector<int> out;
    std::vector<char> done(f.blocks.size(), 0);
    for (int b : order)
      for (int c = b; c >= 0 && !done[c];) {
        out.push_back(c), done[c] = 1;
        int s = f.blocks[c].succ[0], fl = f.blocks[c].succ[1];
        bool go = s >= 0 && at[s] >= 0 && !done[s] && f.blocks[s].cold == f.blocks[c].cold && !f.blocks[s].landing;
        if (go && fl >= 0) go = f.blocks[fl].cold && !f.blocks[c].cold;
        else if (go) for (int p : f.blocks[s].preds) go = go && (p == c || (f.blocks[p].unlikely && !f.blocks[c].unlikely));
        c = go ? s : -1;
      }
    order = out;
    for (int j = 0; j < (int)order.size(); j++) at[order[j]] = j;
  }
  // A block that is only a test of values it has (a loop's head): a jump to it from elsewhere makes the phi moves
  // and the test itself, so the back-edge is the loop's one branch.
  int testOnly(int s) {
    for (int steps = 0; steps < 4; steps++) {
      auto& c = f.blocks[s].code;
      for (size_t j = 0; j + 1 < c.size(); j++) if (f.fwd[c[j]] < 0 && (f.ins[c[j]].op != ir::PHI || steps)) return -1;
      Ins& t = f.ins[c.back()];
      if (t.op == ir::BRANCH && (t.sub == ir::C_ICMP || (t.sub == ir::C_CMP && t.flags == 3)) && f.blocks[s].succ[1] >= 0) return s;
      int nx = f.blocks[s].succ[0];
      if (t.op != ir::JMP || nx < 0 || f.blocks[nx].preds.size() != 1 || !phis(nx).empty()) return -1;
      s = nx;
    }
    return -1;
  }
  Code run() {
    prepare();
    if (!::optSwitch("WIKA_OPT_NOCHAIN")) chain();
    hoistConsts(), windows(), intervals(), allocate();
    if (spillBase() + spills > 0x0fffffff / 8) no("a frame that large");
    if (getenv("WIKA_OPT_IR")) dump();
    line = f.ins.size() > 1 ? f.ins[1].line : 0;
    if (f.osrBlock >= 0) osrStub();
    prologue();
    std::vector<int> start(f.blocks.size(), -1);
    for (size_t oi = 0; oi < order.size(); oi++) {
      int b = order[oi], next = oi + 1 < order.size() ? order[oi + 1] : -1;
      start[b] = cur();
      for (int v : f.blocks[b].code) if (f.fwd[v] < 0) emit(v, next);
    }
    for (size_t j = 0; j < laters.size(); j++) here = laters[j].here, line = laters[j].line, laters[j].f();
    for (auto [end, b] : fix) patchTo(end, start[b]);
    if (!f.guard.empty()) {  // the deopt jump (to the tier-1 body) goes last, 8-aligned; tier2() fills in its target
      while (k.c.size() % 8) k.c.push_back(0xcc);
      for (int d : deopts) patchHere(d);
      for (uint8_t x : {0xe9, 0, 0, 0, 0, 0xcc, 0xcc, 0xcc}) k.c.push_back(x);
    }
    return std::move(k);
  }
};
}  // namespace lower

inline Code lowerX64(ir::Func& f) { return lower::Lower(f).run(); }
