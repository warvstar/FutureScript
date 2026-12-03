// WebAssembly code generator: the same parser drives it as drives gen_a64.h. Each wika function becomes a wasm
// function (window pointer) -> value; wasm.cpp packs a compile's functions into one module and installs them in the
// shared function table, which is what calls go through, so a reload is a table update.
// Values a collection must see live in memory: locals in the frame (on the shadow stack, which the GC scans), the
// "registers" r0.. are wasm locals that hold only temporaries, and a collection runs only at safepoints.
#pragma once
#include "compile.h"
#include "wasm.h"
using namespace wa;
extern bool interpMode;

struct Gen : CState {
  struct Cond {};  // a condition is an i32 left on the wasm stack

  // ---- emission ----
  void b(uint8_t x) { F->k.c.push_back(x); }
  void op(uint8_t o) {  // start an instruction (and note its source line)
    auto& ln = F->k.lines;
    if (ln.empty() || ln.back().second != line()) ln.push_back({(int)F->k.c.size(), line()});
    b(o);
  }
  void u(uint64_t v) { uleb(F->k.c, v); }
  // local.set x; local.get x -> local.tee x (nothing can come between: both are emitted back to back)
  size_t setAt = SIZE_MAX;
  Fun* setF = nullptr;
  void get(u32 l) {
    auto& c = F->k.c;
    if (setF == F && setAt < c.size() && c[setAt] == LOCAL_SET && c.size() - setAt == 1 + ulebLen(l) && lebAt(setAt + 1) == l) {
      c[setAt] = LOCAL_TEE, setAt = SIZE_MAX;
      return;
    }
    op(LOCAL_GET), u(l);
  }
  void set(u32 l) { setAt = F->k.c.size(), setF = F, op(LOCAL_SET), u(l); }
  static size_t ulebLen(u32 v) { size_t n = 1; while (v >>= 7) n++; return n; }
  u32 lebAt(size_t i) { u32 v = 0; for (int s = 0;; s += 7) { uint8_t x = F->k.c[i++]; v |= u32(x & 0x7f) << s; if (!(x & 0x80)) return v; } }
  void i32c(int32_t v) { op(I32_CONST), sleb(F->k.c, v); }
  void i64c(int64_t v) { op(I64_CONST), sleb(F->k.c, v); }
  void mem(uint8_t o, u32 align, u32 off) { op(o), u(align), u(off); }
  // The running isolate's VM block: wasm global 1 (each isolate has its own block; the host sets the global when
  // isolates switch). Its fields are reached as offsets from it (vo: an address in this one, as an offset).
  // A frame's isolate never changes, so its VM block is read from the global once, on entry, into a local.
  void vmb() {
    if (F->vmLocal < 0) F->vmLocal = (int)(L0 + F->k.wlocals.size()), F->k.wlocals.push_back(I32);
    get((u32)F->vmLocal);
  }
  static u32 vo(const void* p) { return (u32)((const char*)p - (const char*)vm); }
  // Branch hints (likely / unlikely) on the type checks and slow paths: without them V8 treats both arms of an
  // `if` alike, and a helper call on the slow path makes it spill the loop's values around the fast path too.
  enum { NOHINT = -1, UNLIKELY = 0, LIKELY = 1 };
  void hint(int h) { if (h >= 0) F->k.hints.push_back({(int)F->k.c.size(), (uint8_t)h}); }
  void open(uint8_t kind, uint8_t type = VOID, int h = NOHINT) { hint(h), op(kind), b(type), F->blocks++; }  // block / loop / if
  void close() { op(ENDOP), F->blocks--; }
  void br(uint8_t o, int depth, int h = NOHINT) { hint(h), op(o), u(F->blocks - depth); }  // to the depth-th open block
  void addr(u32 r) { get(R0 + r), op(I32_WRAP); }  // the object address in register r (a pointer's low 32 bits)
  // Tag tests by shifts, whose immediates are a byte or two (QNAN and PTR are ten): bits 50..62 all set = not a
  // number; bits 50..63 all set = a pointer.
  void tagBits(bool ptr) { i64c(ptr ? 50 : 1), op(ptr ? I64_SHR_U : I64_SHL), ptr ? void() : (i64c(51), op(I64_SHR_U)); }
  void isNumber(u32 r) { get(R0 + r), tagBits(false), i64c(0x1fff), op(I64_NE); }
  void isPtr(u32 r, bool eq) { get(R0 + r), tagBits(true), i64c(0x3fff), op(eq ? I64_EQ : I64_NE); }
  void truthy() { get(R0), i64c(1), op(I64_OR), i64c((int64_t)FALSE_), op(I64_NE); }  // not nil, not false
  void callTable(u32 type) { op(CALL_INDIRECT), u(type), u(0); }  // the table index is on the stack
  // Wika code keeps its stack pointer in FP (a parameter derived), not in the C++ global __stack_pointer: it
  // writes the global only on the way into C++ (helpers), so C++ frames go below this one.
  void syncSp() { get(FP), op(GLOBAL_SET), u(0); }
  // Helper arguments: in r0.., or set by karg / warg just before the call (no trip through a register).
  struct Arg { char k = 0; int64_t v = 0; };
  Arg pa[5];
  void karg(u32 r, int64_t v) { pa[r] = {'k', v}; }  // a constant
  void barg(u32 r, V v) { pa[r] = {'b', (int64_t)v}; }  // a constant value, which may be an image object's (relocated)
  void varg(u32 r, u32 o) { pa[r] = {'v', o}; }       // an address in the VM block, by its offset
  void warg(u32 r, int s) { pa[r] = {'w', s}; }       // the address of slot s
  void larg(u32 r, u32 l) { pa[r] = {'l', l}; }       // an i64 local
  void helper(int h) {  // result in r0
    syncSp();
    const char* s = HSIG[h];
    for (u32 i = 0; s[i] != ':'; i++) {
      bool w = s[i] == 'i';
      if (pa[i].k == 'k') w ? i32c((int32_t)pa[i].v) : i64c(pa[i].v);
      else if (pa[i].k == 'b') vconst((V)pa[i].v), w ? op(I32_WRAP) : void();
      else if (pa[i].k == 'v') vmb(), i32c((int32_t)pa[i].v), op(I32_ADD), w ? void() : op(I64_EXTEND_U);
      else if (pa[i].k == 'w') window((int)pa[i].v), w ? void() : op(I64_EXTEND_U);
      else if (pa[i].k == 'l') get((u32)pa[i].v), w ? op(I32_WRAP) : void();
      else get(R0 + i), w ? op(I32_WRAP) : void();
      pa[i] = {};
    }
    i32c(slotOf(vm->helpers[h])), callTable(1 + h);
    if (char r = strchr(s, ':')[1]) r == 'i' ? (op(I64_EXTEND_U), set(R0)) : set(R0);
  }
  // A constant value: an object's (in the image) is a field wasm.cpp fills in and a client may relocate (REL_BOX)
  void vconst(V v) { isObj(v) ? (op(I64_CONST), rel((u32*)(uintptr_t)(v & ADDR), REL_BOX)) : i64c((int64_t)v); }
  void imm(u32 r, V v) { vconst(v), set(R0 + r); }
  void mv(u32 d, u32 s) { get(R0 + s), set(R0 + d); }
  void addImm(u32 r, u32 k) { get(R0 + r), i64c(k), op(I64_ADD), set(R0 + r); }
  void gmem(u32 r, int g, bool store = false) {
    vmb();
    store ? (get(R0 + r), mem(I64_STORE, 3, vo(&vm->globals[g]))) : (mem(I64_LOAD, 3, vo(&vm->globals[g])), set(R0 + r));
  }
  int npar() { return F->npar; }
  void base(int s) { get(s < npar() ? W : FP); }                 // the pointer slot s is addressed from
  u32 off(int s) { return 8 * (s < npar() ? s : s - npar()); }
  void ld(u32 r, int s) { base(s), mem(I64_LOAD, 3, off(s)), set(R0 + r); }
  void st(u32 r, int s) { base(s), get(R0 + r), mem(I64_STORE, 3, off(s)); }
  void window(int s) { base(s), off(s) ? (i32c(off(s)), op(I32_ADD)) : void(); }  // address of slot s (an i32 on the stack)
  void addsp(u32 d, int s) { window(s), op(I64_EXTEND_U), set(R0 + d); }
  // A local's home is a frame slot, so the collector (which scans the shadow stack) sees it, and a wasm local
  // caching its value, which is what reads use. Stores write both, except where the value is a number (no
  // pointer to keep alive): range counters and `x op= y` on a local that started as a number stay in wasm locals.
  // Those locals are f64 (values are doubles' bits; moving them through f64 locals keeps every bit), so a
  // loop-carried `s += x` stays in FP registers.
  u32 wl(int h) {
    bool f = isFReg(h);
    auto& m = f ? F->wlocf : F->wloc;
    if ((int)m.size() <= h) m.resize(h + 1, -1);
    if (m[h] < 0) m[h] = (int)F->k.wlocals.size(), F->k.wlocals.push_back(f ? F64 : I64);
    return L0 + m[h];
  }
  int mark(int h, bool num) {
    if ((int)F->wnum.size() <= h) F->wnum.resize(h + 1);
    return F->wnum[h] = num, h;
  }
  int home() { return mark(slot(), false); }
  int fhome() { return mark(slot(), true); }
  int numHome() { return fhome(); }
  void ldl(u32 r, int h) { get(wl(h)), isFReg(h) ? op(I64_REINTERPRET) : void(), set(R0 + r); }
  void stl(u32 r, int h) {
    unprove(h);
    if (isFReg(h)) get(R0 + r), op(F64_REINTERPRET), set(wl(h)), base(h), get(R0 + r), mem(I64_STORE, 3, off(h));
    else base(h), get(R0 + r), op(LOCAL_TEE), u(wl(h)), mem(I64_STORE, 3, off(h));
  }
  void stn(u32 r, int h) {  // a value known to be a number: an f64 home needs no frame copy (nothing to keep alive)
    if (!isFReg(h)) return stl(r, h);
    unprove(h), get(R0 + r), op(F64_REINTERPRET), set(wl(h));
  }
  void param(int i, int h) {  // its home is the caller's window slot: nothing to copy; the first NA arrive in locals
    if (i != h || F->npar != i) fail("param order");
    F->npar = i + 1, unprove(h);
    i < (int)NA ? get(A0 + i) : (get(W), mem(I64_LOAD, 3, 8 * i));
    set(wl(h));
  }
  void poll() {  // safepoint: hot reload, REPL lines, garbage collection
    vmb(), mem(I32_LOAD, 2, vo(&vm->poll)), open(IF, VOID, UNLIKELY), syncSp(), i32c(slotOf(vm->helpers[H_POLL])), callTable(1 + H_POLL), close();
  }
  void fuel() {  // a step (fuel.cpp): every back-edge and function entry takes one from vm->fuel; below zero, rt_fuel raises
    u32 at = vo(&vm->fuel);
    if (F->fuelL < 0) F->fuelL = L0 + (int)F->k.wlocals.size(), F->k.wlocals.push_back(I64);
    vmb(), vmb(), mem(I64_LOAD, 3, at), i64c(1), op(I64_SUB), op(LOCAL_TEE), u(F->fuelL), mem(I64_STORE, 3, at);
    get(F->fuelL), i64c(0), op(I64_LT_S), open(IF, VOID, UNLIKELY), syncSp(), i32c(slotOf(vm->helpers[H_FUEL])), callTable(1 + H_FUEL), close();
  }
  void ret() { if (F->init) ldl(0, F->selfHome); br(BR, 0), F->live = false; }  // to the epilogue

  // Frame: FP = sp - size (on the shadow stack shared with C++; sp is the caller's FP), a stack check and a
  // safepoint, then the body in a block that `return` leaves with the result. Nothing to undo on the way out.
  Code finish() {
    if (F->live) F->init ? ldl(0, F->selfHome) : imm(0, NIL);  // falling off the end
    op(ENDOP);                             // the body block
    if (F->retTy) typeCheck(F->retTy, F->retSite, F->retTy == TY_NUM);  // the result, outside every try: see Fun::retTy
    if (F->exit) F->live = true, F->facts.reset(), F->exit();          // its spec's exit checks (they may use the frame)
    if (F->maxd > 4000) fail("@limit function too large");
    u32 size = ((F->maxd - F->npar) * 8 + 15) & ~15u;
    if (!size && F->calls) size = 16;      // keeps the stack check for recursion
    if (F->effHome >= 0) {  // the caller's effects
      vmb(), get(F->effHome), mem(I64_STORE, 3, vo(&vm->allowed));
      vmb(), get(F->effHome + 1), op(I32_WRAP), mem(I32_STORE, 2, vo(&vm->who));
    }
    if (F->profHome >= 0) helper(H_PROFOUT);  // wika --profile: off the shadow stack (r0: the result)
    get(R0), op(ENDOP);
    Code& k = F->k;
    std::vector<uint8_t> body = std::move(k.c);
    auto lines = std::move(k.lines);
    auto hints = std::move(k.hints);
    auto rels = std::move(k.rel);
    auto kinds = std::move(k.relKind);
    k.c.clear(), k.lines.clear(), k.hints.clear(), k.rel.clear(), k.relKind.clear(), setF = nullptr;
    // Replaced (reloaded, tier 2, stale arity): a direct call continues through the stub. Except a tier-2 body's
    // failed guard, which enters here with the window's low bit set (marked below): it runs this body.
    if (F->stub) {
      op(I32_CONST), rel(F->stub, REL_OWN), mem(I32_LOAD8_U, 0, 0), open(IF, VOID, UNLIKELY);
      get(W), i32c(1), op(I32_AND), open(IF, VOID), get(W), i32c(1), op(I32_XOR), set(W), op(ELSE);
#if __wasm__ && !ONE_THREAD
      // (threads) another thread may have replaced it: this thread's table may still have this body in the stub's
      // slot, until it catches up (a poll does), and the call would come straight back here
      get(SP), op(GLOBAL_SET), u(0), i32c(slotOf(vm->helpers[H_POLL])), callTable(1 + H_POLL);
#endif
      for (u32 p = 0; p < A0 + NA; p++) get(p);
      op(I32_CONST), rel(F->stub, REL_SLOT), op(RETURN_CALL_INDIRECT), u(0), u(0), close(), close();
    }
    for (u32 i : F->guard) {  // tier 2: a speculated argument that is not a number continues in the tier-1 body
      i < NA ? get(A0 + i) : (get(W), mem(I64_LOAD, 3, 8 * i));
      tagBits(false), i64c(0x1fff), op(I64_EQ), open(IF, VOID, UNLIKELY);
      get(W), F->stub ? (i32c(1), op(I32_OR)) : void();  // the mark (see above)
      for (u32 p = SP; p < A0 + NA; p++) get(p);
      i32c((int32_t)slotOf(deopt)), op(RETURN_CALL_INDIRECT), u(0), u(0), close();  // a tail call: no extra frame
    }
    if (stepsOn && F->vmLocal < 0) F->vmLocal = (int)(L0 + F->k.wlocals.size()), F->k.wlocals.push_back(I32);  // fuel() below
    if (size || F->vmLocal >= 0) {
      if (F->vmLocal < 0) F->vmLocal = (int)(L0 + F->k.wlocals.size()), F->k.wlocals.push_back(I32);
      op(GLOBAL_GET), u(1), set((u32)F->vmLocal);
    }
    get(SP);
    if (size) i32c(size), op(I32_SUB);
    set(FP);
    if (size) {
      // FP < limit, or a safepoint wanted (poll, the high half, nonzero): one load and compare (see rt_stack)
      get(FP), op(I64_EXTEND_U), vmb(), mem(I64_LOAD, 3, vo(&vm->limit)), op(I64_LT_U);
      open(IF, VOID, UNLIKELY), syncSp(), i32c(slotOf(vm->helpers[H_STACK])), callTable(1 + H_STACK), close();
    }
    if (stepsOn) fuel();
    // The stack check is also the safepoint (a function that calls has a frame). A leaf needs none of its own:
    // its caller has one, and so do its loops.
    b(BLOCK), b(VOID);
    int n = (int)k.c.size();
    k.c.insert(k.c.end(), body.begin(), body.end());
    k.lines = {{0, lines.empty() ? prev.line : lines[0].second}};
    for (auto [at, line] : lines) k.lines.push_back({at + n, line});
    k.relKind.resize(k.rel.size());
    for (size_t i = 0; i < rels.size(); i++)
      k.rel.push_back({rels[i].first + n, rels[i].second}), k.relKind.push_back(i < kinds.size() ? kinds[i] : REL_SLOT);
    for (auto [at, h] : hints) k.hints.push_back({at + n, h});
    return std::move(k);
  }

  // ---- operators: r0 = left, r1 = right (or the literal `lit`). Two numbers: inline; anything else: rt_binop ----
  void slowOp(int op, int site = 0) {  // (site: the cache rt_binop notes its operands' shapes at)
    if (hasLit) barg(1, box(lit));
    karg(2, op | (uint64_t)site << O_SITE_SHIFT), helper(H_BINOP);
  }
  bool checks(bool lnum, bool rnum) {  // leaves "both are numbers" (i32) if that needs checking
    bool l = !lnum, r = !rnum && !hasLit;
    if (l) isNumber(0);
    if (r) isNumber(1);
    if (l && r) op(I32_AND);
    return l || r;
  }
  void operands() { get(R0), op(F64_REINTERPRET), hasLit ? (op(F64_CONST), f64(lit)) : (get(R0 + 1), op(F64_REINTERPRET)); }
  void f64(double d) { uint64_t v = std::bit_cast<uint64_t>(d); for (int i = 0; i < 8; i++) b(uint8_t(v >> (8 * i))); }
  static constexpr uint8_t CMP[] = {F64_EQ, F64_NE, F64_LT, F64_LE, F64_GT, F64_GE};
  void fast(int o) {  // the result of two numbers, as a value
    if (o <= O_DIV) operands(), op(F64_ADD + o), op(I64_REINTERPRET);
    else i64c(TRUE_), i64c(FALSE_), operands(), op(CMP[o - O_EQ]), op(SELECT);
  }
  bool wordBinop(int typed) {
    int kind = typed & ~31, oper = typed & 31;
    if ((kind != O_U32 && kind != O_I32) || !(kindSides & 1)) return false;
    bool sign = kind == O_I32, shift = oper == O_SHL || oper == O_SHR;
    if (hasLit) {
      bool fits = numeric::fits(lit, sign ? numeric::I32 : numeric::U32);
      if (shift) fits = numeric::fits(lit, numeric::I32) || numeric::fits(lit, numeric::U32);
      if (!fits) return false;
    } else if (!(kindSides & 2)) return false;

    uint8_t instruction;
    if (oper <= O_MUL) instruction = I32_ADD + oper;
    else if (oper >= O_BAND && oper <= O_BXOR) instruction = I32_AND + (oper - O_BAND);
    else if (oper == O_SHL) instruction = I32_SHL;
    else if (oper == O_SHR) instruction = sign ? 0x75 : I32_SHR_U;  // i32.shr_s
    else return false;

    // Fixed-width inputs and fitting literals already passed language
    // checks. Keep the generic operator for gradual operands and div/mod.
    auto word = [&] (u32 slot) {
      get(slot), op(F64_REINTERPRET), op(sign ? I32_TRUNC_F64_S : I32_TRUNC_F64_U);
    };
    word(R0);
    if (hasLit) i32c(static_cast<int32_t>(static_cast<uint32_t>(static_cast<int64_t>(lit))));
    else if (shift) {
      // Counts can be signed or unsigned. The Wasm shift uses the low five bits.
      get(R0 + 1), op(F64_REINTERPRET), op(I64_TRUNC_F64_S), op(I32_WRAP);
    } else word(R0 + 1);
    op(instruction), op(sign ? F64_CONVERT_I32_S : F64_CONVERT_I32_U), op(I64_REINTERPRET), set(R0);
    return hasLit = false, true;
  }
  void binop(int o, bool lnum = false, bool rnum = false) {
    if (wordBinop(o)) return;
    if (o >= O_BAND || o == O_MOD) return slowOp(o), (void)(hasLit = false);  // integer operators and %: in rt_binop
    int site = arithSite(o, lnum, rnum);
    if (checks(lnum, rnum)) open(IF, I64, LIKELY), fast(o), op(ELSE), slowOp(o, site), get(R0), close();
    else fast(o);
    set(R0), hasLit = false;
  }
  void neg(bool num) {  // r0 = -r0: a negate when it is a number; else 0 - r0, in rt_binop (which raises)
    auto fneg = [&] { get(R0), op(F64_REINTERPRET), op(F64_NEG), op(I64_REINTERPRET); };
    if (num) fneg();
    else isNumber(0), open(IF, I64, LIKELY), fneg(), op(ELSE), mv(1, 0), imm(0, 0), slowOp(O_SUB), get(R0), close();
    set(R0);
  }
  struct Saved { int s; };  // (the arm64 generator's right() operand, in a scratch register: V8 allocates them)
  Saved saveLeft(int s) { return st(0, s), Saved{s}; }
  void loadLeft(Saved v) { ld(0, v.s); }
  void unload(u32, int) {}  // see the arm64 generator: V8 drops the dead load
  void beginFun() {}
  void notOp() { i64c(FALSE_), i64c(TRUE_), truthy(), op(SELECT), set(R0); }
  int shortBegin(bool isAnd) { truthy(); if (!isAnd) op(I32_EQZ); open(IF); return 0; }
  void shortEnd(int) { close(); }

  // ---- conditions and control flow (structured: blocks, and br to the depth they were opened at) ----
  Cond compareCond(int o, bool lnum, bool rnum) {
    auto cmp = [&] { operands(), op(CMP[o - O_EQ]); };
    int site = arithSite(o, lnum, rnum);
    if (checks(lnum, rnum)) open(IF, I32, LIKELY), cmp(), op(ELSE), slowOp(o, site), truthy(), close();
    else cmp();
    return hasLit = false, Cond{};
  }
  // && and || in a condition: if (result i32) on the i32s so far, the next term or group inside
  void andBegin() { open(IF, I32); }
  void andEnd(Cond&, Cond&) { op(ELSE), i32c(0), close(); }
  void orBegin(Cond&, Jumps&) { open(IF, I32), i32c(1), op(ELSE); }
  void orEnd() { close(); }
  void condDone(Jumps&) {}
  Cond numberCond() { return isNumber(0), Cond{}; }
  void sqrtNum() { get(R0), op(F64_REINTERPRET), op(0x9f), op(I64_REINTERPRET), set(R0); }  // f64.sqrt
  void floorNum() { get(R0), op(F64_REINTERPRET), op(F64_FLOOR), op(I64_REINTERPRET), set(R0); }
  Cond listCond() { return i32c(0), Cond{}; }  // (len: the builtin, always)
  void listLen() {}
  Cond nonNilCond() { return get(R0), i64c(NIL), op(I64_NE), Cond{}; }
  Cond truthyCond() { return truthy(), Cond{}; }
  void thenBegin(Cond&) { open(IF); }
  int elseBegin(Cond&, bool hasElse) { if (hasElse) op(ELSE); return 0; }
  void ifEnd(int) { close(); }
  // block $exit { loop $top { [exit tests] block $cont { body } step; safepoint; br $top } }
  void loopBegin(Loop& lp) { open(BLOCK), lp.depth = F->blocks, open(LOOP); }
  void loopExit(Loop& lp, Cond&) { op(I32_EQZ), br(BR_IF, lp.depth, UNLIKELY); }
  void exitIfEnd(Loop& lp) { get(R0), i64c(END), op(I64_EQ), br(BR_IF, lp.depth, UNLIKELY); }
  void bodyBegin(Loop&) { open(BLOCK); }
  void contHere(Loop&) { close(); }
  void loopBack(Loop& lp) { if (stepsOn) fuel(); profLoop(), loopCount(lp), poll(), br(BR, lp.depth + 1); }
  // wika --profile (profile.cpp): a back-edge adds 1 to its function's iters (atomically where isolates share memory)
  void profLoop() {
    if (!F->profIters) return;
    int32_t at = (int32_t)(uintptr_t)F->profIters;
#if __wasm__ && !ONE_THREAD
    i32c(at), i64c(1), op(ATOMIC), u(I64_ATOMIC_RMW_ADD), u(3), u(0), op(DROP);
#else
    i32c(at), i32c(at), mem(I64_LOAD, 3, 0), i64c(1), op(I64_ADD), mem(I64_STORE, 3, 0);
#endif
  }
  // The entry counts the call and pushes the function on the isolate's shadow stack, its depth then kept in a local
  // for a catch to cut the stack back to (r0: the value caught); finish() pops it.
  void profIn(u32 id) {
    F->profIters = profileIters(id), F->profHome = (int)(L0 + F->k.wlocals.size()), F->k.wlocals.push_back(I64);
    karg(0, id), helper(H_PROFIN), get(R0), set((u32)F->profHome);
  }
  void profCatch() { if (F->profHome >= 0) mv(1, 0), larg(0, (u32)F->profHome), helper(H_PROFTO); }
  void profLine(int line) { karg(0, (u32)line), helper(H_PROFLINE); }  // the counts pass: a statement's line, for allocation sites
  // With the optimizing tier: a frame that does half the loop budget records a batch in the function's
  // per-isolate cache. Two batches, possibly from different calls, tier it up (wasm has no sampler).
  // This preserves the single-call budget and leaves small calls to the normal call counter. If it compiled,
  // the current frame carries on in that function's code entered at this loop's top (OSR: compile.cpp tierOSR).
  // Its homes are where they are here (gen_ir.h home(), Fun::loopSigs): the ones caching numbers go to their frame
  // slots, which hold the rest already, and a tail call gives it this frame's arguments and, as its stack pointer,
  // this frame (lower_wasm.h OSRLOAD), which stays put below the caller's while that code runs.
  void loopCount(Loop& lp) {
    if (!optWasm || !F->hotTier) return;
    if (F->loopL < 0) {
      F->loopL = L0 + (int)F->k.wlocals.size(), F->k.wlocals.push_back(I32);
      F->loopIc = cache();
    }
    get(F->loopL), i32c(1), op(I32_ADD), op(LOCAL_TEE), u(F->loopL), i32c(5 * hotAt), op(I32_EQ), open(IF, VOID, UNLIKELY);
    i32c(0), set(F->loopL);
    u32 counter = vo(&vm->ics[F->loopIc].val);
    // Consume the pair so a later frame that falls back to this tier can still enter OSR.
    vmb(), vmb(), mem(I32_LOAD, 2, counter), i32c(1), op(I32_XOR), op(LOCAL_TEE), u(T), mem(I32_STORE, 2, counter);
    get(T), op(I32_EQZ), open(IF, VOID, UNLIKELY);
    get(W), i32c(8 * F->hotFirst), op(I32_ADD), op(I64_EXTEND_U), set(R0 + 1);
    karg(0, slotOf(F->hotTier)), karg(2, F->hotN), helper(H_HOT);
    if (osrWasm && !lp.tries && !lp.atomics && !lp.handles && lp.ord >= 0) {  // (the tail call would leave a wasm try)
      karg(0, slotOf(F->hotTier)), karg(1, lp.ord), helper(H_OSR);
      get(R0), op(I32_WRAP), op(LOCAL_TEE), u(T), open(IF, VOID, UNLIKELY);
      for (int h = F->npar; h < F->depth && h < (int)F->wnum.size(); h++)
        if (F->wnum[h] && h < (int)F->wlocf.size() && F->wlocf[h] >= 0) base(h), get(L0 + F->wlocf[h]), op(I64_REINTERPRET), mem(I64_STORE, 3, off(h));
      get(W), get(FP), i64c(lp.ord);  // (the first argument: which loop, for its entry block's dispatch)
      for (u32 a = A0 + 1; a < A0 + NA; a++) get(a);
      get(T), op(RETURN_CALL_INDIRECT), u(0), u(0), close();
    }
    close(), close();
  }
  void loopEnd(Loop&) { close(), close(); }
  void jump(Loop& lp, bool brk) { br(BR, brk ? lp.depth : lp.depth + 2); }
  void continueUnless(Loop& lp, Cond&) { op(I32_EQZ), br(BR_IF, lp.depth + 2, UNLIKELY); }  // to the continue target if c is false
  void leaveTries(size_t) {}  // wasm try blocks are structured: leaving one needs nothing
  // block $done { block $catch (result i64) { try_table (catch $wika -> $catch) { body } br $done } e = it; reset sp; ... }
  // A frame slot keeps vm->txn at entry: the handler rolls back the transactions opened since (rt_txunwind). Four
  // more keep the effect state (vm->allowed, vm->hstack, vm->who, vm->inv), which the handler puts back.
  void effSlot(int s, u32 at, bool w32) { base(s), vmb(), mem(w32 ? I32_LOAD : I64_LOAD, w32 ? 2 : 3, at), w32 ? op(I64_EXTEND_U) : void(), mem(I64_STORE, 3, off(s)); }
  void effBack(int s, u32 at, bool w32) { vmb(), base(s), mem(I64_LOAD, 3, off(s)), w32 ? op(I32_WRAP) : void(), mem(w32 ? I32_STORE : I64_STORE, w32 ? 2 : 3, at); }
  TryAt tryBegin() {
    TryAt t{F->depth};
    slot(), base(t.r), txnDepth(), op(I64_EXTEND_U), mem(I64_STORE, 3, off(t.r));
    slot(), slot(), slot(), slot();
    effSlot(t.r + 1, vo(&vm->allowed), false), effSlot(t.r + 2, vo(&vm->hstack), false), effSlot(t.r + 3, vo(&vm->who), false);  // and vm->budgets
    effSlot(t.r + 4, vo(&vm->inv), false);
    open(BLOCK), open(BLOCK, I64), open(TRY_TABLE), u(1), b(0), u(0), u(0);  // one catch: tag 0, label 0
    return t;
  }
  void txnDepth() { vmb(), mem(I32_LOAD, 2, vo(&vm->txn)); }
  void tryCatch(TryAt& t) {
    close(), br(BR, F->blocks - 1), close(), set(R0);
    // budget() calls opened inside the try give back their unused steps before vm->budgets is put back (fuel.cpp)
    vmb(), mem(I32_LOAD, 2, vo(&vm->budgets)), base(t.r + 3), mem(I32_LOAD, 2, off(t.r + 3) + 4), op(I32_NE), open(IF, VOID, UNLIKELY);
    syncSp(), base(t.r + 3), mem(I32_LOAD, 2, off(t.r + 3) + 4), i32c(slotOf(vm->helpers[H_BUDGET])), callTable(1 + H_BUDGET), close();
    effBack(t.r + 1, vo(&vm->allowed), false), effBack(t.r + 2, vo(&vm->hstack), false), effBack(t.r + 3, vo(&vm->who), false);
    effBack(t.r + 4, vo(&vm->inv), false);
    txnDepth(), base(t.r), mem(I64_LOAD, 3, off(t.r)), op(I32_WRAP), op(I32_GT_U), open(IF, VOID, UNLIKELY);
    ld(1, t.r), helper(H_TXUNWIND), close();
  }
  void tryEnd(TryAt&) { close(); }
  void rangeTest(Loop& lp, int a, int b, int v) {  // a < b, else exit; v = a (counter, end and v are numbers)
    get(wl(a)), get(wl(b)), op(F64_LT), op(I32_EQZ), br(BR_IF, lp.depth, UNLIKELY);
    if (isFReg(v)) get(wl(a)), set(wl(v));
    else base(v), get(wl(a)), op(I64_REINTERPRET), op(LOCAL_TEE), u(wl(v)), mem(I64_STORE, 3, off(v));
  }
  void rangeStep(int a) { get(wl(a)), op(F64_CONST), f64(1), op(F64_ADD), set(wl(a)); }
  bool isFReg(int h) { return h >= 0 && h < (int)F->wnum.size() && F->wnum[h]; }
  void fpAssign(int h, int o, bool rnum, bool lnum) {  // local h op= r1 (or the literal): two numbers stay in the f64 local
    u32 L = wl(h);
    int site = arithSite(o, lnum, rnum);
    auto right = [&] { hasLit ? (op(F64_CONST), f64(lit)) : (get(R0 + 1), op(F64_REINTERPRET)); };
    if (lnum && rnum) return get(L), right(), op(F64_ADD + o), set(L), void(hasLit = false);  // (known numbers: no check)
    get(L), get(L), op(F64_EQ);  // a number (a NaN takes the slow path, which handles it too)
    if (!rnum && !hasLit) isNumber(1), op(I32_AND);
    open(IF, VOID, LIKELY), get(L), hasLit ? (op(F64_CONST), f64(lit)) : (get(R0 + 1), op(F64_REINTERPRET)), op(F64_ADD + o), set(L);
    op(ELSE), get(L), op(I64_REINTERPRET), set(R0), slowOp(o, site);
    get(R0), op(F64_REINTERPRET), set(L), base(h), get(R0), mem(I64_STORE, 3, off(h)), close();
    hasLit = false;
  }

  // ---- fields: an inline cache per site, in the VM block: key = the instance header, val = the slot ----
  // list[i] (r0 = the list, r1 = the index; r2 = the value to store): inline when r0 is a list and 0 <= i < len,
  // which a NaN (any non-number) fails; a fraction truncates, as in rt_geti. A buffer of any type too (buffer.cpp).
  // Else, and for stores inside a transaction (which save the list or buffer first), the helper.
  void index(bool store) {
    // The interpreter pays for each bytecode instruction. Let a single
    // runtime call perform the typed buffer checks and access.
    if (interpMode && indexEt) return helper(store ? H_SETI : H_GETI);
    int ic = cache();  // its key is zeroed when the index isn't a list's fast path (the optimizing tier's feedback)
    F->indexSites.push_back(ic);
    auto missed = [&] { vmb(), i64c(0), mem(I64_STORE, 3, vo(&vm->ics[ic])); };
    auto idx = [&] { get(R0 + 1), op(F64_REINTERPRET); };
    auto val = [&] { get(R0 + 2), op(F64_REINTERPRET); };
    open(BLOCK), open(BLOCK);  // $done, $miss
    int done = F->blocks - 1, miss = F->blocks;
    isPtr(0, false), br(BR_IF, miss, UNLIKELY);
    if (store) txnDepth(), br(BR_IF, miss, UNLIKELY);
    idx(), op(F64_CONST), f64(0), op(F64_GE), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
    addr(0), mem(store ? I32_LOAD16_U : I32_LOAD8_U, 0, 0), set(T3);  // the kind (a store: and typed, so not typed or FROZEN)
    open(BLOCK);  // $notList
    get(T3), i32c((int)K::List), op(I32_NE), br(BR_IF, F->blocks);
    open(BLOCK);  // $bytes: a list of bytes (List::bits), whose values' length is 0
    addr(0), mem(I32_LOAD, 2, LIST_V), set(T2);  // T2 = begin
    idx(), addr(0), mem(I32_LOAD, 2, LIST_V + 4);  // the end or the length
    if (!vecCount) get(T2), op(I32_SUB), i32c(3), op(I32_SHR_U);
    op(F64_CONVERT_I32_U);
    op(F64_LT), op(I32_EQZ), br(BR_IF, F->blocks);
    get(T2), idx(), op(I32_TRUNC_F64_U), i32c(3), op(I32_SHL), op(I32_ADD), set(T);
    if (store) get(T), get(R0 + 2), mem(I64_STORE, 3, 0), mv(0, 2);
    else get(T), mem(I64_LOAD, 3, 0), set(R0);
    br(BR, done), close();
    // (its cache's val goes nonzero: the optimizing tier tries bytes first there)
    addr(0), mem(I32_LOAD, 2, LIST_B), op(I32_EQZ), br(BR_IF, miss, UNLIKELY), vmb(), i64c(1), mem(I64_STORE, 3, vo(&vm->ics[ic]) + 8);
    idx(), addr(0), mem(I32_LOAD, 2, LIST_B + 4);
    if (!vecCount) addr(0), mem(I32_LOAD, 2, LIST_B), op(I32_SUB);
    op(F64_CONVERT_I32_U), op(F64_LT), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
    addr(0), mem(I32_LOAD, 2, LIST_B), idx(), op(I32_TRUNC_F64_U), op(I32_ADD), set(T);
    if (store) {
      get(R0 + 2), i64c((int64_t)FALSE_), op(I64_SUB), i64c(2), op(I64_LT_U), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
      get(T), get(R0 + 2), op(I32_WRAP), i32c((int32_t)(u32)FALSE_), op(I32_SUB), mem(I32_STORE8, 0, 0), mv(0, 2);
    } else get(T), mem(I32_LOAD8_U, 0, 0), op(I64_EXTEND_U), i64c((int64_t)FALSE_), op(I64_ADD), set(R0);
    br(BR, done), close(), missed();
    // A buffer: below n (a dead handle's is 0); T = its numbers, T2 = the index, T3 = its element type. A load widens
    // to a double (an f32 NaN goes to the helper, which boxes it); a store of a whole-number type checks the value is
    // whole and in range (else the helper raises).
    get(T3), i32c((int)K::Buf), op(I32_NE), br(BR_IF, miss, UNLIKELY);
    if (store) isNumber(2), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
    idx(), addr(0), mem(I32_LOAD, 2, BUF_N), op(F64_CONVERT_I32_U), op(F64_LT), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
    addr(0), mem(I32_LOAD8_U, 0, BUF_ET), set(T3);
    addr(0), mem(I32_LOAD, 2, BUF_P), set(T);
    idx(), op(I32_TRUNC_F64_U), set(T2);
    for (char et : {'d', 'f', 'i', 'b', 'u'}) {
      int sh = et == 'd' ? 3 : et == 'b' ? 0 : 2;
      auto at = [&] { get(T), get(T2); if (sh) i32c(sh), op(I32_SHL); op(I32_ADD); };
      get(T3), i32c(et), op(I32_EQ), open(IF, VOID);
      if (et == 'd') {
        if (store) at(), get(R0 + 2), mem(I64_STORE, 3, 0), mv(0, 2);
        else {
          at(), mem(F64_LOAD, 3, 0), at(), mem(F64_LOAD, 3, 0), op(F64_EQ), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
          at(), mem(I64_LOAD, 3, 0), set(R0);
        }
      } else if (et == 'f') {
        if (store) at(), val(), op(F32_DEMOTE_F64), mem(F32_STORE, 2, 0), mv(0, 2);
        else {
          at(), mem(F32_LOAD, 2, 0), at(), mem(F32_LOAD, 2, 0), op(F32_EQ), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
          at(), mem(F32_LOAD, 2, 0), op(F64_PROMOTE_F32), op(I64_REINTERPRET), set(R0);
        }
      } else if (store) {
        double lo = et == 'i' ? -2147483648.0 : 0, hi = et == 'i' ? 2147483647.0 : et == 'u' ? 4294967295.0 : 255;
        val(), val(), op(F64_TRUNC), op(F64_NE), br(BR_IF, miss, UNLIKELY);  // a fraction (or NaN)
        val(), op(F64_CONST), f64(lo), op(F64_LT), br(BR_IF, miss, UNLIKELY);
        val(), op(F64_CONST), f64(hi), op(F64_GT), br(BR_IF, miss, UNLIKELY);
        at(), val(), op(et == 'i' ? I32_TRUNC_F64_S : I32_TRUNC_F64_U), mem(et == 'b' ? I32_STORE8 : I32_STORE, sh, 0), mv(0, 2);
      } else
        at(), mem(et == 'b' ? I32_LOAD8_U : I32_LOAD, sh, 0), op(et == 'i' ? F64_CONVERT_I32_S : F64_CONVERT_I32_U), op(I64_REINTERPRET), set(R0);
      br(BR, done), close();
    }
    close();
    missed(), helper(store ? H_SETI : H_GETI), close();
  }
  // x.push(v), x in slot base, v in r0: appended inline when x is an untyped list with spare capacity and no transaction
  // is open (l_push saves the list first); the result is x. Else the method call.
  void listPush(int base) {
    open(BLOCK), open(BLOCK);  // $done, $miss
    int done = F->blocks - 1, miss = F->blocks;
    ld(1, base), isPtr(1, false), br(BR_IF, miss, UNLIKELY);
    addr(1), mem(I32_LOAD16_U, 1, 0), i32c((int)K::List), op(I32_NE), br(BR_IF, miss, UNLIKELY);  // a list, not typed
    txnDepth(), br(BR_IF, miss, UNLIKELY);
    open(BLOCK);  // $full (or a list of bytes, List::bits, whose values have no room)
    addr(1), mem(I32_LOAD, 2, LIST_V + 4), set(T);  // the end, or the count
    get(T), addr(1), mem(I32_LOAD, 2, LIST_V + 8), op(I32_GE_U), br(BR_IF, F->blocks);
    if (vecCount) addr(1), mem(I32_LOAD, 2, LIST_V), get(T), i32c(3), op(I32_SHL), op(I32_ADD);
    else get(T);
    get(R0), mem(I64_STORE, 3, 0);
    addr(1), get(T), i32c(vecCount ? 1 : 8), op(I32_ADD), mem(I32_STORE, 2, LIST_V + 4), mv(0, 1);
    br(BR, done), close();
    addr(1), mem(I32_LOAD, 2, LIST_B + 4), set(T);
    get(T), addr(1), mem(I32_LOAD, 2, LIST_B + 8), op(I32_GE_U), br(BR_IF, miss, UNLIKELY);
    get(R0), i64c((int64_t)FALSE_), op(I64_SUB), i64c(2), op(I64_LT_U), op(I32_EQZ), br(BR_IF, miss, UNLIKELY);
    if (vecCount) addr(1), mem(I32_LOAD, 2, LIST_B), get(T), op(I32_ADD);
    else get(T);
    get(R0), op(I32_WRAP), i32c((int32_t)(u32)FALSE_), op(I32_SUB), mem(I32_STORE8, 0, 0);
    addr(1), get(T), i32c(1), op(I32_ADD), mem(I32_STORE, 2, LIST_B + 4), mv(0, 1);
    br(BR, done), close();
    st(0, slot()), callWindow(base, 1, S_push, false), close();
  }
  void field(int64_t sym, bool store) {  // r0 = object (r2 = value to store); result in r0
    u32 ic = vo(&vm->ics[cache(store)]);
    F->fieldSites.push_back({sym, lastIC, store});  // (the optimizing tier's feedback)
    open(BLOCK), open(BLOCK);  // $done, $miss
    isPtr(0, false), br(BR_IF, F->blocks, UNLIKELY);
    addr(0), mem(I64_LOAD, 3, 0), vmb(), mem(I64_LOAD, 3, ic), op(I64_NE), br(BR_IF, F->blocks, UNLIKELY);
    if (store) {  // the high half: 1, a `num` field; 2, a store from outside to a class with invariants (vm->invObj)
      vmb(), mem(I32_LOAD, 2, ic + 12), i32c(1), op(I32_AND), isNumber(2), op(I32_EQZ), op(I32_AND), br(BR_IF, F->blocks, UNLIKELY);
      {  // 4: a u32 (with 8: an i32) field, so the value must be whole and in range
        auto bit = [&](int b) { vmb(), mem(I32_LOAD, 2, ic + 12), i32c(b), op(I32_AND); };
        auto f = [&] { get(R0 + 2), op(F64_REINTERPRET); };
        bit(4), op(I32_EQZ), op(I32_EQZ), f(), op(F64_TRUNC), f(), op(F64_EQ);  // (the bit as 0 or 1)
        f(), op(F64_CONST), f64(-2147483648.0), op(F64_CONST), f64(0.0), bit(8), op(SELECT), op(F64_GE), op(I32_AND);
        f(), op(F64_CONST), f64(2147483648.0), op(F64_CONST), f64(4294967296.0), bit(8), op(SELECT), op(F64_LT), op(I32_AND);
        op(I32_EQZ), op(I32_AND), br(BR_IF, F->blocks, UNLIKELY);
      }
      // 16: an f32 field, the number rounded to the nearest f32 (a NaN wasm gives: the one NaN)
      vmb(), mem(I32_LOAD, 2, ic + 12), i32c(16), op(I32_AND), open(IF, VOID);
      get(R0 + 2), op(F64_REINTERPRET), op(F32_DEMOTE_F64), op(F64_PROMOTE_F32), op(I64_REINTERPRET), set(R0 + 2);
      isNumber(2), op(I32_EQZ), open(IF, VOID, UNLIKELY), i64c(0x7ff8000000000000ll), set(R0 + 2), close(), close();
      vmb(), mem(I32_LOAD, 2, ic + 12), i32c(2), op(I32_AND), open(IF, VOID, UNLIKELY), vmb(), get(R0), mem(I64_STORE, 3, vo(&vm->invObj)), close();
    }
    addr(0), mem(I32_LOAD, 2, INST_SLOTS), vmb(), mem(I32_LOAD, 2, ic + 8), i32c(3), op(I32_SHL), op(I32_ADD), set(T);  // the slot (low half)
    if (store) get(T), get(R0 + 2), mem(I64_STORE, 3, 0), mv(0, 2);
    else get(T), mem(I64_LOAD, 3, 0), op(LOCAL_TEE), u(R0 + 3), i64c(ABSENT), op(I64_EQ), br(BR_IF, F->blocks, UNLIKELY), mv(0, 3);  // ABSENT: slow
    br(BR, F->blocks - 1), close();
    karg(1, sym), varg(store ? 3 : 2, ic), helper(store ? H_SETF : H_GETF), close();
  }
  // A method of a class with invariants: link its record (slots rec, rec + 1) into vm->inv; r0 = self, and then
  // whether this is an outside call. invLeave unlinks it.
  void invEnter(int rec) { addsp(1, rec), helper(H_INVENTER); }
  void invLeave(int rec) { vmb(), base(rec), mem(I64_LOAD, 3, off(rec)), mem(I64_STORE, 3, vo(&vm->inv)); }
  // After a store from outside an object: r1 = vm->invObj (rt_setf: the object, whose invariants must hold now), which
  // is cleared; nothing (0): skip to invPendingEnd.
  int invPendingBegin() {
    vmb(), mem(I64_LOAD, 3, vo(&vm->invObj)), set(R0 + 1), get(R0 + 1), i64c(0), op(I64_NE), open(IF, VOID, UNLIKELY);
    vmb(), i64c(0), mem(I64_STORE, 3, vo(&vm->invObj));
    return 0;
  }
  void invPendingEnd(int) { close(); }
  void typeCheck(uint64_t t, int site, bool numFast) {  // r0 must have type t (a number: no call when numFast)
    if (f32Type(t)) {  // an f32: a number (the helper raises for anything else), rounded to the nearest f32
      if (!numFast) isNumber(0), op(I32_EQZ), open(IF, VOID, UNLIKELY), karg(1, (int64_t)t), karg(2, site), helper(H_TYPECHK), close();
      get(R0), op(F64_REINTERPRET), op(F32_DEMOTE_F64), op(F64_PROMOTE_F32), op(I64_REINTERPRET), set(R0);
      isNumber(0), op(I32_EQZ), open(IF, VOID, UNLIKELY), i64c(0x7ff8000000000000ll), set(R0), close();  // (a NaN wasm gave a tag's bits)
      return;
    }
    if (char k = wholeType(t); k == 'w' || k == 'j') {  // a u32 or i32: inline, the helper (which raises) where it fails
      auto f = [&] { get(R0), op(F64_REINTERPRET); };
      isNumber(0), open(IF, I32, LIKELY);
      f(), op(F64_TRUNC), f(), op(F64_EQ);
      f(), op(F64_CONST), f64(k == 'w' ? 0.0 : -2147483648.0), op(F64_GE), op(I32_AND);
      f(), op(F64_CONST), f64(k == 'w' ? 4294967296.0 : 2147483648.0), op(F64_LT), op(I32_AND);
      op(ELSE), i32c(0), close();
      op(I32_EQZ), open(IF, VOID, UNLIKELY), karg(1, (int64_t)t), karg(2, site), helper(H_TYPECHK), close();
      return;
    }
    if (ObjCheck c = objCheck(t); c.kind) {  // a buffer, a list or map that keeps its type: inline (wika.h)
      isPtr(0, true), open(IF, I32, LIKELY);
      if (c.cls) {
        addr(0), mem(I32_LOAD8_U, 0, 0), i32c((int32_t)K::Inst), op(I32_EQ), open(IF, I32, LIKELY);
        addr(0), mem(I32_LOAD, 2, INST_CLS), i32c((int32_t)c.cls), op(I32_EQ);
      } else if (c.et >= 0) {
        addr(0), mem(I32_LOAD8_U, 0, 0), i32c((int32_t)K::Buf), op(I32_EQ), open(IF, I32, LIKELY);
        addr(0), mem(I32_LOAD8_U, 0, BUF_ET), i32c(c.et), op(I32_EQ);
      } else {
        addr(0), mem(I32_LOAD16_U, 1, 0), i32c(c.kind | 1 << 8), op(I32_EQ), open(IF, I32, LIKELY);
        addr(0), mem(I64_LOAD, 3, (u32)c.off), i64c((int64_t)c.etype), op(I64_EQ);
      }
      op(ELSE), i32c(0), close();
      op(ELSE), i32c(0), close();
      op(I32_EQZ), open(IF, VOID, UNLIKELY), karg(1, (int64_t)t), karg(2, site), helper(H_TYPECHK), close();
      return;
    }
    if (numFast) isNumber(0), op(I32_EQZ), open(IF, VOID, UNLIKELY);
    karg(1, (int64_t)t), karg(2, site), helper(H_TYPECHK);
    if (numFast) close();
  }
  // A function that declares effects (see gen_a64.h): the caller's vm->allowed and vm->who go to two i64 locals.
  void effectsIn(uint64_t mask, int site) {
    u32 a = F->effHome = L0 + (u32)F->k.wlocals.size(), w = a + 1;
    F->k.wlocals.push_back(I64), F->k.wlocals.push_back(I64);
    vmb(), mem(I64_LOAD, 3, vo(&vm->allowed)), set(a);
    i64c((int64_t)mask), get(a), i64c(-1), op(I64_XOR), op(I64_AND), i64c(0), op(I64_NE);  // any declared effect not allowed?
    open(IF, VOID, UNLIKELY), karg(0, site), helper(H_EFFECT), close();
    vmb(), mem(I32_LOAD, 2, vo(&vm->who)), op(I64_EXTEND_U), set(w);
    vmb(), get(a), i64c(EFF_LEVEL), op(I64_SHR_U), i64c(1), op(I64_ADD), i64c(EFF_LEVEL), op(I64_SHL), i64c((int64_t)mask), op(I64_OR);
    mem(I64_STORE, 3, vo(&vm->allowed)), vmb(), i32c(site), mem(I32_STORE, 2, vo(&vm->who));
  }
  void capAddr() { base(F->cloHome), mem(I64_LOAD, 3, off(F->cloHome)), op(I32_WRAP); }  // this closure object
  void capLoad(int i) { capAddr(), mem(I64_LOAD, 3, CLO_ENV + 8 * i), set(R0); }
  void capStore(int i) {  // inside a transaction, rt_capset saves the closure first
    txnDepth(), open(IF, VOID, UNLIKELY);
    capAddr(), op(I64_EXTEND_U), set(R0 + 1), karg(2, i), helper(H_CAPSET);
    op(ELSE), capAddr(), get(R0), mem(I64_STORE, 3, CLO_ENV + 8 * i), close();
  }

  // ---- calls: the arguments are in consecutive frame slots (the window); the callee gets its address, this frame
  // as its stack pointer, and the first NA of the n values in the window as parameters (the last may be in r0) ----
  void callArgs(int base, int n, bool lastInR0) {
    window(base), get(FP);
    for (int i = 0; i < (int)NA; i++)
      if (i >= n) i64c((int64_t)NIL);  // (an optional parameter left out: nil)
      else if (lastInR0 && i == n - 1) get(R0);
      else get(FP), mem(I64_LOAD, 3, off(base + i));
  }
  void callCode(int base, int n, bool lastInR0 = false) {  // T = the callee's table index
    callArgs(base, n, lastInR0), get(T), callTable(0), set(R0), F->depth = base, F->calls = true;
  }
  void prep(int base, int n, int sym, int sup, u32 ic) {  // T = rt_prep(window, n, sym, super class (a global, or -1), ic)
    if (sup >= 0) gmem(3, sup);
    else karg(3, 0);
    prepped(base, n);
    warg(0, base), karg(1, (int64_t)n | (int64_t)prepRoom(n + 1) << 32), karg(2, sym), ic ? varg(4, ic) : karg(4, 0), helper(H_PREP), get(R0), op(I32_WRAP), set(T);
  }
  void prepped(int base, int n) { F->maxd = std::max(F->maxd, base + prepRoom(n + 1)); }  // (see prepRoom)
  void callWindow(int base, int n, int sym, bool super) {
    if (sym && !super) {
      u32 ic = vo(&vm->ics[cache()]);
      F->callSites.push_back({sym, lastIC, false});
      if (n) ld(0, base);  // the receiver (with no arguments, r0 still holds it: see Compiler::call)
      open(BLOCK), open(BLOCK);  // $done, $miss
      isPtr(0, false), br(BR_IF, F->blocks, UNLIKELY);
      addr(0), mem(I32_LOAD, 2, 4), vmb(), mem(I32_LOAD, 2, ic + 4), op(I32_NE), br(BR_IF, F->blocks, UNLIKELY);
      vmb(), mem(I32_LOAD, 2, ic + 8), set(T), br(BR, F->blocks - 1), close();  // the method (low half)
      prep(base, n, sym, -1, ic), close();
    } else prep(base, n, sym, super ? global(F->cls).slot : -1, 0);
    callCode(base, std::max(n + 1, (int)NA));  // (a plain function: rt_prep shifted the window down; past n, what rt_prep wrote: see padded)
  }
  // C(args) for a top-level class C: allocated inline on an inline-cache hit, as in gen_a64.h.
  void ld32(u32 addr, u32 off = 0) { get(addr), mem(I32_LOAD, 2, off); }
  void constructCall(int base, int n) {
    u32 ic = vo(&vm->ics[cache()]);
    F->ctorSites.push_back(lastIC);  // (the optimizing tier's feedback)
    open(BLOCK), open(BLOCK);  // $done, $miss
    ld(0, base), get(R0), vmb(), mem(I64_LOAD, 3, ic), op(I64_NE), br(BR_IF, F->blocks, UNLIKELY);
    addr(0), set(T2);                                                                     // T2 = the class
    vmb(), ld32(T2, CLS_IRUN), op(I32_ADD), set(T3);                  // T3 = its run
    ld32(T3), set(T4), get(T4), ld32(T2, CLS_IRUN + 4), op(I32_ADD), set(T);              // T4 = cur, T = cur + size
    get(T), ld32(T3, 4), op(I32_GT_U), br(BR_IF, F->blocks, UNLIKELY);                    // the run is used up
    get(T3), get(T), mem(I32_STORE, 2, 0);
    get(T4), get(T2), mem(I64_LOAD, 3, CLS_IHDR), mem(I64_STORE, 3, 0);                  // header
    get(T4), get(T2), mem(I32_STORE, 2, offsetof(Inst, cls));
    get(T4), get(T4), i32c(sizeof(Inst)), op(I32_ADD), op(LOCAL_TEE), u(T2), mem(I32_STORE, 2, INST_SLOTS);
    open(BLOCK), open(LOOP);  // every slot, and any rounding slack after them, = ABSENT
    get(T2), get(T), op(I32_GE_U), br(BR_IF, F->blocks - 1);
    get(T2), i64c(ABSENT), mem(I64_STORE, 3, 0), get(T2), i32c(8), op(I32_ADD), set(T2), br(BR, F->blocks), close(), close();
    get(T4), op(I64_EXTEND_U), i64c(PTR), op(I64_OR), set(R0), st(0, base);
    vmb(), mem(I64_LOAD, 3, ic + 8), op(I32_WRAP), set(T), br(BR, F->blocks - 1), close();
    prep(base, n, 0, -1, ic), close();
    callCode(base, std::max(n + 1, (int)NA));
  }
  void rel(u32* stub, RelKind kind) {  // a field wasm.cpp fills in (see RelKind)
    auto& k = F->k;
    k.relKind.resize(k.rel.size()), k.rel.push_back({(int)k.c.size(), stub}), k.relKind.push_back(kind);
    for (int i = 0; i < (kind == REL_CALL ? 9 : kind == REL_BOX ? 10 : 5); i++) b(0);
  }
  // A known top-level function: if its body is in this module, a direct call (V8 runs it faster than one through
  // the table, and can inline it), else through its stub. A body the stub no longer leads to sends a direct call
  // on through the stub (finish).
  void callDirect(int base, int n, u32* stub) {  // the last argument is in r0
    if (n) st(0, slot());
    callArgs(base, n, true), rel(stub, REL_CALL);
    set(R0), F->depth = base, F->calls = true;
  }
  void closure(Fn* fn, int base, int n) {
    int c = sizeClass(CLO_ENV + 8 * n);
    bool inl = c < NCLS && sizeClasses[c] < 4096;
    if (inl) {
      u32 run = vo(&vm->runs[c]);
      open(BLOCK), open(BLOCK);  // $done, $full
      vmb(), mem(I32_LOAD, 2, run), op(LOCAL_TEE), u(T4), i32c(sizeClasses[c]), op(I32_ADD), op(LOCAL_TEE), u(T);
      vmb(), mem(I32_LOAD, 2, run + 4), op(I32_GT_U), br(BR_IF, F->blocks, UNLIKELY);
      vmb(), get(T), mem(I32_STORE, 2, run);
      get(T4), i64c((int64_t)K::Clo), mem(I64_STORE, 3, 0);
      get(T4), op(I32_CONST), rel((u32*)fn, REL_ADDR), mem(I32_STORE, 2, offsetof(Clo, fn)), get(T4), i32c(n), mem(I32_STORE, 2, offsetof(Clo, n));
      for (int i = 0; i < n; i++) get(T4), this->base(base + i), mem(I64_LOAD, 3, off(base + i)), mem(I64_STORE, 3, CLO_ENV + 8 * i);
      get(T4), op(I64_EXTEND_U), i64c(PTR), op(I64_OR), set(R0), br(BR, F->blocks - 1), close();
    }
    barg(0, box((Obj*)fn)), karg(1, n), warg(2, base), helper(H_CLOSURE), F->depth = base;
    if (inl) close();
  }
  void traceTouch(uint64_t*) {}  // wika test --changed records traces natively only
  // Each function counts its calls; at HOT, rt_hot(tier, its arguments, how many) sees which are numbers and calls tierUp.
  void hotCounter(void* tier, int first, const std::vector<int>& homes) {
    // No declared parameters, nothing to speculate on: tier 2 would only move the body to a module of its own,
    // where V8 can no longer inline it into its callers; and the counter makes it bigger.
    F->hotTier = tier, F->hotFirst = first, F->hotN = std::min((int)homes.size() - first, 7);
    if ((int)homes.size() == first) return;
    u32 ic = vo(&vm->ics[cache()]);
    ((Tier*)tier)->hotIc = lastIC;
    vmb(), vmb(), mem(I64_LOAD, 3, ic + 8), i64c(1), op(I64_ADD), op(LOCAL_TEE), u(R0), mem(I64_STORE, 3, ic + 8);
    get(R0), i64c(hotAt), op(I64_EQ), open(IF, VOID, UNLIKELY);
    get(W), i32c(8 * first), op(I32_ADD), op(I64_EXTEND_U), set(R0 + 1);
    karg(0, slotOf(tier)), karg(2, std::min((int)homes.size() - first, 7)), helper(H_HOT), close();
  }
};
