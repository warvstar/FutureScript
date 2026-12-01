// arm64's half of the native runtime (arch.h): switching stacks, entering a try's handler, branches and direct
// calls, and the code the runtime installs for itself (trampolines into JIT code, thunks, stubs).
#include "arch.h"
#if __aarch64__
using namespace a64;

// ---------------- try, stacks ----------------
__attribute__((naked)) void arch::enterHandler(Handler*, V, VM*) {
  asm("ldr x9, [x0, #8]\n mov sp, x9\n ldr x29, [x0, #16]\n ldr x26, [x0, #24]\n ldr x9, [x0, #32]\n"
      "mov x28, x2\n movz x27, #0x7ffc, lsl #48\n mov x0, x1\n br x9");
}
// A swap frame: 20 words, x19..x30 then d8..d15; x29 (the frame pointer) at word 10, x30 (where it returns) at 11.
#define SWAP_REGS(op) op " x19, x20, [sp]\n" op " x21, x22, [sp, #16]\n" op " x23, x24, [sp, #32]\n" op " x25, x26, [sp, #48]\n" \
  op " x27, x28, [sp, #64]\n" op " x29, x30, [sp, #80]\n" op " d8, d9, [sp, #96]\n" op " d10, d11, [sp, #112]\n"        \
  op " d12, d13, [sp, #128]\n" op " d14, d15, [sp, #144]\n"
__attribute__((naked)) void arch::swap(void**, void*) {
  asm("sub sp, sp, #160\n" SWAP_REGS("stp") "mov x9, sp\n str x9, [x0]\n mov sp, x1\n" SWAP_REGS("ldp") "add sp, sp, #160\n ret");
}
void* arch::swapFrame(uintptr_t* top, void (*entry)()) {
  uintptr_t* sp = top - 20;
  memset(sp, 0, 20 * sizeof *sp);
  sp[11] = (uintptr_t)entry;
  return sp;
}
uintptr_t* arch::swapFp(void* sp) { return (uintptr_t*)((uintptr_t*)sp)[10]; }

// ---------------- branches and calls ----------------
// A stub is one `b target`; a direct call one `bl`, to the body its stub leads to (relinked after each reload).
CodeUnit* arch::stubTarget(CodeUnit* stub) { return stub + (int32_t(*stub << 6) >> 6); }
void arch::linkCall(Word* ins, CodeUnit* site, const CodeUnit* to) { *ins |= u32(to - site) & 0x3ffffff; }
void arch::relinkCall(CodeUnit* site, const CodeUnit* to) {
  if (u32 bl = BL | (u32(to - site) & 0x3ffffff); *site != bl) jitWrite(site, &bl, 1);
}
// The hot-reload primitive: rewrite one `b target` instruction in place (single aligned 4-byte store).
void patchStub(CodeUnit* s, void* target) {
  u32 b = B | (u32((CodeUnit*)target - s) & 0x3ffffff);
  jitWrite(s, &b, 1);
}
void arch::fillTrap(CodeUnit* p, size_t bytes) {
  std::vector<u32> brk(bytes / 4, BRK);
  jitWrite(p, brk.data(), brk.size());
}

// ---------------- helpers whose arguments come as tier 1 passes them (x0..x7) ----------------
static void rt_hot(void* t, V a1, V a2, V a3, V a4, V a5, V a6, V a7) {  // a tier-1 body reached its call count
  u32 m = 0, i = 0;
  for (V a : {a1, a2, a3, a4, a5, a6, a7}) m |= u32(isNum(a)) << i++;
  tierUp(t, m);
}
// An extern fn: its thunk (ffiCode) puts the Ext* in x7 and branches here
static V rt_ffi(V a0, V a1, V a2, V a3, V a4, V a5, V a6, Ext* e) {
  volatile V a[] = {a0, a1, a2, a3, a4, a5, a6};  // on the stack, so string arguments stay alive
  return ffiCall(e, a);
}

// ---------------- the runtime's own code ----------------
CodeUnit* arch::trapCode;
static V (*enter)(void* code, const V* args, VM* vm);
CodeUnit* ffiCode(Ext* e) {  // x7 = e; b rt_ffi
  Code k{{ldr(16, 28, HOFF(H_FFI)), br(16)}, {}, {}, "<extern>", ""};
  for (u32 hw = 4; hw-- > 0;) k.c.insert(k.c.begin(), (hw ? movk : movz)(7, (uintptr_t)e >> (16 * hw) & 0xffff, hw));
  return jitInstall(k);
}
CodeUnit* staleThunk(int sym) {  // x1 = caller's return address (b from the stub leaves x30 intact)
  Code k{{mov(1, 30), movz(0, sym & 0xffff, 0), movk(0, (u32)sym >> 16, 1), ldr(16, 28, HOFF(H_STALE)), blr(16)}, {}, {}, "<stale>", ""};
  return jitInstall(k);
}
V vmEnter(void* code, V* args) { return enter(code, args, vm); }
static_assert(offsetof(VM, padTo) == PADOFF && offsetof(VM, padBuf) == PADOFF + 8);
void* padStub(int arity) {  // one per arity, shared by every function: what to call is in vm->padTo
  static Mutex mu;
  static void* made[66];
  Locked l(mu);
  void*& s = made[arity];
  if (s) return s;
  Code k{{addi(8, 28, PADOFF & 0xfff), addhi(8, 8, PADOFF >> 12), ldr(16, 8, 0), addi(8, 8, 8)}, {}, {}, "<arguments>", ""};  // x8 = vm->padBuf
  for (int i = 0; i < arity && i < 8; i++) k.c.push_back(ldr(i, 8, 8 * i));
  k.c.push_back(br(16));
  return s = jitInstall(k);
}
void arch::init() {
  vm->helpers[H_FFI] = (void*)rt_ffi, vm->helpers[H_HOT] = (void*)rt_hot;
  Code t{{ldr(16, 28, HOFF(H_UNDEF)), blr(16)}, {}, {}, "<undefined>", ""};
  trapCode = jitInstall(t);
  // enter(code, args, vm): x8 = args, read past the 8th (vmEnter: 8 values, or as many as the callee takes); save the callee-saved regs we pin (x26 stack limit, x27 QNAN, x28 VM), load args, call.
  Code e{{stp_pre(29, 30), addi(29, SP, 0), stp_pre(26, 27), stp_pre(28, 19), mov(9, 0), mov(28, 2), ldr(26, 28, 8),
          movz(27, 0x7ffc, 3), mov(10, 1)}, {}, {}, "<enter>", ""};
  for (u32 i = 0; i < 8; i++) e.c.push_back(ldr(i, 10, i * 8));
  for (u32 i : {mov(8, 10), blr(9), ldp_post(28, 19), ldp_post(26, 27), ldp_post(29, 30), RET}) e.c.push_back(i);
  enter = (V(*)(void*, const V*, VM*))jitInstall(e);
  // o.m as a value (rt.cpp boundMethod): x0 = the closure over [o, m]; m's code, with x0 = o (the window, x8, has
  // the closure first: never read there)
  Code b{{andaddr(9, 0), ldr(0, 9, CLO_ENV), ldr(16, 9, CLO_ENV + 8), andaddr(16, 16), ldr(16, 16, offsetof(Fn, code)), br(16)}, {}, {}, "<method value>", ""};
  boundCode = jitInstall(b);
}
#endif
