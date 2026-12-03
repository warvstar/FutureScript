// x86_64 encoders: gen_x64.h and arch_x64.cpp emit code with these (checked against the system assembler:
// tools/x64check.cpp). Asm<D> appends to D::code(), calling D::insBegin() at each instruction's first byte. Branches
// are always rel32, and an instruction that branches returns where it ends: its rel32 is the 4 bytes before (see rel).
#pragma once
#include "wika.h"
#include <cstring>
#include <initializer_list>

namespace x64 {
enum Reg : u32 { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15, NOREG = 99 };
enum Cc : u32 { O, NO, B, AE, E, NE, BE, A, S, NS, P, NP, L, GE, LE, G };
enum Alu : u32 { ADD, OR, ADC, SBB, AND, SUB, XOR, CMP };
enum Shift : u32 { SHL = 4, SHR = 5, SAR = 7 };
enum Sd : uint8_t { SQRTSD = 0x51, ADDSD = 0x58, MULSD = 0x59, SUBSD = 0x5c, DIVSD = 0x5e };
struct M { u32 base, index = NOREG, scale = 0; int32_t disp = 0; bool rip = false; };  // [base + index << scale + disp]
inline M mem(u32 base, int32_t disp = 0) { return {base, NOREG, 0, disp}; }
inline M mem(u32 base, u32 index, u32 scale, int32_t disp = 0) { return {base, index, scale, disp}; }
inline M ripRel() { return {NOREG, NOREG, 0, 0, true}; }  // [rip + rel32], patched like a branch
inline void rel(Word* end, int32_t d) { memcpy(end - 4, &d, 4); }  // a branch ending at end: its displacement

template <class D> struct Asm {
  std::vector<Word>& out() { return static_cast<D*>(this)->code(); }
  int pos() { return (int)out().size(); }
  void b(uint8_t x) { out().push_back(x); }
  void d32(u32 x) { for (int i = 0; i < 4; i++) b(uint8_t(x >> 8 * i)); }
  void start() { static_cast<D*>(this)->insBegin(); }
  // REX: w a 64-bit operand; r extends ModRM.reg, x SIB.index, bb ModRM.rm or SIB.base. byteRegs: a byte operand in
  // spl..dil needs a REX, even an empty one (without it the encoding means ah..bh)
  void rex(bool w, u32 r, u32 x, u32 bb, bool byteRegs = false) {
    uint8_t v = uint8_t(0x40 | w << 3 | (r >> 3 & 1) << 2 | (x >> 3 & 1) << 1 | (bb >> 3 & 1));
    if (v != 0x40 || byteRegs) b(v);
  }
  void modrm(u32 reg, M m, bool wide = false) {  // wide: no disp8 (EVEX scales it)
    if (m.rip) return b(uint8_t((reg & 7) << 3 | 5)), d32(0);
    u32 base = m.base & 7;
    int mod = m.disp == 0 && base != 5 ? 0 : m.disp >= -128 && m.disp < 128 && !(wide && m.disp) ? 1 : 2;  // (rbp, r13 as a base need a disp)
    if (m.index != NOREG || base == 4) {  // rsp, r12 as a base need a SIB byte
      b(uint8_t(mod << 6 | (reg & 7) << 3 | 4));
      b(uint8_t(m.scale << 6 | (m.index == NOREG ? 4 : m.index & 7) << 3 | base));
    } else b(uint8_t(mod << 6 | (reg & 7) << 3 | base));
    if (mod == 1) b(uint8_t(m.disp));
    else if (mod == 2) d32(u32(m.disp));
  }
  // An instruction: [prefix] [REX] opcode bytes, ModRM with reg and a register (rr) or memory (rm) operand
  void rr(int pre, bool w, std::initializer_list<uint8_t> op, u32 reg, u32 rm, bool byteRegs = false) {
    start();
    if (pre) b(uint8_t(pre));
    rex(w, reg, 0, rm, byteRegs && ((reg >= 4 && reg < 8) || (rm >= 4 && rm < 8)));
    for (uint8_t o : op) b(o);
    b(uint8_t(0xc0 | (reg & 7) << 3 | (rm & 7)));
  }
  void rm(int pre, bool w, std::initializer_list<uint8_t> op, u32 reg, M m, bool byteReg = false) {
    start();
    if (pre) b(uint8_t(pre));
    rex(w, reg, m.index == NOREG ? 0 : m.index, m.rip ? 0 : m.base, byteReg && reg >= 4 && reg < 8);
    for (uint8_t o : op) b(o);
    modrm(reg, m);
  }

  // ---- moves ----
  void mov(u32 d, u32 s) { if (d != s) rr(0, 1, {0x89}, s, d); }
  void mov32(u32 d, u32 s) { rr(0, 0, {0x89}, s, d); }  // (zero-extends: clears the upper half)
  void ld(u32 d, M m) { rm(0, 1, {0x8b}, d, m); }
  void st(M m, u32 s) { rm(0, 1, {0x89}, s, m); }
  void ld32(u32 d, M m) { rm(0, 0, {0x8b}, d, m); }   // zero-extends
  void st32(M m, u32 s) { rm(0, 0, {0x89}, s, m); }
  void lds32(u32 d, M m) { rm(0, 1, {0x63}, d, m); }  // movsxd
  void ld8(u32 d, M m) { rm(0, 0, {0x0f, 0xb6}, d, m); }   // movzx
  void ld16(u32 d, M m) { rm(0, 0, {0x0f, 0xb7}, d, m); }  // movzx
  void st8(M m, u32 s) { rm(0, 0, {0x88}, s, m, true); }
  void lea(u32 d, M m) { rm(0, 1, {0x8d}, d, m); }
  void movi(u32 d, uint64_t v) {
    if (v <= 0xffffffff) {  // mov r32, imm32 (zero-extends)
      start(), rex(0, 0, 0, d), b(uint8_t(0xb8 | (d & 7))), d32(u32(v));
    } else if ((int64_t)v == (int32_t)v) {  // mov r64, simm32
      start(), rex(1, 0, 0, d), b(0xc7), b(uint8_t(0xc0 | (d & 7))), d32(u32(v));
    } else {
      start(), rex(1, 0, 0, d), b(uint8_t(0xb8 | (d & 7)));
      for (int i = 0; i < 8; i++) b(uint8_t(v >> 8 * i));
    }
  }
  void sti(M m, int32_t v) { rm(0, 1, {0xc7}, 0, m), d32(u32(v)); }  // mov qword [m], simm32
  void sti32(M m, int32_t v) { rm(0, 0, {0xc7}, 0, m), d32(u32(v)); }  // mov dword [m], imm32

  // ---- integer arithmetic ----
  void alu(Alu op, u32 d, u32 s, bool w = true) { rr(0, w, {uint8_t(op * 8 + 1)}, s, d); }
  void alu(Alu op, u32 d, M m, bool w = true) { rm(0, w, {uint8_t(op * 8 + 3)}, d, m); }
  void alu(Alu op, M m, u32 s, bool w = true) { rm(0, w, {uint8_t(op * 8 + 1)}, s, m); }
  void alui(Alu op, u32 d, int32_t v, bool w = true) {
    bool small = v >= -128 && v < 128;
    rr(0, w, {uint8_t(small ? 0x83 : 0x81)}, op, d);
    small ? b(uint8_t(v)) : d32(u32(v));
  }
  void alui(Alu op, M m, int32_t v, bool w = true) {
    bool small = v >= -128 && v < 128;
    rm(0, w, {uint8_t(small ? 0x83 : 0x81)}, op, m);
    small ? b(uint8_t(v)) : d32(u32(v));
  }
  void test(u32 a, u32 c) { rr(0, 1, {0x85}, c, a); }
  void shift(Shift op, u32 d, uint8_t n) { rr(0, 1, {0xc1}, op, d), b(n); }
  void shiftCl(Shift op, u32 d) { rr(0, 1, {0xd3}, op, d); }  // d <<= cl (or >>), cl & 63
  void notr(u32 d) { rr(0, 1, {0xf7}, 2, d); }
  void bt(u32 d, uint8_t bit) { rr(0, 1, {0x0f, 0xba}, 4, d), b(bit); }
  void bts(u32 d, uint8_t bit) { rr(0, 1, {0x0f, 0xba}, 5, d), b(bit); }
  void btc(u32 d, uint8_t bit) { rr(0, 1, {0x0f, 0xba}, 7, d), b(bit); }
  void setcc(Cc c, u32 d) { rr(0, 0, {0x0f, uint8_t(0x90 | c)}, 0, d, true); }
  void movzx8(u32 d, u32 s) { rr(0, 0, {0x0f, 0xb6}, d, s, true); }
  void and8(u32 d, u32 s) { rr(0, 0, {0x20}, s, d, true); }
  void or8(u32 d, u32 s) { rr(0, 0, {0x08}, s, d, true); }
  // value boxes, with r14 = QNAN: an object's address (its low 48 bits), and the object it addresses
  void addr(u32 d, u32 s) { mov(d, s), shift(SHL, d, 16), shift(SHR, d, 16); }
  void boxPtr(u32 d) { alu(OR, d, R14), bts(d, 63); }

  // ---- branches and calls: each returns where it ends (rel32 just before) ----
  int jmp() { start(), b(0xe9), d32(0); return pos(); }
  int jcc(Cc c) { start(), b(0x0f), b(uint8_t(0x80 | c)), d32(0); return pos(); }
  int call() { start(), b(0xe8), d32(0); return pos(); }
  void call(u32 r) { rr(0, 0, {0xff}, 2, r); }
  void call(M m) { rm(0, 0, {0xff}, 2, m); }
  void jmp(u32 r) { rr(0, 0, {0xff}, 4, r); }
  void jmp(M m) { rm(0, 0, {0xff}, 4, m); }
  void push(u32 r) { start(), rex(0, 0, 0, r), b(uint8_t(0x50 | (r & 7))); }
  void pop(u32 r) { start(), rex(0, 0, 0, r), b(uint8_t(0x58 | (r & 7))); }
  void ret() { start(), b(0xc3); }
  void leave() { start(), b(0xc9); }
  void int3() { start(), b(0xcc); }
  void nop() { start(), b(0x90); }

  // ---- SSE2 scalar doubles ----
  void movq(u32 x, u32 r) { rr(0x66, 1, {0x0f, 0x6e}, x, r); }    // xmm x = r's bits
  void movd(u32 x, u32 r) { rr(0x66, 0, {0x0f, 0x6e}, x, r); }    // xmm x = r's low 32 bits
  void movqx(u32 r, u32 x) { rr(0x66, 1, {0x0f, 0x7e}, x, r); }   // r = xmm x's bits
  void movdx(u32 r, u32 x) { rr(0x66, 0, {0x0f, 0x7e}, x, r); }   // r = xmm x's low 32 bits
  void sd(Sd op, u32 x, u32 y) { rr(0xf2, 0, {0x0f, op}, x, y); }  // x = x op y (sqrt: x = sqrt(y))
  void ucomisd(u32 x, u32 y) { rr(0x66, 0, {0x0f, 0x2e}, x, y); }
  void ucomiss(u32 x, u32 y) { rr(0, 0, {0x0f, 0x2e}, x, y); }
  void xorpd(u32 x, u32 y) { rr(0x66, 0, {0x0f, 0x57}, x, y); }
  void cvtsi2sd(u32 x, u32 r) { rr(0xf2, 1, {0x0f, 0x2a}, x, r); }   // x = (double)(int64) r
  void cvttsd2si(u32 r, u32 x) { rr(0xf2, 1, {0x0f, 0x2c}, r, x); }  // r = (int64) x, truncating (0x8000... if out of range)
  void ss(Sd op, u32 x, u32 y) { rr(0xf3, 0, {0x0f, op}, x, y); }  // the single's (an f32 in the low 32 bits)
  void cvtss2sd(u32 x, u32 y) { rr(0xf3, 0, {0x0f, 0x5a}, x, y); }
  void cvtsd2ss(u32 x, u32 y) { rr(0xf2, 0, {0x0f, 0x5a}, x, y); }
  void movsd(u32 x, M m) { rm(0xf2, 0, {0x0f, 0x10}, x, m); }
  void movsd(M m, u32 x) { rm(0xf2, 0, {0x0f, 0x11}, x, m); }
  void movapd(u32 x, u32 y) { rr(0x66, 0, {0x0f, 0x28}, x, y); }
  void floorsd(u32 x, u32 y) { rr(0x66, 0, {0x0f, 0x3a, 0x0b}, x, y), b(9); }  // roundsd x, y, 9: floor (SSE4.1)
  void floorss(u32 x, u32 y) { rr(0x66, 0, {0x0f, 0x3a, 0x0a}, x, y), b(9); }  // roundss x, y, 9: a single's floor

  // ---- AVX: packed doubles, 4 at once (width 256: VEX, ymm0..15) or 8 (512: EVEX, zmm0..31). pp 1: 66; mm 1: 0F,
  // 2: 0F38. v: the second source (vvvv; 0 when there is none). X, B: the index's and base's (or rm's) upper bits. ----
  bool evex = false;  // 128 and 256 as EVEX too (registers 16..31): AVX-512's code
  void vpre(int width, u32 pp, u32 mm, bool w, u32 reg, u32 v, bool X, bool B, u32 aaa = 0) {
    start();
    if (width == 512 || evex) {
      b(0x62), b(uint8_t(!(reg >> 3 & 1) << 7 | !X << 6 | !B << 5 | !(reg >> 4 & 1) << 4 | mm));
      b(uint8_t(w << 7 | (~v & 15) << 3 | 4 | pp)), b(uint8_t((width == 512 ? 2 : width == 256) << 5 | !(v >> 4 & 1) << 3 | aaa));
    } else {
      b(0xc4), b(uint8_t(!(reg >> 3 & 1) << 7 | !X << 6 | !B << 5 | mm));
      b(uint8_t(w << 7 | (~v & 15) << 3 | (width == 256) << 2 | pp));
    }
  }
  void vrr(int width, u32 pp, u32 mm, bool w, uint8_t op, u32 reg, u32 v, u32 r, u32 aaa = 0) {
    vpre(width, pp, mm, w, reg, v, (width == 512 || evex) && (r >> 4 & 1), r >> 3 & 1, aaa), b(op), b(uint8_t(0xc0 | (reg & 7) << 3 | (r & 7)));
  }
  void vrm(int width, u32 pp, u32 mm, bool w, uint8_t op, u32 reg, u32 v, M m, u32 aaa = 0) {
    vpre(width, pp, mm, w, reg, v, m.index != NOREG && (m.index >> 3 & 1), !m.rip && (m.base >> 3 & 1), aaa), b(op), modrm(reg, m, width == 512 || evex);
  }
  void vpd(int width, uint8_t op, u32 d, u32 a, u32 c) { vrr(width, 1, 1, width == 512, op, d, a, c); }  // 58 add, 59 mul, 5c sub, 5e div
  void vps(int width, uint8_t op, u32 d, u32 a, u32 c) { vrr(width, 0, 1, 0, op, d, a, c); }
  void vsqrtpd(int width, u32 d, u32 a) { vrr(width, 1, 1, width == 512, 0x51, d, 0, a); }
  void vxorpd(int width, u32 d, u32 a, u32 c) { width == 512 ? vrr(width, 1, 1, 1, 0xef, d, a, c) : vrr(width, 1, 1, 0, 0x57, d, a, c); }  // (512: vpxorq)
  void vmovupd(int width, u32 x, M m) { vrm(width, 1, 1, width == 512, 0x10, x, 0, m); }
  void vmovupd(int width, M m, u32 x) { vrm(width, 1, 1, width == 512, 0x11, x, 0, m); }
  void vbroadcastsd(int width, u32 x, M m) { vrm(width, 1, 2, width == 512, 0x19, x, 0, m); }
  void vbroadcastss(int width, u32 x, M m) { vrm(width, 1, 2, 0, 0x18, x, 0, m); }
  // masks: each lane all ones or all zeros (256: as vcmppd makes them; 512: made from k1, and back to k1 to blend)
  // vcmppd's predicates: false when unordered (a NaN) but for O_NE
  void vcmppd(int width, int op, u32 d, u32 a, u32 c) {
    static const uint8_t PRED[] = {0x00, 0x04, 0x01, 0x02, 0x0e, 0x0d};  // O_EQ..O_GE: EQ_OQ NEQ_UQ LT_OS LE_OS GT_OS GE_OS
    if (width == 512) vrr(512, 1, 1, 1, 0xc2, 1, a, c), b(PRED[op - O_EQ]), vrr(512, 2, 2, 1, 0x38, d, 0, 1);  // k1; vpmovm2q
    else vrr(width, 1, 1, 0, 0xc2, d, a, c), b(PRED[op - O_EQ]);
  }
  // d = each lane of mask m set ? t : f
  void vblend(int width, u32 d, u32 m, u32 t, u32 f) {
    if (width == 512) vrr(512, 2, 2, 1, 0x39, 1, 0, m), vrr(512, 1, 2, 1, 0x65, d, f, t, 1);  // vpmovq2m k1; vblendmpd {k1}
    else vrr(width, 1, 3, 0, 0x4b, d, f, t), b(uint8_t((m & 15) << 4));                    // vblendvpd (is4)
  }
  // 0 and, 1 and not (~a & c), 2 or
  void vlogic(int width, int op, u32 d, u32 a, u32 c) {
    static const uint8_t PD[] = {0x54, 0x55, 0x56}, Q[] = {0xdb, 0xdf, 0xeb};
    width == 512 ? vrr(512, 1, 1, 1, Q[op], d, a, c) : vrr(width, 1, 1, 0, PD[op], d, a, c);
  }
  // NZ: some lane of x has the bits of q (QNAN) set: a boxed value, no number (t: a scratch register)
  void vanyboxed(int width, u32 x, u32 q, u32 t) {
    vlogic(width, 0, t, x, q);
    if (width == 512) vrr(512, 1, 2, 1, 0x29, 1, t, q), start(), b(0xc5), b(0xf8), b(0x98), b(0xc9);  // vpcmpeqq k1; kortestw k1, k1
    else vrr(width, 1, 2, 0, 0x29, t, t, q), vrr(width, 1, 2, 0, 0x17, t, 0, t);                     // vpcmpeqq; vptest
  }
  // other element types, widened to doubles exactly (an f32 NaN made the one NaN, as the scalar code: q, a vector of
  // it; t: a scratch register). half: the width of half a vector (the f32s' or i32s' width)
  void vcvtps2pd(int width, u32 d, M m) { vrm(width, 0, 1, 0, 0x5a, d, 0, m); }
  void vcvtdq2pd(int width, u32 d, M m) { vrm(width, 2, 1, 0, 0xe6, d, 0, m); }
  void vcvtdq2pd(int width, u32 d, u32 s) { vrr(width, 2, 1, 0, 0xe6, d, 0, s); }
  void vcvtudq2pd(int width, u32 d, M m) { vrm(width, 2, 1, 0, 0x7a, d, 0, m); }  // (512 only)
  void vpmovzxbd(int width, u32 d, M m) { vrm(width, 1, 2, 0, 0x31, d, 0, m); }
  void vcvtpd2ps(int width, u32 d, u32 s) { vrr(width, 1, 1, width == 512, 0x5a, d, 0, s); }
  void vmovups(int width, M m, u32 x) { vrm(width, 0, 1, 0, 0x11, x, 0, m); }
  void vmovups(int width, u32 x, M m) { vrm(width, 0, 1, 0, 0x10, x, 0, m); }
  void vcanonps(int width, u32 d, u32 q, u32 t) {
    if (width == 512) vrr(512, 0, 1, 0, 0xc2, 1, d, d), b(3), vrr(512, 1, 2, 0, 0x65, d, d, q, 1);
    else vrr(width, 0, 1, 0, 0xc2, t, d, d), b(3), vrr(width, 1, 3, 0, 0x4a, d, d, q), b(uint8_t((t & 15) << 4));
  }
  void vcanon(int width, u32 d, u32 q, u32 t) {
    if (width == 512) vrr(512, 1, 1, 1, 0xc2, 1, d, d), b(3), vrr(512, 1, 2, 1, 0x65, d, d, q, 1);  // vcmpunordpd k1; vblendmpd
    else vrr(width, 1, 1, 0, 0xc2, t, d, d), b(3), vblend(width, d, t, q, d);
  }
  // AVX-512's masks in k registers (k1..k7): a compare into one, and, and not (~a & c), or, not; a blend under one; a
  // store of the lanes it has
  void kcmppd(u32 k, int op, u32 a, u32 c) {
    static const uint8_t PRED[] = {0x00, 0x04, 0x01, 0x02, 0x0e, 0x0d};
    vrr(512, 1, 1, 1, 0xc2, k, a, c), b(PRED[op - O_EQ]);
  }
  void klogic(int op, u32 d, u32 a, u32 c) {  // 0 and, 1 and not, 2 or (VEX, whatever evex says)
    static const uint8_t OP[] = {0x41, 0x42, 0x45};
    bool e = evex;
    evex = false, vrr(256, 0, 1, 0, OP[op], d, a, c), evex = e;
  }
  void knot(u32 d, u32 a) { bool e = evex; evex = false, vrr(128, 0, 1, 0, 0x44, d, 0, a), evex = e; }
  void kblend(u32 d, u32 k, u32 t, u32 f) { vrr(512, 1, 2, 1, 0x65, d, f, t, k); }  // vblendmpd d {k}, f, t
  void vmovupdk(M m, u32 x, u32 k) { vrm(512, 1, 1, 1, 0x11, x, 0, m, k); }
  void vzeroupper() { start(), b(0xc5), b(0xf8), b(0x77); }
  void movss(u32 x, M m) { rm(0xf3, 0, {0x0f, 0x10}, x, m); }
  void movss(M m, u32 x) { rm(0xf3, 0, {0x0f, 0x11}, x, m); }
};
}  // namespace x64
