// x86_64's half of the native runtime (arch.h): switching stacks, entering a try's handler, branches and direct
// calls, and the code the runtime installs for itself (trampolines into JIT code, thunks, stubs). JIT code keeps the
// VM block in r15 and the NaN tag in r14, takes arguments in rdi, rsi, rdx, rcx, r8, r9 (System V's) and the rest
// from the window r11 points at, and returns in rax (docs/x86-64.md).
#include "arch.h"
#if __x86_64__
#include "x64.h"
using namespace x64;
namespace {
struct Raw : Asm<Raw> {  // code the runtime makes, outside any function's compile
  std::vector<Word> c;
  std::vector<Word>& code() { return c; }
  void insBegin() {}
  CodeUnit* install(const char* name) {
    Code k{std::move(c), {}, {}, name, ""};
    return jitInstall(k);
  }
};
constexpr u32 ARGS[6] = {RDI, RSI, RDX, RCX, R8, R9};
}  // namespace

// ---------------- try, stacks ----------------
__attribute__((naked)) void arch::enterHandler(Handler*, V, VM*) {
  asm("mov 8(%rdi), %rsp\n mov 16(%rdi), %rbp\n mov %rdx, %r15\n movabs $0x7ffc000000000000, %r14\n"
      "mov 32(%rdi), %rax\n mov %rsi, %rdi\n jmp *%rax");
}
// A swap frame: 8 words, r15 r14 r13 r12 rbx rbp, then where it returns (and a word that keeps the stack aligned).
__attribute__((naked)) void arch::swap(void**, void*) {
  asm("push %rbp\n push %rbx\n push %r12\n push %r13\n push %r14\n push %r15\n mov %rsp, (%rdi)\n mov %rsi, %rsp\n"
      "pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbx\n pop %rbp\n ret");
}
void* arch::swapFrame(uintptr_t* top, void (*entry)()) {  // (entry starts with the stack as a call leaves it)
  uintptr_t* sp = top - 8;
  memset(sp, 0, 8 * sizeof *sp);
  sp[6] = (uintptr_t)entry;
  return sp;
}
uintptr_t* arch::swapFp(void* sp) { return (uintptr_t*)((uintptr_t*)sp)[5]; }

// ---------------- branches and calls ----------------
// A stub is a `jmp rel32` at an 8-aligned address, padded to 8 bytes, which one aligned store rewrites; a direct call
// is a `call rel32` whose rel32 is 4-aligned (Gen::callDirect), rewritten by one aligned store. x86_64 keeps
// instruction fetch coherent with stores: nothing to flush.
static int32_t relTo(const CodeUnit* end, const CodeUnit* to) { return int32_t(to - end); }
CodeUnit* arch::stubTarget(CodeUnit* stub) {
  int32_t d;
  memcpy(&d, stub + 1, 4);
  return stub + 5 + d;
}
void arch::linkCall(Word* ins, CodeUnit* site, const CodeUnit* to) {
  int32_t d = relTo(site + 5, to);
  memcpy(ins + 1, &d, 4);
}
void arch::relinkCall(CodeUnit* site, const CodeUnit* to) {
  int32_t d = relTo(site + 5, to), now;
  memcpy(&now, site + 1, 4);
  if (now != d) { JitBatch b; __atomic_store_n((int32_t*)(site + 1), d, __ATOMIC_RELAXED); }
}
void patchStub(CodeUnit* s, void* target) {
  uint64_t w = 0xcccccc0000000000ull | uint64_t(u32(relTo(s + 5, (CodeUnit*)target))) << 8 | 0xe9;
  JitBatch b;
  __atomic_store_n((uint64_t*)s, w, __ATOMIC_RELAXED);
}
void arch::fillTrap(CodeUnit* p, size_t bytes) {
  std::vector<CodeUnit> t(bytes, 0xcc);
  jitWrite(p, t.data(), t.size());
}

// ---------------- helpers whose arguments come as tier 1 passes them ----------------
static void rt_hot(void* t, V a1, V a2, V a3, V a4, V a5) {  // a tier-1 body reached its call count (Gen::hotCounter)
  u32 m = 0, i = 0;
  for (V a : {a1, a2, a3, a4, a5}) m |= u32(isNum(a)) << i++;
  tierUp(t, m);
}
static V rt_ffi(Ext* e, const volatile V* a) { return ffiCall(e, a); }  // an extern fn's thunk (ffiCode) has put its arguments in a

// ---------------- the runtime's own code ----------------
CodeUnit* arch::trapCode;
static V (*enter)(void* code, const V* args, VM* vm);
CodeUnit* ffiCode(Ext* e) {  // the arguments into an array in this frame (strings stay alive there), then rt_ffi(e, it)
  Raw a;
  a.push(RBP), a.mov(RBP, RSP), a.alui(SUB, RSP, 64);
  for (int i = 0; i < e->n && i < 6; i++) a.st(mem(RSP, 8 * i), ARGS[i]);
  for (int i = 6; i < e->n; i++) a.ld(RAX, mem(R11, 8 * i)), a.st(mem(RSP, 8 * i), RAX);
  a.movi(RDI, (uintptr_t)e), a.mov(RSI, RSP), a.call(mem(R15, HOFF(H_FFI))), a.leave(), a.ret();
  return a.install("<extern>");
}
CodeUnit* staleThunk(int sym) {  // rt_stale(sym, the caller's return address): a stub jumped here, so it is at [rsp]
  Raw a;
  a.push(RBP), a.mov(RBP, RSP), a.ld(RSI, mem(RBP, 8)), a.movi(RDI, u32(sym)), a.call(mem(R15, HOFF(H_STALE))), a.int3();
  return a.install("<stale>");
}
V vmEnter(void* code, V* args) { return enter(code, args, vm); }
static_assert(offsetof(VM, padTo) == PADOFF && offsetof(VM, padBuf) == PADOFF + 8);
void* padStub(int arity) {  // one per arity, shared by every function: what to call is in vm->padTo
  static Mutex mu;
  static void* made[66];
  Locked l(mu);
  void*& s = made[arity];
  if (s) return s;
  Raw a;
  a.lea(R11, mem(R15, PADOFF + 8));  // the window: vm->padBuf
  for (int i = 0; i < arity && i < 6; i++) a.ld(ARGS[i], mem(R11, 8 * i));
  a.jmp(mem(R15, PADOFF));
  return s = a.install("<arguments>");
}
void arch::init() {
  vm->helpers[H_FFI] = (void*)rt_ffi, vm->helpers[H_HOT] = (void*)rt_hot;
  Raw t;  // (a frame, so the stack is aligned for the call, and the trace finds the caller)
  t.push(RBP), t.mov(RBP, RSP), t.call(mem(R15, HOFF(H_UNDEF))), t.int3();
  trapCode = t.install("<undefined>");
  // enter(code, args, vm): save what System V's caller keeps (and the pinned r14, r15), pin them, load the arguments
  // (r11: the window, read past the 6th: vmEnter's 8, or as many as the callee takes), call.
  Raw e;
  e.push(RBP), e.mov(RBP, RSP);
  for (u32 r : {RBX, R12, R13, R14, R15}) e.push(r);
  e.alui(SUB, RSP, 8), e.mov(R15, RDX), e.movi(R14, QNAN), e.mov(RAX, RDI), e.mov(R11, RSI);
  for (int i = 0; i < 6; i++) e.ld(ARGS[i], mem(R11, 8 * i));
  e.call(RAX), e.alui(ADD, RSP, 8);
  for (u32 r : {R15, R14, R13, R12, RBX}) e.pop(r);
  e.pop(RBP), e.ret();
  enter = (V(*)(void*, const V*, VM*))e.install("<enter>");
  // o.m as a value (rt.cpp boundMethod): rdi = the closure over [o, m]; m's code, with rdi = o (the window, if any,
  // has the closure first: never read there)
  Raw b;
  b.addr(RAX, RDI), b.ld(RDI, mem(RAX, CLO_ENV)), b.ld(R10, mem(RAX, CLO_ENV + 8)), b.addr(R10, R10);
  b.jmp(mem(R10, offsetof(Fn, code)));
  boundCode = b.install("<method value>");
}
#endif
