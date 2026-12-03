// The optimizing tier's wasm lowering: an ir::Func (gen_ir.h) to a wasm function body with tier 1's conventions
// (gen_wasm.h: (window, sp, a0..a3) -> value; the VM block from global 1; helpers through the table).
//
//   1. The shared passes (opt_passes.h), then two parts: the speculative code (S: everything but pass 2's generic
//      copy) and the generic copy (D), which a failed guard enters anywhere, so it isn't structured.
//   2. Each SSA value is a wasm local: f64 for a number, i64 for anything boxed (i32 for a raw address). Phi moves are
//      parallel copies through the operand stack. Constants are made at each use.
//   3. S is structured as Ramsey's "Beyond Relooper" (ICFP 2022) has it, over its reverse postorder and dominator
//      tree: a loop header is a `loop`; a dominator-tree child more than one edge goes forward into is placed after
//      a `block` its edges leave; any other edge's target is placed right where the edge is. S must be reducible.
//   4. D is one `loop` around a `br_table` on a label local (the dispatcher); an edge from S into D sets the label
//      and leaves S's outermost block, which the dispatcher follows. A D block falls into the next where it can.
//   5. The collector scans the shadow stack, not wasm locals: a boxed value live across a call or a helper goes to a
//      frame slot of its own when made (a phi: where its block starts); across a poll (or fuel), only when the
//      safepoint runs code; one made in S that D needs across a call, where D is entered.
#pragma once
#include "opt_passes.h"
#include "wasm.h"
#include "buffer_loop.h"

bool interpSupportsOpcode(uint8_t op);

namespace lower {
using namespace wa;
struct LowerWasm : Passes {
  Code k;
  int line = 0;
  bool* interpreted;
  explicit LowerWasm(ir::Func& fn, bool* interpreted = nullptr) : Passes(fn), interpreted(interpreted) {
    numSlots = true, carryEnds = true, quietPolls = ONE_THREAD, f32Regs = true;
    staticBufferVectors = interpMode && interpreted;
    vectorLanes = !interpMode || staticBufferVectors ? 2 : 0;
    vectorSums = !interpMode || staticBufferVectors;
    bufferOnlyVectors = true;
  }
  enum : uint8_t { RETURN_ = 0x0f, DROP = 0x1a, BR_TABLE = 0x0e, F64_SQRT = 0x9f, THROW = 0x08, I32_MUL = 0x6c, V128 = 0x7b };
  enum { NOHINT = -1, UNLIKELY = 0, LIKELY = 1 };

  // ---- emission ----
  void b(uint8_t x) { k.c.push_back(x); }
  void op(uint8_t o) {
    if (interpreted && *interpreted && !interpSupportsOpcode(o)) {
      *interpreted = false;
      if (::verbose) fprintf(stderr, "[wika] interpreter: opcode 0x%x needs the baseline tier\n", o);
    }
    auto& ln = k.lines;
    if (ln.empty() || ln.back().second != line) ln.push_back({(int)k.c.size(), line});
    b(o);
  }
  void u(uint64_t v) { uleb(k.c, v); }
  void get(u32 l) { op(LOCAL_GET), u(l); }
  void set(u32 l) { op(LOCAL_SET), u(l); }
  void tee(u32 l) { op(LOCAL_TEE), u(l); }
  void i32c(int32_t v) { op(I32_CONST), sleb(k.c, v); }
  void i64c(int64_t v) { op(I64_CONST), sleb(k.c, v); }
  void f64c(uint64_t bits) { op(F64_CONST); for (int i = 0; i < 8; i++) b(uint8_t(bits >> (8 * i))); }
  void f32c(uint32_t bits) { op(F32_CONST); for (int i = 0; i < 4; i++) b(uint8_t(bits >> (8 * i))); }
  void mem(uint8_t o, u32 align, u32 off) { op(o), u(align), u(off); }
  void hint(int h) { if (h >= 0) k.hints.push_back({(int)k.c.size(), (uint8_t)h}); }
  void rel(void* target, RelKind kind) {  // a field wasm.cpp fills in (see RelKind)
    k.relKind.resize(k.rel.size()), k.rel.push_back({(int)k.c.size(), target}), k.relKind.push_back(kind);
    for (int i = 0; i < (kind == REL_CALL ? 9 : kind == REL_BOX ? 10 : 5); i++) b(0);
  }
  void vconst(uint64_t v) { isObj(v) ? (op(I64_CONST), rel((void*)(uintptr_t)(v & ADDR), REL_BOX)) : i64c((int64_t)v); }
  static u32 vo(const void* p) { return (u32)((const char*)p - (const char*)vm); }
  u32 vmL = 0, lblL = 0, actL = 0, excL = 0, resumeL = 0;  // (try: the one open, the value thrown, a catch re-entering)
  void vmb() { get(vmL); }

  // Labels: what each open block, loop or if is (its kind, and the block it leads to), for branches to name it.
  enum LabKind { FOLLOW, LOOPHEAD, OTHER, TOD, DISP };
  struct Lab { LabKind kind; int b; };
  std::vector<Lab> labs;
  void open(uint8_t kind, uint8_t type = VOID, int h = NOHINT, Lab l = {OTHER, -1}) { hint(h), op(kind), b(type), labs.push_back(l); }
  void close() { op(ENDOP), labs.pop_back(); }
  int nest() { return (int)labs.size(); }
  void brA(uint8_t o, int d, int h = NOHINT) { hint(h), op(o), u(nest() - d); }  // to the d-th open label (as gen_wasm.h's br)
  u32 depthOf(LabKind kind, int blk) {
    for (int i = (int)labs.size() - 1; i >= 0; i--)
      if (labs[i].kind == kind && labs[i].b == blk) return u32(labs.size() - 1 - i);
    no("a branch target out of reach (an irreducible loop?)");
  }

  // ---- values ----
  std::vector<int> loc;  // value -> its local (-1: none)
  uint8_t wty(int v) {
    ir::Op o = f.ins[v].op;
    if (o == ir::SLOTS || o == ir::LISTBASE || o == ir::BUFBASE || o == ir::VECBASE) return I32;
    if (ty[v] == ir::V128) return V128;
    return ty[v] == ir::NUM ? (f.ins[v].ty == ir::F32 ? F32 : F64) : I64;  // (F32: Passes::f32Kinds' singles)
  }
  u32 sumL = 0;  // an f64 (C_ORDERED)
  u32 fT = 0;    // an f64 (an f32s's number, to make its NaN the one NaN)
  u32 fSingle = 0;
  u32 newLocal(uint8_t t) { k.wlocals.push_back(t); return L0 + (u32)k.wlocals.size() - 1; }
  void push(int v, uint8_t want) {  // v's bits, as want
    v = v < 0 ? 0 : R(v);
    if (isConst(v)) {
      uint64_t bits = v ? (uint64_t)f.ins[v].k : 0;
      if (want == F64) return f64c(bits);
      if (want == F32) return f32c((uint32_t)bits);
      if (v && want == I64 && (f.ins[v].flags & 2)) return i64c((int64_t)bits);  // (a raw integer, never an object's bits)
      if (want == I32) return i32c((int32_t)bits);
      return v && (size_t)v < raw.size() && raw[v] ? i64c((int64_t)bits) : vconst(bits);
    }
    if (loc[v] < 0) no("a value with no place");
    get((u32)loc[v]);
    uint8_t have = wty(v);
    if (have == want) return;
    if (have == F32 || want == F32 || have == V128 || want == V128) no("a floating-point value read as another type");
    if (have == F64 && want == I64) op(I64_REINTERPRET);
    else if (have == I64 && want == F64) op(F64_REINTERPRET);
    else if (have == I64 && want == I32) op(I32_WRAP);
    else if (have == I32 && want == I64) op(I64_EXTEND_U);
    else if (have == F64 && want == I32) op(I64_REINTERPRET), op(I32_WRAP);
    else if (have == I32 && want == F64) op(I64_EXTEND_U), op(F64_REINTERPRET);
  }
  void def(int v) {  // the value on the operand stack is v's
    if (loc[v] < 0) return void(op(DROP));
    set((u32)loc[v]);
    if (spillDef[v]) spill(v);
  }
  void spill(int v) { get(FP), push(v, I64), mem(I64_STORE, 3, slotOff(slot[v])); }

  // ---- tag tests (gen_wasm.h): bits 50..62 all set = not a number; bits 50..63 all set = a pointer ----
  void isNumTop() { i64c(1), op(I64_SHL), i64c(51), op(I64_SHR_U), i64c(0x1fff), op(I64_NE); }  // (the i64 on the stack)
  void isNumber(u32 l) { get(l), isNumTop(); }
  void isPtr(u32 l, bool eq) { get(l), i64c(50), op(I64_SHR_U), i64c(0x3fff), op(eq ? I64_EQ : I64_NE); }
  void addr(u32 l) { get(l), op(I32_WRAP); }
  void truthyTop() { i64c(1), op(I64_OR), i64c((int64_t)FALSE_), op(I64_NE); }
  void callH(int h) {  // the arguments are on the stack (as HSIG[h]); the result too, after
    get(FP), op(GLOBAL_SET), u(0);  // (C++ frames go below this one)
    i32c((int32_t)slotOf(vm->helpers[h])), op(CALL_INDIRECT), u(1 + h), u(0);
  }
  static constexpr uint8_t CMP[] = {F64_EQ, F64_NE, F64_LT, F64_LE, F64_GT, F64_GE};

  // ---- the parts, the structure, liveness ----
  // S: what block 0 reaches without entering pass 2's copy. D: pass 2's copy and try's landings, and all they reach.
  // A block in both (the code after a try, which its catch reaches too) is emitted twice, once in each.
  std::vector<char> inS, inD, merge, loopHead;
  std::vector<int> dIdx, dOrder, sAt, sIdom;  // D's cases; S's reverse postorder and dominators (its own: no landings)
  std::vector<std::vector<int>> kids;        // S's dominator tree
  bool sOnly(int b) { return inS[b] && !inD[b]; }
  bool sDominates(int a, int b) {
    for (;;) {
      if (a == b) return true;
      if (b == 0 || sIdom[b] < 0) return false;
      b = sIdom[b];
    }
  }
  void parts() {
    size_t nb = f.blocks.size();
    inS.assign(nb, 0), inD.assign(nb, 0), merge.assign(nb, 0), loopHead.assign(nb, 0), dIdx.assign(nb, -1), kids.assign(nb, {});
    std::vector<int> work;
    for (int b : rpo) if (f.blocks[b].generic || f.blocks[b].landing) inD[b] = 1, work.push_back(b);
    while (!work.empty()) {
      int b = work.back();
      work.pop_back();
      for (int s : f.blocks[b].succ) if (s >= 0 && !inD[s]) inD[s] = 1, work.push_back(s);
    }
    // S in reverse postorder, by a DFS from block 0 that stays out of pass 2's copy
    std::vector<int> post, state(nb, 0);
    std::vector<std::pair<int, int>> stack{{0, 0}};
    state[0] = 1;
    while (!stack.empty()) {
      auto& [b, i] = stack.back();
      if (i < 2) {
        int s = f.blocks[b].succ[i++];
        if (s >= 0 && !state[s] && !f.blocks[s].generic) state[s] = 1, stack.push_back({s, 0});
        continue;
      }
      post.push_back(b), stack.pop_back();
    }
    std::vector<int> srpo(post.rbegin(), post.rend());
    sAt.assign(nb, -1);
    for (int i = 0; i < (int)srpo.size(); i++) sAt[srpo[i]] = i, inS[srpo[i]] = 1;
    std::vector<std::vector<int>> sp(nb);  // S's edges, by target
    for (int b : srpo) for (int s : f.blocks[b].succ) if (s >= 0 && inS[s]) sp[s].push_back(b);
    sIdom.assign(nb, -1), sIdom[0] = 0;  // (Cooper, Harvey and Kennedy)
    auto meet = [&](int a, int c) {
      while (a != c) {
        while (sAt[a] > sAt[c]) a = sIdom[a];
        while (sAt[c] > sAt[a]) c = sIdom[c];
      }
      return a;
    };
    for (bool again = true; again;) {
      again = false;
      for (int b : srpo) {
        if (b == 0) continue;
        int d = -1;
        for (int p : sp[b]) if (sIdom[p] >= 0) d = d < 0 ? p : meet(p, d);
        if (d != sIdom[b]) sIdom[b] = d, again = true;
      }
    }
    for (int b : srpo) {
      int fwd = 0;
      for (int p : sp[b])
        if (sAt[p] >= sAt[b]) {
          if (!sDominates(b, p)) no("an irreducible loop");
          loopHead[b] = 1;
        } else fwd++;
      merge[b] = fwd > 1;
      if (b != 0) kids[sIdom[b]].push_back(b);
    }
    for (int b : order) if (inD[b]) dIdx[b] = (int)dOrder.size(), dOrder.push_back(b);
    for (int b : rpo) if (inD[b] && dIdx[b] < 0) dIdx[b] = (int)dOrder.size(), dOrder.push_back(b);
  }
  bool tracked(int v) {  // a value that needs a place
    if (v <= 0 || isConst(v) || f.fwd[v] >= 0) return false;
    switch (f.ins[v].op) {
      case ir::GSTORE: case ir::POLL: case ir::TYPECHK: case ir::VMSTORE: case ir::SETSLOT: case ir::SETELEM: case ir::TRYBEGIN:
      case ir::TRYEND: case ir::TSTORE: case ir::FUEL: case ir::CAPSTORE: case ir::INVLEAVE: case ir::JMP: case ir::BRANCH:
      case ir::RET: case ir::UNDEF: case ir::REENTER: return false;
      default: return true;
    }
  }
  template <class Fn> void uses(const Ins& i, Fn fn) {
    if (i.op == ir::PHI) return;
    if (i.a > 0) fn(R(i.a));
    if (i.b > 0) fn(R(i.b));
    for (int a : i.args)
      if (a > 0) {
        fn(R(a));
        if (i.op == ir::REENTER && reBox[R(a)]) for (int x : f.ins[R(a)].args) if (x > 0) fn(R(x));  // (made there)
      }
  }
  // A wide integer or vector box used only by REENTER is made on that path.
  std::vector<char> reBox;
  void reBoxes() {
    size_t n = f.ins.size();
    reBox.assign(n, 0);
    std::vector<char> other(n, 0), byRe(n, 0);
    for (size_t v = 1; v < n; v++) {
      const Ins& i = f.ins[v];
      if (f.fwd[v] >= 0 || i.block < 0) continue;
      auto mark = [&](int a) { if (a > 0) (i.op == ir::REENTER ? byRe : other)[R(a)] = 1; };
      if (i.a > 0) mark(i.a);
      if (i.b > 0) mark(i.b);
      for (int a : i.args) mark(a);
    }
    for (size_t v = 1; v < n; v++)
      reBox[v] = f.fwd[v] < 0 && ((f.ins[v].op == ir::HELPER && f.ins[v].sub == H_WIDE) || ir::vecBoxSize(f.ins[v])) && byRe[v] && !other[v];
  }
  // Safepoints: where the collector may run (a call, a helper, the slow path of a generic operation)
  static bool gcPoint(const Ins& i) {
    switch (i.op) {
      case ir::CALL: case ir::CALLW: case ir::CONSTRUCT: case ir::HELPER: case ir::POLL: case ir::FIELD: case ir::INDEX:
      case ir::LISTPUSH: case ir::COLLECT: case ir::NEG: case ir::TYPECHK: case ir::FUEL: case ir::EFFIN: case ir::CAPSTORE:
      case ir::INVENTER: case ir::REENTER: case ir::VECMAKE: case ir::NEWINST: return true;
      case ir::BIN: return !(i.flags == 3 && i.sub != O_MOD && i.sub < O_BAND);
      case ir::BRANCH: return (i.sub == ir::C_CMP && i.flags != 3) || i.sub == ir::C_POLL;
      default: return false;
    }
  }
  // (a checked list's push: the collector runs only in its out-of-line call)
  static bool rare(const Ins& i) {
    return i.op == ir::POLL || i.op == ir::FUEL || i.op == ir::REENTER || (i.op == ir::BRANCH && i.sub == ir::C_POLL) ||
           (i.op == ir::LISTPUSH && (i.flags & 1));
  }
  std::map<int, u32> reL;  // each REENTER's counter
  std::vector<char> spillDef, needSlot;
  std::vector<int> slot;
  std::map<int, std::vector<int>> rareLive;  // a poll (or fuel) -> the boxed values live across it
  std::map<int, std::vector<int>> dEntry;    // a D block entered from S -> the values made in S it stores
  int nslots = 0;
  // Raw integers (a loop counter's copy, a bytes' end, and the constants they start from or meet): no GC values, so
  // never rooted, and a constant among them is its bits, though they may look like a boxed object's (-1 does).
  std::vector<char> raw;
  void rawValues() {
    size_t n = f.ins.size();
    raw.assign(n, 0);
    auto konst = [&](int a) { if (a > 0 && f.ins[R(a)].op == ir::CONST) raw[R(a)] = 1; };
    for (size_t v = 1; v < n; v++) {  // the raw operands of raw operations
      if (f.fwd[v] >= 0) continue;
      const ir::Ins& i = f.ins[v];
      if (i.op == ir::IADD || (i.op == ir::BRANCH && i.sub == ir::C_ICMP)) konst(i.a), konst(i.b);
      else if (i.op == ir::BRANCH && i.sub == ir::C_INBOUNDS && (i.flags & 1)) konst(i.a), konst(i.b);
      else if ((i.op == ir::ELEM || i.op == ir::SETELEM) && (i.flags & 1)) konst(i.b);
      else if (i.op == ir::ADDI || i.op == ir::FOFI || i.op == ir::I32NUM) konst(i.a);
      else if (i.op == ir::LISTPUSH) for (int a : i.args) konst(a);
    }
    for (bool again = true; again;) {
      again = false;
      for (size_t v = 1; v < n; v++) {
        if (raw[v] || f.fwd[v] >= 0) continue;
        const ir::Ins& i = f.ins[v];
        bool r = i.op == ir::IADD || i.op == ir::ADDI || i.op == ir::INTOF || i.op == ir::FTOI32 || i.op == ir::LISTEND ||
                 (i.op == ir::ELEM && (i.flags & ir::ELEM_RAW_WORD)) ||
                 (i.op == ir::LISTPUSH && !i.args.empty());
        if (i.op == ir::PHI) for (int a : i.args) if (a > 0 && raw[R(a)]) r = true;
        if (!r) continue;
        raw[v] = 1, again = true;
        if (i.op == ir::PHI) for (int a : i.args) konst(a);
      }
    }
  }
  void liveness() {
    reBoxes();
    size_t n = f.ins.size(), nw = (n + 63) / 64, nb = f.blocks.size();
    using Set = std::vector<uint64_t>;
    auto on = [](Set& s, int v) { s[v >> 6] |= 1ull << (v & 63); };
    auto off = [](Set& s, int v) { s[v >> 6] &= ~(1ull << (v & 63)); };
    std::vector<Set> in(nb, Set(nw)), out(nb, Set(nw));
    auto liveOut = [&](int b) {
      Set live(nw);
      for (int s : f.blocks[b].succ) {  // what each successor takes in, less its phis, and their values from here
        if (s < 0) continue;
        Set takes = in[s];
        int idx = int(std::find(f.blocks[s].preds.begin(), f.blocks[s].preds.end(), b) - f.blocks[s].preds.begin());
        auto ps = phis(s);
        for (int ph : ps) off(takes, ph);  // (all first: a phi may be another's value, as when two swap)
        for (int ph : ps)
          if (idx < (int)f.ins[ph].args.size()) if (int a = R(f.ins[ph].args[idx]); tracked(a)) on(takes, a);
        for (size_t w = 0; w < nw; w++) live[w] |= takes[w];
      }
      return live;
    };
    for (bool again = true; again;) {
      again = false;
      for (int i = (int)rpo.size() - 1; i >= 0; i--) {
        int b = rpo[i];
        Set live = liveOut(b);
        if (live != out[b]) out[b] = live, again = true;
        auto& code = f.blocks[b].code;
        for (int j = (int)code.size() - 1; j >= 0; j--) {
          int v = code[j];
          if (f.fwd[v] >= 0) continue;
          off(live, v);
          uses(f.ins[v], [&](int a) { if (tracked(a)) on(live, a); });
        }
        if (live != in[b]) in[b] = live, again = true;
      }
    }
    spillDef.assign(n, 0), needSlot.assign(n, 0), slot.assign(n, -1);
    std::vector<char> proven(n, 0);  // a number the parser proved one (a call to a function that returns numbers)
    for (size_t v = 0; v < n; v++) if (f.ins[v].op == ir::NUMOF && (f.ins[v].flags & 1) && f.fwd[v] < 0) proven[R(f.ins[v].a)] = 1;
    // (an argument: the caller's window holds it; a proven number holds nothing)
    rawValues();
    auto boxed = [&](int v) { return tracked(v) && ty[v] == ir::ANY && f.ins[v].op != ir::PARAM && wty(v) == I64 && !proven[v] && !raw[v]; };
    for (int b : rpo) {
      Set live = out[b];
      auto& code = f.blocks[b].code;
      for (int j = (int)code.size() - 1; j >= 0; j--) {
        int v = code[j];
        if (f.fwd[v] >= 0) continue;
        off(live, v);
        if (gcPoint(f.ins[v]))
          for (size_t w = 0; w < nw; w++)
            for (uint64_t bits = live[w]; bits; bits &= bits - 1) {
              int x = int(w * 64 + __builtin_ctzll(bits));
              if (!boxed(x)) continue;
              if (sOnly(f.ins[x].block) && !inS[b]) needSlot[x] = 1;  // (stored where D is entered: dEntry)
              else if (rare(f.ins[v])) rareLive[v].push_back(x), needSlot[x] = 1;
              else spillDef[x] = needSlot[x] = 1;
            }
        if (f.ins[v].op == ir::REENTER)  // (its arguments, past the call it makes)
          for (int a : f.ins[v].args) if (a > 0 && boxed(R(a)) && !(sOnly(f.ins[R(a)].block) && !inS[b])) rareLive[v].push_back(R(a)), needSlot[R(a)] = 1;
        uses(f.ins[v], [&](int a) { if (tracked(a)) on(live, a); });
      }
    }
    for (size_t v = 1; v < n; v++) if (needSlot[v]) slot[v] = nslots++;
    for (int t : dOrder) {  // D entered from S: what it needs made in S, stored on the way in
      bool fromS = false;
      for (int p : f.blocks[t].preds) if (!inS[t] && p < (int)nb && inS[p]) fromS = true;
      if (!fromS) continue;
      for (size_t w = 0; w < nw; w++)
        for (uint64_t bits = in[t][w]; bits; bits &= bits - 1) {
          int x = int(w * 64 + __builtin_ctzll(bits));
          if (needSlot[x] && !spillDef[x] && sOnly(f.ins[x].block)) dEntry[t].push_back(x);
        }
    }
    use.assign(n, 0), reOnly.assign(n, 0);
    std::vector<char> other(n, 0);  // used by something but a REENTER
    for (int b : rpo)
      for (int v : f.blocks[b].code)
        if (f.fwd[v] < 0) {
          if (f.ins[v].op != ir::REENTER) {
            if (f.ins[v].op == ir::PHI) { for (int a : f.ins[v].args) if (a > 0) other[R(a)] = 1; }
            else uses(f.ins[v], [&](int a) { other[a] = 1; });
          }
          if (f.ins[v].op == ir::PHI) { for (int a : f.ins[v].args) if (a > 0) use[R(a)] = 1; }
          else uses(f.ins[v], [&](int a) { use[a] = 1; });
        }
    for (size_t v = 1; v < n; v++) reOnly[v] = f.ins[v].op == ir::FOFI && f.fwd[v] < 0 && use[v] && !other[v];
  }
  std::vector<char> use;  // used anywhere
  std::vector<char> reOnly;  // a FOFI only REENTERs use: made there, in their rare call's way, not each time round

  // ---- the frame: FP = sp - size; from FP up, the argument window, the collector's slots, invariant records ----
  int wslots = 0, invBase = 0, tryBase = 0, copyBase = 0, size = 0;
  u32 bufferPlanOffset = 0;
  std::map<int64_t, int> invAt, copyAt;  // an invariant record (tier 1's slot); a location's copy for try's catches
  bool anyTry = false;
  // A try's record, six words: vm->txn, vm->allowed, vm->hstack, vm->who (and budgets), vm->inv as it began; the
  // try open around it (its index + 1) and its landing (D's case), two i32s.
  u32 recOff(int64_t t) const { return slotOff(tryBase + 6 * (int)t); }
  u32 copyOff(int64_t var) const { return slotOff(copyBase + copyAt.at(var)); }
  u32 slotOff(int s) const { return u32(8 * (wslots + s)); }
  int tries = 0;
  void frame() {
    for (int b : rpo)
      for (int v : f.blocks[b].code) {
        Ins& i = f.ins[v];
        if (f.fwd[v] >= 0) continue;
        if (i.op == ir::CALLW || i.op == ir::CONSTRUCT || i.op == ir::COLLECT || i.op == ir::CALL) wslots = std::max(wslots, (int)i.args.size());
        if (i.op == ir::CALLW || i.op == ir::CONSTRUCT) wslots = std::max(wslots, prepRoom((int)i.args.size()));  // (rt_prep's padding)
        if (i.op == ir::LISTPUSH) wslots = std::max(wslots, 2);
        if (i.op == ir::INVENTER || i.op == ir::INVLEAVE) invAt.try_emplace(i.k, (int)invAt.size());
        if (i.op == ir::TRYBEGIN || i.op == ir::TRYEND) tries = std::max(tries, (int)i.k + 1), anyTry |= i.op == ir::TRYBEGIN;
        if (i.op == ir::TSTORE || i.op == ir::TLOAD) copyAt.try_emplace(i.k, (int)copyAt.size());
        if (i.op == ir::REENTER && f.osrBlock < 0) wslots = std::max(wslots, f.reSlots);  // (the window: free between calls)
      }
    invBase = nslots, tryBase = invBase + 2 * (int)invAt.size(), copyBase = tryBase + 6 * tries;
    int words = wslots + copyBase + (int)copyAt.size();
    if (staticBufferVectors && !f.vloops.empty()) {
      size_t count = 0;
      for (const auto& loop : f.vloops) count = std::max(count, loop.nodes.size());
      bufferPlanOffset = u32(words * 8);
      words += (sizeof(bufferloop::Plan) + count * sizeof(bufferloop::Node)) / 8;
    }
    if (words > 4000) no("a frame that large");
    size = (words * 8 + 15) & ~15;
    if (!size && f.calls) size = 16;  // (keeps the stack check, for recursion)
  }

  // ---- calls: the window at FP; the callee gets its address, this frame as its sp, and the first NA values ----
  void toWindow(const std::vector<int>& args) {
    for (size_t j = 0; j < args.size(); j++) get(FP), push(args[j], I64), mem(I64_STORE, 3, u32(8 * j));
  }
  void callCode(int n) {  // T = the callee's table index; window[0..n] its arguments
    get(FP), get(FP);
    for (int i = 0; i < (int)NA; i++)
      if (i < n) get(FP), mem(I64_LOAD, 3, u32(8 * i));
      else i64c((int64_t)NIL);  // (an optional parameter left out: nil)
    get(T), op(CALL_INDIRECT), u(0), u(0);
  }
  void prep(int n, int sym, int64_t superSlot, int ic) {  // T = rt_prep(window, n, sym, super class or 0, ic or 0)
    get(FP), i64c((int64_t)n | (int64_t)prepRoom(n + 1) << 32), i64c(sym);
    if (superSlot >= 0) vmb(), mem(I64_LOAD, 3, vo(&vm->globals[superSlot]));
    else i64c(0);
    if (ic >= 0) vmb(), i32c((int32_t)vo(&vm->ics[ic])), op(I32_ADD);
    else i32c(0);
    callH(H_PREP), set(T);
  }
  void callWindow(int n, int sym, bool super, int ic, int64_t superSlot) {  // window[0..n], the receiver first
    if (sym && !super) {
      u32 io = vo(&vm->ics[ic]);
      get(FP), mem(I64_LOAD, 3, 0), set(R0);
      open(BLOCK), open(BLOCK);  // $done, $miss
      isPtr(R0, false), brA(BR_IF, nest(), UNLIKELY);
      addr(R0), mem(I32_LOAD, 2, 4), vmb(), mem(I32_LOAD, 2, io + 4), op(I32_NE), brA(BR_IF, nest(), UNLIKELY);
      vmb(), mem(I32_LOAD, 2, io + 8), set(T), brA(BR, nest() - 1), close();  // the method
      prep(n, sym, -1, ic), close();
    } else prep(n, sym, super ? superSlot : -1, -1);
    callCode(std::max(n + 1, (int)NA));  // (a plain function: rt_prep shifted the window down; past n, what rt_prep wrote)
  }
  void construct(int n, int ic) {  // C(args): allocated inline on an inline cache hit (gen_wasm.h constructCall)
    u32 io = vo(&vm->ics[ic]);
    auto ld32 = [&](u32 a, u32 o) { get(a), mem(I32_LOAD, 2, o); };
    open(BLOCK), open(BLOCK);  // $done, $miss
    get(FP), mem(I64_LOAD, 3, 0), tee(R0), vmb(), mem(I64_LOAD, 3, io), op(I64_NE), brA(BR_IF, nest(), UNLIKELY);
    addr(R0), set(T2);
    vmb(), ld32(T2, CLS_IRUN), op(I32_ADD), set(T3);
    ld32(T3, 0), set(T4), get(T4), ld32(T2, CLS_IRUN + 4), op(I32_ADD), set(T);
    get(T), ld32(T3, 4), op(I32_GT_U), brA(BR_IF, nest(), UNLIKELY);
    get(T3), get(T), mem(I32_STORE, 2, 0);
    get(T4), get(T2), mem(I64_LOAD, 3, CLS_IHDR), mem(I64_STORE, 3, 0);
    get(T4), get(T2), mem(I32_STORE, 2, offsetof(Inst, cls));
    get(T4), get(T4), i32c(sizeof(Inst)), op(I32_ADD), tee(T2), mem(I32_STORE, 2, INST_SLOTS);
    open(BLOCK), open(LOOP);  // every slot = ABSENT
    get(T2), get(T), op(I32_GE_U), brA(BR_IF, nest() - 1);
    get(T2), i64c((int64_t)ABSENT), mem(I64_STORE, 3, 0), get(T2), i32c(8), op(I32_ADD), set(T2), brA(BR, nest()), close(), close();
    get(FP), get(T4), op(I64_EXTEND_U), i64c((int64_t)PTR), op(I64_OR), mem(I64_STORE, 3, 0);
    vmb(), mem(I64_LOAD, 3, io + 8), op(I32_WRAP), set(T), brA(BR, nest() - 1), close();
    prep(n, 0, -1, ic), close();
    callCode(std::max(n + 1, (int)NA));
  }
  void field(Ins& i) {  // the result in R0 (gen_wasm.h field)
    bool st = i.sub;
    u32 io = vo(&vm->ics[i.ic]);
    push(i.a, I64), set(R0);
    if (st) push(i.b, I64), set(R0 + 2);
    open(BLOCK), open(BLOCK);  // $done, $miss
    isPtr(R0, false), brA(BR_IF, nest(), UNLIKELY);
    addr(R0), mem(I64_LOAD, 3, 0), vmb(), mem(I64_LOAD, 3, io), op(I64_NE), brA(BR_IF, nest(), UNLIKELY);
    if (st) {
      vmb(), mem(I32_LOAD, 2, io + 12), i32c(1), op(I32_AND), isNumber(R0 + 2), op(I32_EQZ), op(I32_AND), brA(BR_IF, nest(), UNLIKELY);
      {  // 4: a u32 (with 8: an i32) field, so the value must be whole and in range (gen_wasm.h)
        auto bit = [&](int b) { vmb(), mem(I32_LOAD, 2, io + 12), i32c(b), op(I32_AND); };
        auto f = [&] { get(R0 + 2), op(F64_REINTERPRET); };
        bit(4), op(I32_EQZ), op(I32_EQZ), f(), op(F64_TRUNC), f(), op(F64_EQ);  // (the bit as 0 or 1)
        f(), f64c(0xc1e0000000000000), f64c(0), bit(8), op(SELECT), op(F64_GE), op(I32_AND);
        f(), f64c(0x41e0000000000000), f64c(0x41f0000000000000), bit(8), op(SELECT), op(F64_LT), op(I32_AND);
        op(I32_EQZ), op(I32_AND), brA(BR_IF, nest(), UNLIKELY);
      }
      // 16: an f32 field, the number rounded (gen_wasm.h)
      vmb(), mem(I32_LOAD, 2, io + 12), i32c(16), op(I32_AND), open(IF, VOID);
      get(R0 + 2), op(F64_REINTERPRET), op(F32_DEMOTE_F64), op(F64_PROMOTE_F32), op(I64_REINTERPRET), set(R0 + 2);
      isNumber(R0 + 2), op(I32_EQZ), open(IF, VOID, UNLIKELY), i64c(0x7ff8000000000000ll), set(R0 + 2), close(), close();
      vmb(), mem(I32_LOAD, 2, io + 12), i32c(2), op(I32_AND), open(IF, VOID, UNLIKELY), vmb(), get(R0), mem(I64_STORE, 3, vo(&vm->invObj)), close();
    }
    addr(R0), mem(I32_LOAD, 2, INST_SLOTS), vmb(), mem(I32_LOAD, 2, io + 8), i32c(3), op(I32_SHL), op(I32_ADD), set(T);
    if (st) get(T), get(R0 + 2), mem(I64_STORE, 3, 0), get(R0 + 2), set(R0);
    else get(T), mem(I64_LOAD, 3, 0), tee(R0 + 3), i64c((int64_t)ABSENT), op(I64_EQ), brA(BR_IF, nest(), UNLIKELY), get(R0 + 3), set(R0);
    brA(BR, nest() - 1), close();
    get(R0), i64c(i.k);
    if (st) get(R0 + 2);
    vmb(), i32c((int32_t)io), op(I32_ADD), callH(st ? H_SETF : H_GETF), set(R0), close();
  }
  void index(Ins& i) {  // the result in R0 (gen_wasm.h index)
    bool store = i.sub;
    push(i.a, I64), set(R0), push(i.b, I64), set(R0 + 1);
    if (store) push(i.args[0], I64), set(R0 + 2);
    auto idx = [&] { get(R0 + 1), op(F64_REINTERPRET); };
    auto val = [&] { get(R0 + 2), op(F64_REINTERPRET); };
    open(BLOCK), open(BLOCK);  // $done, $miss
    int done = nest() - 1, miss = nest();
    isPtr(R0, false), brA(BR_IF, miss, UNLIKELY);
    if (store) vmb(), mem(I32_LOAD, 2, vo(&vm->txn)), brA(BR_IF, miss, UNLIKELY);
    idx(), f64c(0), op(F64_GE), op(I32_EQZ), brA(BR_IF, miss, UNLIKELY);
    addr(R0), mem(store ? I32_LOAD16_U : I32_LOAD8_U, 0, 0), set(T3);
    open(BLOCK);  // $notList
    get(T3), i32c((int)K::List), op(I32_NE), brA(BR_IF, nest());
    open(BLOCK);  // $bytes: a list of bytes (List::bits), whose values' length is 0 (gen_wasm.h's index)
    addr(R0), mem(I32_LOAD, 2, LIST_V), set(T2);
    idx(), addr(R0), mem(I32_LOAD, 2, LIST_V + 4);
    if (!vecCount) get(T2), op(I32_SUB), i32c(3), op(I32_SHR_U);
    op(F64_CONVERT_I32_U), op(F64_LT), op(I32_EQZ), brA(BR_IF, nest());
    get(T2), idx(), op(I32_TRUNC_F64_U), i32c(3), op(I32_SHL), op(I32_ADD), set(T);
    if (store) get(T), get(R0 + 2), mem(I64_STORE, 3, 0), get(R0 + 2), set(R0);
    else get(T), mem(I64_LOAD, 3, 0), set(R0);
    brA(BR, done), close();
    idx(), addr(R0), mem(I32_LOAD, 2, LIST_B + 4);
    if (!vecCount) addr(R0), mem(I32_LOAD, 2, LIST_B), op(I32_SUB);
    op(F64_CONVERT_I32_U), op(F64_LT), op(I32_EQZ), brA(BR_IF, miss, UNLIKELY);
    addr(R0), mem(I32_LOAD, 2, LIST_B), idx(), op(I32_TRUNC_F64_U), op(I32_ADD), set(T);
    if (store) {
      get(R0 + 2), i64c((int64_t)FALSE_), op(I64_SUB), i64c(2), op(I64_LT_U), op(I32_EQZ), brA(BR_IF, miss, UNLIKELY);
      get(T), get(R0 + 2), op(I32_WRAP), i32c((int32_t)(u32)FALSE_), op(I32_SUB), mem(I32_STORE8, 0, 0), get(R0 + 2), set(R0);
    } else get(T), mem(I32_LOAD8_U, 0, 0), op(I64_EXTEND_U), i64c((int64_t)FALSE_), op(I64_ADD), set(R0);
    brA(BR, done), close();
    get(T3), i32c((int)K::Buf), op(I32_NE), brA(BR_IF, miss, UNLIKELY);
    if (store) isNumber(R0 + 2), op(I32_EQZ), brA(BR_IF, miss, UNLIKELY);
    idx(), addr(R0), mem(I32_LOAD, 2, BUF_N), op(F64_CONVERT_I32_U), op(F64_LT), op(I32_EQZ), brA(BR_IF, miss, UNLIKELY);
    addr(R0), mem(I32_LOAD8_U, 0, BUF_ET), set(T3);
    addr(R0), mem(I32_LOAD, 2, BUF_P), set(T);
    idx(), op(I32_TRUNC_F64_U), set(T2);
    for (char et : {'d', 'f', 'i', 'b', 'u'}) {
      int sh = et == 'd' ? 3 : et == 'b' ? 0 : 2;
      auto at = [&] { get(T), get(T2); if (sh) i32c(sh), op(I32_SHL); op(I32_ADD); };
      get(T3), i32c(et), op(I32_EQ), open(IF, VOID);
      if (et == 'd') {
        if (store) at(), get(R0 + 2), mem(I64_STORE, 3, 0), get(R0 + 2), set(R0);
        else at(), mem(I64_LOAD, 3, 0), set(R0);
      } else if (et == 'f') {
        if (store) at(), val(), op(F32_DEMOTE_F64), mem(F32_STORE, 2, 0), get(R0 + 2), set(R0);
        else {
          at(), mem(F32_LOAD, 2, 0), at(), mem(F32_LOAD, 2, 0), op(F32_EQ), op(I32_EQZ), brA(BR_IF, miss, UNLIKELY);
          at(), mem(F32_LOAD, 2, 0), op(F64_PROMOTE_F32), op(I64_REINTERPRET), set(R0);
        }
      } else if (store) {
        double lo = et == 'i' ? -2147483648.0 : 0, hi = et == 'i' ? 2147483647.0 : et == 'u' ? 4294967295.0 : 255;
        val(), val(), op(F64_TRUNC), op(F64_NE), brA(BR_IF, miss, UNLIKELY);
        val(), f64c(std::bit_cast<uint64_t>(lo)), op(F64_LT), brA(BR_IF, miss, UNLIKELY);
        val(), f64c(std::bit_cast<uint64_t>(hi)), op(F64_GT), brA(BR_IF, miss, UNLIKELY);
        at(), val(), op(et == 'i' ? I32_TRUNC_F64_S : I32_TRUNC_F64_U), mem(et == 'b' ? I32_STORE8 : I32_STORE, sh, 0), get(R0 + 2), set(R0);
      } else
        at(), mem(et == 'b' ? I32_LOAD8_U : I32_LOAD, sh, 0), op(et == 'i' ? F64_CONVERT_I32_S : F64_CONVERT_I32_U), op(I64_REINTERPRET), set(R0);
      brA(BR, done), close();
    }
    close();
    get(R0), get(R0 + 1);
    if (store) get(R0 + 2);
    callH(store ? H_SETI : H_GETI), set(R0), close();
  }
  // a.push(b): inline into an untyped list with room, outside a transaction; else the method. Checked (flags 1): the
  // list and the transaction state are known. The bytes' way first with sub 1 (b is true or false).
  void listPush(Ins& i, int v) {
    bool chk = i.flags & 1;
    int c = R(i.b);
    bool isBool = isConst(c) && ((V)f.ins[c].k == TRUE_ || (V)f.ins[c].k == FALSE_);
    push(i.a, I64), set(R0 + 1), push(i.b, I64), set(R0);
    open(BLOCK), open(BLOCK);  // $done, $miss
    if (!chk) {
      isPtr(R0 + 1, false), brA(BR_IF, nest(), UNLIKELY);
      addr(R0 + 1), mem(I32_LOAD16_U, 1, 0), i32c((int)K::List), op(I32_NE), brA(BR_IF, nest(), UNLIKELY);
      vmb(), mem(I32_LOAD, 2, vo(&vm->txn)), brA(BR_IF, nest(), UNLIKELY);
    }
    int done = nest() - 1, miss = nest();
    auto values = [&](int fail, int h) {
      addr(R0 + 1), mem(I32_LOAD, 2, LIST_V + 4), set(T);
      get(T), addr(R0 + 1), mem(I32_LOAD, 2, LIST_V + 8), op(I32_GE_U), brA(BR_IF, fail, h);
      if (vecCount) addr(R0 + 1), mem(I32_LOAD, 2, LIST_V), get(T), i32c(3), op(I32_SHL), op(I32_ADD);
      else get(T);
      get(R0), mem(I64_STORE, 3, 0);
      addr(R0 + 1), get(T), i32c(vecCount ? 1 : 8), op(I32_ADD), mem(I32_STORE, 2, LIST_V + 4), get(R0 + 1), set(R0);
      brA(BR, done);
    };
    auto bytes = [&](int fail, int h) {
      addr(R0 + 1), mem(I32_LOAD, 2, LIST_B + 4), set(T);
      get(T), addr(R0 + 1), mem(I32_LOAD, 2, LIST_B + 8), op(I32_GE_U), brA(BR_IF, fail, h);
      if (!isBool) get(R0), i64c((int64_t)FALSE_), op(I64_SUB), i64c(2), op(I64_LT_U), op(I32_EQZ), brA(BR_IF, fail, h);
      if (vecCount) addr(R0 + 1), mem(I32_LOAD, 2, LIST_B), get(T), op(I32_ADD);
      else get(T);
      get(R0), op(I32_WRAP), i32c((int32_t)(u32)FALSE_), op(I32_SUB), mem(I32_STORE8, 0, 0);
      addr(R0 + 1), get(T), i32c(1), op(I32_ADD), mem(I32_STORE, 2, LIST_B + 4), get(R0 + 1), set(R0);
      brA(BR, done);
    };
    open(BLOCK);  // $second
    if (i.sub) bytes(nest(), UNLIKELY); else values(nest(), NOHINT);
    close();
    if (i.sub) values(miss, NOHINT); else bytes(miss, UNLIKELY);
    close();
    if (chk) rareStores(v);
    get(FP), get(R0 + 1), mem(I64_STORE, 3, 0), get(FP), get(R0), mem(I64_STORE, 3, 8);
    callWindow(1, S_push, false, i.ic, 0), set(R0), close();
  }
  // A push whose bytes' end is carried (Passes::pushEnds): args[0] the end (as LIST_B + 4 holds it: a count with
  // vecCount, else the address), v the new one. A full list, or one with no bytes (no room), takes the push above,
  // then reads the end again.
  void pushEnd(Ins& i, int v) {
    int e = R(i.args[0]), c = R(i.b);
    push(i.a, I32), set(T);
    open(BLOCK), open(BLOCK);  // $done, $full
    push(e, I32), get(T), mem(I32_LOAD, 2, LIST_B + 8), op(I32_GE_U), brA(BR_IF, nest(), UNLIKELY);
    if (vecCount) get(T), mem(I32_LOAD, 2, LIST_B), push(e, I32), op(I32_ADD);
    else push(e, I32);
    i32c(isConst(c) && (V)f.ins[c].k == TRUE_ ? 1 : 0), mem(I32_STORE8, 0, 0);
    get(T), push(e, I32), i32c(1), op(I32_ADD), mem(I32_STORE, 2, LIST_B + 4);
    push(e, I64), i64c(1), op(I64_ADD), def(v);
    brA(BR, nest() - 1), close();
    listPush(i, v);
    push(i.a, I32), mem(I32_LOAD, 2, LIST_B + 4), op(I64_EXTEND_U), def(v);
    close();
  }
  // ---- operators ----
  void fast(int o) {  // R0 op R1, two numbers, as a value
    auto operands = [&] { get(R0), op(F64_REINTERPRET), get(R0 + 1), op(F64_REINTERPRET); };
    if (o <= O_DIV) operands(), op(F64_ADD + o), op(I64_REINTERPRET);
    else i64c((int64_t)TRUE_), i64c((int64_t)FALSE_), operands(), op(CMP[o - O_EQ]), op(SELECT);
  }
  bool checks(int flags) {  // i32 "both are numbers" on the stack, if that needs checking
    bool l = !(flags & 1), r = !(flags & 2);
    if (l) isNumber(R0);
    if (r) isNumber(R0 + 1);
    if (l && r) op(I32_AND);
    return l || r;
  }
  void binop(Ins& i) {  // a generic operator, as tier 1's: inline when both are numbers, else rt_binop
    push(i.a, I64), set(R0), push(i.b, I64), set(R0 + 1);
    auto slow = [&] { get(R0), get(R0 + 1), i64c(i.sub), callH(H_BINOP); };
    if (i.sub >= O_BAND || i.sub == O_MOD) return slow();
    if (checks(i.flags)) open(IF, I64, LIKELY), fast(i.sub), op(ELSE), slow(), close();
    else fast(i.sub);
  }

  // ---- instructions ----
  u32 vmOff(int64_t o) {  // a word gen_ir.h names by its arm64 offset (wika.h EOFF): the wasm VM block's
    if (o == EOFF) return vo(&vm->allowed);
    if (o == EOFF + 8) return vo(&vm->hstack);
    if (o == EOFF + 16) return vo(&vm->who);
    if (o == EOFF + 24) return vo(&vm->inv);
    if (o == EOFF + 32) return vo(&vm->invObj);
    if (o == FOFF) return vo(&vm->fuel);
    no("a VM word");
  }
  void rareStores(int v) {  // a safepoint about to run code: what lives across it, for the collector
    if (auto it = rareLive.find(v); it != rareLive.end()) for (int x : it->second) if (!spillDef[x]) spill(x);
  }
  void pollIf(int v) { vmb(), mem(I32_LOAD, 2, vo(&vm->poll)), open(IF, VOID, UNLIKELY), rareStores(v), callH(H_POLL), close(); }
  void epochIs(int64_t e) { vmb(), mem(I32_LOAD, 2, vo(&vm->epoch)), mem(I32_LOAD, 2, 0), i32c((int32_t)(u32)e), op(I32_EQ); }
  void emit(int v) {
    Ins& i = f.ins[v];
    bool live = loc[v] >= 0;
    switch (i.op) {
      case ir::UNDEF: case ir::CONST: case ir::PARAM: case ir::PHI: return;
      case ir::FBIN:
        if (!live) return;
        if (i.ty == ir::F32) return push(i.a, F32), push(i.b, F32), op(F32_ADD + i.sub), def(v);  // (f32.add .. f32.div)
        push(i.a, F64), push(i.b, F64), op(F64_ADD + i.sub);
        return def(v);
      case ir::FNEG:
        if (!live) return;
        if (i.ty == ir::F32) return push(i.a, F32), op(F32_NEG), def(v);
        push(i.a, F64), op(F64_NEG);
        return def(v);
      case ir::FSQRT: if (!live) return; push(i.a, F64), op(F64_SQRT); return def(v);
      case ir::FFLOOR:
        if (!live) return;
        if (i.ty == ir::F32) return push(i.a, F32), op(F32_FLOOR), def(v);
        push(i.a, F64), op(F64_FLOOR);
        return def(v);
      case ir::FROUND:  // (a NaN canonical: wasm may give any)
        if (!live) return;
        if (i.ty == ir::F32) return push(i.a, F64), op(F32_DEMOTE_F64), def(v);  // (a single: its NaN made the one NaN when widened)
        if (!fT) fT = newLocal(F64);
        push(i.a, F64), op(F32_DEMOTE_F64), op(F64_PROMOTE_F32), op(LOCAL_TEE), u(fT), f64c(0x7ff8000000000000ull), get(fT), get(fT), op(F64_EQ), op(SELECT);
        return def(v);
      case ir::FWIDEN:  // a single as the number (a NaN canonical, as FROUND's)
        if (!live) return;
        if (!fT) fT = newLocal(F64);
        push(i.a, F32), op(F64_PROMOTE_F32), op(LOCAL_TEE), u(fT), f64c(0x7ff8000000000000ull), get(fT), get(fT), op(F64_EQ), op(SELECT);
        return def(v);
      case ir::F32BITS:
        if (!live) return;
        push(i.a, F64), op(F32_DEMOTE_F64), op(I32_REINTERPRET_F32), op(I64_EXTEND_U);
        return def(v);
      case ir::FROMF32BITS:
        if (!live) return;
        push(i.a, I32), op(F32_REINTERPRET_I32);
        if (i.ty != ir::F32) op(F64_PROMOTE_F32);
        return def(v);
      case ir::FMOD:  // a - b * floor(a / b), as rt_binop
        if (!live) return;
        push(i.a, F64), push(i.b, F64), push(i.a, F64), push(i.b, F64), op(F64_ADD + O_DIV), op(F64_FLOOR), op(F64_ADD + O_MUL), op(F64_ADD + O_SUB);
        return def(v);
      case ir::IBIN:
        if (!live) return;
        if (i.sub == O_U32) push(i.a, I64), i64c(0xffffffff), op(I64_AND);
        else if (i.sub == O_I32) push(i.a, I64), op(I64_EXTEND32_S);
        else push(i.a, I64), push(i.b, I64), op(i.sub == O_ADD ? I64_ADD : i.sub == O_SUB ? I64_SUB : i.sub == O_MUL ? I64_MUL : i.sub == O_BAND ? I64_AND
                                                 : i.sub == O_BOR ? I64_OR : i.sub == O_BXOR ? I64_XOR : i.sub == O_SHL ? I64_SHL : i.flags & 2 ? I64_SHR_U : I64_SHR_S);
        return def(v);
      case ir::NUMOF: if (!live) return; push(i.a, F64); return def(v);
      case ir::WIDEV: if (!live) return; push(i.a, I64), set(R0), addr(R0), mem(I64_LOAD, 3, 8); return def(v);
      case ir::BIN:
        if (i.flags == 3 && i.sub >= O_EQ && i.sub <= O_GE) {
          if (!live) return;
          i64c((int64_t)TRUE_), i64c((int64_t)FALSE_), push(i.a, F64), push(i.b, F64), op(CMP[i.sub - O_EQ]), op(SELECT);
          return def(v);
        }
        binop(i);
        return def(v);
      case ir::NEG:
        push(i.a, I64), tee(R0), isNumTop(), open(IF, I64, LIKELY);
        get(R0), op(F64_REINTERPRET), op(F64_NEG), op(I64_REINTERPRET);
        op(ELSE), i64c(0), get(R0), i64c(O_SUB), callH(H_BINOP), close();
        return def(v);
      case ir::NOT: if (!live) return; i64c((int64_t)FALSE_), i64c((int64_t)TRUE_), push(i.a, I64), truthyTop(), op(SELECT); return def(v);
      case ir::ADDI: if (!live) return; push(i.a, I64), i64c(i.k), op(I64_ADD); return def(v);
      case ir::IADD: if (!live) return; push(i.a, I64), push(i.b, I64), op(i.flags & 1 ? I64_SUB : I64_ADD); return def(v);
      case ir::INTOF: if (!live) return; push(i.a, F64), op(I64_TRUNC_F64_S); return def(v);  // (C_WHOLE checked it)
      case ir::FTOI32:
        if (!live) return;
        push(i.a, F64), op(0xfc), u(2), op(I64_EXTEND_S);  // i32.trunc_sat_f64_s
        return def(v);
      case ir::I32NUM:
        if (!live) return;
        push(i.a, I64), op(F64_CONVERT_I64_S);
        push(i.b, F64), f64c(0), push(i.b, F64), push(i.b, F64), op(F64_EQ), op(SELECT);
        op(F64_COPYSIGN);  // using +0 as the sign source for a NaN
        return def(v);
      case ir::FOFI: if (!live || reOnly[v]) return; push(i.a, I64), op(F64_CONVERT_I64_S); return def(v);
      case ir::GLOAD: if (!live) return; vmb(), mem(I64_LOAD, 3, vo(&vm->globals[i.k])); return def(v);
      case ir::GSTORE: vmb(), push(i.a, I64), mem(I64_STORE, 3, vo(&vm->globals[i.k])); return;
      case ir::CALL: {
        toWindow(i.args);
        get(FP), get(FP);
        for (int j = 0; j < (int)NA; j++) j < (int)i.args.size() ? push(i.args[j], I64) : i64c((int64_t)NIL);
        rel((void*)(uintptr_t)i.k, REL_CALL);
        return def(v);
      }
      case ir::CALLW: toWindow(i.args), callWindow((int)i.args.size() - 1, (int)i.k, i.flags & 1, i.ic, i.k2); return def(v);
      case ir::CONSTRUCT: toWindow(i.args), construct((int)i.args.size() - 1, i.ic); return def(v);
      case ir::COLLECT:
        if (reBox[v]) return;  // (REENTER makes it)
        toWindow(i.args);
        if (i.sub == H_CLOSURE) vconst((uint64_t)i.k2), i64c(i.k), get(FP);  // rt_closure(fn, n, w)
        else get(FP), i64c(i.k);
        callH(i.sub);
        return def(v);
      case ir::HELPER: {
        if (reBox[v]) return;  // (REENTER makes it)
        const char* s = HSIG[i.sub];
        for (int j = 0; s[j] != ':'; j++) j < (int)i.args.size() ? push(i.args[j], s[j] == 'i' ? I32 : I64) : (void)(s[j] == 'i' ? i32c(0) : i64c(0));
        callH(i.sub);
        char r = strchr(s, ':')[1];
        if (!r) i64c(0);
        else if (r == 'i') op(I64_EXTEND_U);
        return def(v);
      }
      case ir::POLL: return pollIf(v);
      case ir::VECLANE:  // number k of f32s a (its C_VEC dominates), as an f64
        if (!live) return;
        push(i.a, I32), mem(I32_LOAD, 2, BUF_P), mem(F32_LOAD, 2, u32(4 * i.k)), op(F64_PROMOTE_F32);
        return def(v);
      case ir::NEWINST:  // rt_newinst (unused: none made)
        if (!live) return;
        push(i.a, I64), callH(H_NEWINST);
        return def(v);
      case ir::VECSET:  // (a's checks, C_VEC and C_NOTXN, dominate)
        push(i.a, I32), mem(I32_LOAD, 2, BUF_P), push(i.b, F64), op(F32_DEMOTE_F64), mem(F32_STORE, 2, u32(4 * i.k));
        return;
      case ir::F32R: if (!live) return; push(i.a, F64), op(F32_DEMOTE_F64), op(F64_PROMOTE_F32); return def(v);
      case ir::VECMAKE:  // vec2f..vec4f of the numbers (n_vec2..: they're f32s already)
        if (!live) return;
        for (int a : i.args) push(a, I64);
        callH(H_BUFVEC2 + (int)i.k - 2);
        return def(v);
      case ir::FUEL: {
        u32 at = vo(&vm->fuel);
        vmb(), vmb(), mem(I64_LOAD, 3, at), i64c(1), op(I64_SUB), tee(R0), mem(I64_STORE, 3, at);
        get(R0), i64c(0), op(I64_LT_S), open(IF, VOID, UNLIKELY), rareStores(v), callH(H_FUEL), close();
        return;
      }
      case ir::FIELD: field(i), get(R0); return def(v);
      case ir::FPACK:
        if (!live) return;
        if (i.a >= 0) {
          if (i.sub == 3) push(i.a, I32);  // base is also the first operand of load32_lane
          push(i.a, I32), op(0xfd), u(i.sub == 4 ? 0 : 93), u(2), u(0);
          if (i.sub == 3) op(0xfd), u(86), u(2), u(8), b(2);
          return def(v);
        }
        op(0xfd), u(12);  // v128.const
        for (int j = 0; j < 16; ++j) b(0);
        for (size_t j = 0; j < i.args.size(); ++j) {
          push(i.args[j], F64), op(F32_DEMOTE_F64);
          op(0xfd), u(32), b((uint8_t)j);  // f32x4.replace_lane
        }
        return def(v);
      case ir::FPACKOP:
        if (!live) return;
        push(i.a, V128), push(i.b, V128), op(0xfd), u(228 + i.sub);
        return def(v);
      case ir::FLANE:
        if (!live) return;
        push(i.a, V128), op(0xfd), u(31), b(i.sub), op(F64_PROMOTE_F32);
        return def(v);
      case ir::VLOOP: return vectorLoop(i, v);
      case ir::INDEX: index(i), get(R0); return def(v);
      case ir::LISTPUSH:
        if (!i.args.empty()) return pushEnd(i, v);
        listPush(i, v), get(R0);
        return def(v);
      case ir::LISTEND:  // a list's bytes' end (as LIST_B + 4 holds it), or 0
        push(i.a, I64), set(R0);
        isPtr(R0, true), open(IF, I64);
        addr(R0), mem(I32_LOAD16_U, 1, 0), i32c((int)K::List), op(I32_EQ), open(IF, I64);
        addr(R0), mem(I32_LOAD, 2, LIST_B + 4), op(I64_EXTEND_U);
        op(ELSE), i64c(0), close();
        op(ELSE), i64c(0), close();
        return def(v);
      case ir::TYPECHK:
        if (i.flags & 1) push(i.a, I64), isNumTop(), op(I32_EQZ), open(IF, VOID, UNLIKELY);
        push(i.a, I64), i64c(i.k), i64c(i.k2), callH(H_TYPECHK), op(DROP);
        if (i.flags & 1) close();
        return;
      case ir::VMLOAD:
        if (!live) return;
        vmb(), i.flags & 2 ? (mem(I32_LOAD, 2, vmOff(i.k)), op(I64_EXTEND_U)) : mem(I64_LOAD, 3, vmOff(i.k));
        return def(v);
      case ir::VMSTORE:
        vmb();
        if (i.flags & 2) i.a > 0 ? push(i.a, I32) : i32c(0), mem(I32_STORE, 2, vmOff(i.k));
        else i.a > 0 ? push(i.a, I64) : i64c(0), mem(I64_STORE, 3, vmOff(i.k));
        return;
      case ir::EFFIN: {  // any declared effect the caller may not do raises; then only they, a level deeper
        vmb(), mem(I64_LOAD, 3, vo(&vm->allowed)), set(R0);
        i64c(i.k), get(R0), i64c(-1), op(I64_XOR), op(I64_AND), i64c(0), op(I64_NE);
        open(IF, VOID, UNLIKELY), i64c(i.k2), callH(H_EFFECT), close();
        vmb(), get(R0), i64c(EFF_LEVEL), op(I64_SHR_U), i64c(1), op(I64_ADD), i64c(EFF_LEVEL), op(I64_SHL), i64c(i.k), op(I64_OR);
        mem(I64_STORE, 3, vo(&vm->allowed)), vmb(), i32c((int32_t)i.k2), mem(I32_STORE, 2, vo(&vm->who));
        get(R0);
        return def(v);
      }
      case ir::CAPLOAD: if (!live) return; push(i.a, I32), mem(I64_LOAD, 3, u32(CLO_ENV + 8 * i.k)); return def(v);
      case ir::CAPSTORE:  // inside a transaction, rt_capset saves the closure first
        vmb(), mem(I32_LOAD, 2, vo(&vm->txn)), open(IF, VOID, UNLIKELY);
        push(i.b, I64), push(i.a, I32), i64c(i.k), callH(H_CAPSET), op(DROP);
        op(ELSE), push(i.a, I32), push(i.b, I64), mem(I64_STORE, 3, u32(CLO_ENV + 8 * i.k)), close();
        return;
      case ir::INVENTER:  // rt_inventer(self, the record)
        push(i.a, I64), get(FP), i32c((int32_t)slotOff(invBase + 2 * invAt.at(i.k))), op(I32_ADD), callH(H_INVENTER);
        return def(v);
      case ir::INVLEAVE: vmb(), get(FP), mem(I64_LOAD, 3, slotOff(invBase + 2 * invAt.at(i.k))), mem(I64_STORE, 3, vo(&vm->inv)); return;
      case ir::SLOTS:  // (flags 1: inline, just after the instance)
        if (!live) return;
        if (i.flags & 1) push(i.a, I32), i32c(sizeof(Inst)), op(I32_ADD);
        else push(i.a, I32), mem(I32_LOAD, 2, INST_SLOTS);
        return def(v);
      case ir::VECBASE:
        if (!live) return;
        push(i.a, I32), i32c(VEC_C), op(I32_ADD);
        return def(v);
      case ir::GETSLOT:  // (a number's an f64: types())
        if (!live) return;
        push(i.a, I32), mem(wty(v) == F64 ? F64_LOAD : I64_LOAD, 3, u32(8 * i.k));
        return def(v);
      case ir::SETSLOT:
        if (int b = R(i.b); !isConst(b) && wty(b) == F64) return push(i.a, I32), push(b, F64), mem(F64_STORE, 3, u32(8 * i.k));
        push(i.a, I32), push(i.b, I64), mem(I64_STORE, 3, u32(8 * i.k));
        return;
      case ir::LISTBASE: if (!live) return; push(i.a, I32), mem(I32_LOAD, 2, i.sub ? LIST_B : LIST_V); return def(v);
      case ir::LISTLEN: {  // (sub 0: the values' length plus the bytes', one of them 0; sub | 4: a raw integer)
        if (!live) return;
        int which = i.sub & 3;
        push(i.a, I32), set(T);
        auto len = [&](int at, int sh) {
          get(T), mem(I32_LOAD, 2, u32(at + 4));
          if (!vecCount) { get(T), mem(I32_LOAD, 2, u32(at)), op(I32_SUB); if (sh) i32c(sh), op(I32_SHR_U); }
        };
        if (which != 2) len(LIST_V, 3);
        if (which != 1) len(LIST_B, 0);
        if (which == 0) op(I32_ADD);
        op(i.sub & 4 ? I64_EXTEND_U : F64_CONVERT_I32_U);
        return def(v);
      }
      case ir::BUFBASE: if (!live) return; push(i.a, I32), mem(I32_LOAD, 2, BUF_P); return def(v);
      case ir::BUFLEN: if (!live) return; push(i.a, I32), mem(I32_LOAD, 2, BUF_N), op(i.sub & 4 ? I64_EXTEND_U : F64_CONVERT_I32_U); return def(v);
      case ir::ELEM: case ir::SETELEM: {
        if (i.op == ir::ELEM && !live) return;
        auto at = [&] {  // the index (flags 1: a raw integer already)
          if (i.flags & 1) push(i.b, I64), op(I32_WRAP);
          else push(i.b, F64), op(I32_TRUNC_F64_U);
        };
        if (i.sub > 1) {  // a buffer element (Buf::et)
          int sh = i.sub == 'd' ? 3 : i.sub == 'b' ? 0 : 2;
          push(i.a, I32), at();
          if (sh) i32c(sh), op(I32_SHL);
          op(I32_ADD);
          if (i.op == ir::SETELEM) {
            if (i.sub == 'i' || i.sub == 'u' || i.sub == 'b')
              return push(i.args[0], I64), op(I32_WRAP), mem(i.sub == 'b' ? I32_STORE8 : I32_STORE, sh, 0);
            push(i.args[0], F64);
            if (i.sub == 'f') op(F32_DEMOTE_F64);
            return mem(i.sub == 'd' ? F64_STORE : F32_STORE, sh, 0);
          }
          if (i.flags & ir::ELEM_RAW_WORD) {
            mem(i.sub == 'b' ? I32_LOAD8_U : I32_LOAD, sh, 0);
            op(i.sub == 'i' ? I64_EXTEND_S : I64_EXTEND_U);
            return def(v);
          }
          if (i.sub == 'f' && i.ty == ir::F32) {
            if (!fSingle) fSingle = newLocal(F32);
            mem(F32_LOAD, 2, 0), op(LOCAL_TEE), u(fSingle), f32c(0x7fc00000u);
            get(fSingle), get(fSingle), op(F32_EQ), op(SELECT);
            return def(v);
          }
          switch (i.sub) {
            case 'd': case 'f': {
              if (!fT) fT = newLocal(F64);
              if (i.sub == 'd') mem(F64_LOAD, 3, 0);
              else mem(F32_LOAD, 2, 0), op(F64_PROMOTE_F32);
              op(LOCAL_TEE), u(fT), f64c(0x7ff8000000000000ull), get(fT), get(fT), op(F64_EQ), op(SELECT);
              break;
            }
            case 'i': mem(I32_LOAD, 2, 0), op(F64_CONVERT_I32_S); break;
            case 'u': mem(I32_LOAD, 2, 0), op(F64_CONVERT_I32_U); break;
            default: mem(I32_LOAD8_U, 0, 0), op(F64_CONVERT_I32_U); break;
          }
          return def(v);
        }
        if (i.sub) {  // a byte: 0 false, 1 true
          push(i.a, I32), at(), op(I32_ADD);
          if (i.op == ir::SETELEM) {
            int c = R(i.args[0]);
            if (isConst(c)) i32c((V)f.ins[c].k == TRUE_);
            else push(c, I64), op(I32_WRAP), i32c((int32_t)(u32)FALSE_), op(I32_SUB);
            return mem(I32_STORE8, 0, 0);
          }
          mem(I32_LOAD8_U, 0, 0), op(I64_EXTEND_U);
          if (!(i.flags & 2)) i64c((int64_t)FALSE_), op(I64_ADD);  // (flags 2: the byte itself)
          return def(v);
        }
        push(i.a, I32), at(), i32c(3), op(I32_SHL), op(I32_ADD);
        if (i.op == ir::SETELEM) return push(i.args[0], I64), mem(I64_STORE, 3, 0);
        mem(I64_LOAD, 3, 0);
        return def(v);
      }
      case ir::REENTER: {  // every 64K times round: tier 1's frame as OSR's entry reads it (OSRLOAD), then that code
        // OSR's code itself writes tier 1's frame again (its sp: the stack stays put); other code its window (FP).
        u32 c = reL.at(v), base = f.osrBlock >= 0 ? SP : FP;
        get(c), i32c(1), op(I32_ADD), op(LOCAL_TEE), u(c), i32c(0xffff), op(I32_AND), op(I32_EQZ), open(IF, VOID, UNLIKELY);
        // (the code first: it compiled only if this loop's frame is tier 1's, which then has room for what goes there)
        rareStores(v);
        for (int a : i.args)  // (each stored for the collector as made: the next may run it, or H_OSR)
          if (a > 0 && reBox[R(a)]) {
            int x = R(a);
            const Ins& box = f.ins[x];
            if (box.op == ir::COLLECT) toWindow(box.args), get(FP), i64c(box.k);
            else for (int y : box.args) push(y, I64);
            callH(box.sub), set((u32)loc[x]);
            if (slot[x] >= 0) spill(x);
          }
        i32c((int32_t)(uintptr_t)i.k), i32c((int32_t)i.k2), callH(H_OSR), op(LOCAL_TEE), u(T), open(IF, VOID, UNLIKELY);
        for (int s = 0; s < (int)i.args.size(); s++) {
          int a = R(i.args[s]);
          s < f.npar ? get(W) : get(base);
          if (a > 0 && reOnly[a]) push(f.ins[a].a, I64), op(F64_CONVERT_I64_S), op(I64_REINTERPRET);
          else push(a, I64);
          mem(I64_STORE, 3, u32(8 * (s < f.npar ? s : s - f.npar)));
        }
        get(W), get(base), i64c(i.k2);  // (the first argument: which loop, for its entry block's dispatch)
        for (u32 a = 1; a < NA; a++) i64c(0);
        get(T), op(RETURN_CALL_INDIRECT), u(0), u(0), close(), close();
        return;
      }
      case ir::OSRLOAD: {  // a home in tier 1's frame (its FP: this code's SP) or the argument window (gen_wasm.h base)
        if (!live) return;
        if (i.k < 0) return get(A0), def(v);  // which loop (the caller's first argument: gen_wasm.h loopCount, REENTER)
        int sl = (int)i.k - 1000;
        sl < f.npar ? (get(W), mem(I64_LOAD, 3, 8 * sl)) : (get(SP), mem(I64_LOAD, 3, 8 * (sl - f.npar)));
        if (wty(v) == F64) op(F64_REINTERPRET);
        return def(v);
      }
      case ir::TRYBEGIN: {  // the record (tier 1's tryBegin, and the try open around it); a throw lands at k2
        u32 r = recOff(i.k);
        get(FP), vmb(), mem(I32_LOAD, 2, vo(&vm->txn)), op(I64_EXTEND_U), mem(I64_STORE, 3, r);
        get(FP), vmb(), mem(I64_LOAD, 3, vo(&vm->allowed)), mem(I64_STORE, 3, r + 8);
        get(FP), vmb(), mem(I64_LOAD, 3, vo(&vm->hstack)), mem(I64_STORE, 3, r + 16);
        get(FP), vmb(), mem(I64_LOAD, 3, vo(&vm->who)), mem(I64_STORE, 3, r + 24);  // (and vm->budgets)
        get(FP), vmb(), mem(I64_LOAD, 3, vo(&vm->inv)), mem(I64_STORE, 3, r + 32);
        get(FP), get(actL), mem(I32_STORE, 2, r + 40), get(FP), i32c(dIdx.at(i.k2)), mem(I32_STORE, 2, r + 44);
        i32c((int32_t)i.k + 1), set(actL);
        return;
      }
      case ir::TRYEND: get(FP), mem(I32_LOAD, 2, recOff(i.k) + 40), set(actL); return;
      case ir::TSTORE: get(FP), push(i.a, I64), mem(I64_STORE, 3, copyOff(i.k)); return;
      case ir::TLOAD: if (!live) return; get(FP), mem(I64_LOAD, 3, copyOff(i.k)); return def(v);
      case ir::CAUGHT: if (!live) return; get(excL); return def(v);
      default: no("an instruction");
    }
  }
  // The condition of a branch, as an i32 (true: succ[0])
  void cond(int v) {
    Ins& i = f.ins[v];
    switch (i.sub) {
      case ir::C_ICMP: {
        static constexpr uint8_t ICMP[] = {I64_EQ, I64_NE, I64_LT_S, I64_LE_S, I64_GT_S, I64_GE_S},
                                 UCMP[] = {I64_EQ, I64_NE, I64_LT_U, 0x58, 0x56, 0x5a};  // (le_u gt_u ge_u)
        return push(i.a, I64), push(i.b, I64), op((i.flags & 2 ? UCMP : ICMP)[i.k - O_EQ]);
      }
      case ir::C_CMP:
        if (i.flags == 3) return push(i.a, F64), push(i.b, F64), op(CMP[i.k - O_EQ]);
        push(i.a, I64), set(R0), push(i.b, I64), set(R0 + 1);
        if (checks(i.flags)) {
          open(IF, I32, LIKELY), get(R0), op(F64_REINTERPRET), get(R0 + 1), op(F64_REINTERPRET), op(CMP[i.k - O_EQ]);
          op(ELSE), get(R0), get(R0 + 1), i64c(i.k), callH(H_BINOP), truthyTop(), close();
        } else get(R0), op(F64_REINTERPRET), get(R0 + 1), op(F64_REINTERPRET), op(CMP[i.k - O_EQ]);
        return;
      case ir::C_TRUTHY: return push(i.a, I64), truthyTop();
      case ir::C_NONNIL: return push(i.a, I64), i64c((int64_t)NIL), op(I64_NE);
      case ir::C_ISNUM: case ir::C_NEBITS: {
        // an f64 (a slot read: types()) ordered with itself is a number; a NaN's bits tell
        int a = R(i.a);
        bool f = !isConst(a) && wty(a) == F64 && (i.sub == ir::C_ISNUM || !isNum((V)i.k));
        if (f) push(a, F64), push(a, F64), op(F64_EQ), open(IF, I32, LIKELY), i32c(1), op(ELSE);
        push(a, I64);
        if (i.sub == ir::C_ISNUM) isNumTop();
        else vconst((uint64_t)i.k), op(I64_NE);
        if (f) close();
        return;
      }
      case ir::C_NONZERO: return push(i.a, I64), i64c(0), op(i.flags & 1 ? I64_EQ : I64_NE);
      case ir::C_ORDERED:  // their sum equal to itself: a NaN goes through (as does inf - inf: then the checks find none)
        for (size_t j = 0; j < i.args.size(); j++) {
          push(i.args[j], F64);
          if (j) op(F64_ADD);
        }
        if (!sumL) sumL = newLocal(F64);
        return set(sumL), get(sumL), get(sumL), op(F64_EQ);
      case ir::C_WHOLE:  // no fraction (nor a NaN), and |a| < 2^53 (flags 1: -2^63 <= a < 2^63)
        if (i.flags & 1)
          return push(i.a, F64), op(F64_TRUNC), push(i.a, F64), op(F64_EQ), push(i.a, F64), f64c(0xc3e0000000000000), op(F64_GE), op(I32_AND),
                 push(i.a, F64), f64c(0x43e0000000000000), op(F64_LT), op(I32_AND);
        return push(i.a, F64), op(F64_TRUNC), push(i.a, F64), op(F64_EQ), push(i.a, F64), op(F64_ABS), f64c(0x4340000000000000), op(F64_LT), op(I32_AND);
      case ir::C_BOOL: return push(i.a, I64), i64c((int64_t)FALSE_), op(I64_SUB), i64c(2), op(I64_LT_U);
      case ir::C_HDR: {
        push(i.a, I64), set(R0), isPtr(R0, true), open(IF, I32);
        int h = R(i.b);
        addr(R0), mem(I64_LOAD, 3, 0), i64c(h > 0 ? f.ins[h].k : 0), op(I64_EQ);
        op(ELSE), i32c(0), close();
        return;
      }
      case ir::C_NOTXN: return vmb(), mem(I32_LOAD, 2, vo(&vm->txn)), op(I32_EQZ);
      case ir::C_VEC:  // an object, a buffer, of f32s (et 'f'), not gone (the byte after et), of k (flags 1: k or more)
        push(i.a, I64), set(R0), isPtr(R0, true), open(IF, I32);
        addr(R0), mem(I32_LOAD8_U, 0, 0), i32c((int32_t)K::Buf), op(I32_EQ), open(IF, I32);
        addr(R0), mem(I32_LOAD16_U, 1, BUF_ET), i32c('f'), op(I32_EQ), open(IF, I32);
        addr(R0), mem(I32_LOAD, 2, BUF_N), i32c((int32_t)i.k), op(i.flags & 1 ? I32_GE_U : I32_EQ);
        if (i.flags & 2) addr(R0), mem(I32_LOAD8_U, 0, 1), i32c(FROZEN), op(I32_AND), op(I32_EQZ), op(I32_AND);
        op(ELSE), i32c(0), close();
        op(ELSE), i32c(0), close();
        op(ELSE), i32c(0), close();
        return;
      case ir::C_CLASS_ID:  // an object, a class, of id k
        push(i.a, I64), set(R0), isPtr(R0, true), open(IF, I32);
        addr(R0), mem(I32_LOAD8_U, 0, 0), i32c((int32_t)K::Class), op(I32_EQ), open(IF, I32);
        addr(R0), mem(I32_LOAD, 2, offsetof(Class, id)), i32c((int32_t)i.k), op(I32_EQ);
        op(ELSE), i32c(0), close();
        op(ELSE), i32c(0), close();
        return;
      case ir::C_KIND:
        push(i.a, I64), set(R0), isPtr(R0, true), open(IF, I32);
        addr(R0), mem(i.flags & 1 ? I32_LOAD16_U : I32_LOAD8_U, i.flags & 1 ? 1 : 0, 0), i32c((int32_t)i.k), op(I32_EQ);
        op(ELSE), i32c(0), close();
        return;
      case ir::C_CLASS:  // (a reload keeps the Class)
        push(i.a, I64), set(R0), isPtr(R0, true), open(IF, I32);
        addr(R0), mem(I32_LOAD8_U, 0, 0), i32c((int32_t)K::Inst), op(I32_EQ), open(IF, I32);
        addr(R0), mem(I32_LOAD, 2, INST_CLS), i32c((int32_t)i.k), op(I32_EQ);
        op(ELSE), i32c(0), close();
        op(ELSE), i32c(0), close();
        return;
      case ir::C_ETYPE:  // (kind and flags in one halfword, then the etype)
        push(i.a, I64), set(R0), isPtr(R0, true), open(IF, I32);
        addr(R0), mem(I32_LOAD16_U, 1, 0), i32c((int32_t)i.k2 | 1 << 8), op(I32_EQ), open(IF, I32);
        addr(R0), mem(I64_LOAD, 3, u32(i.k2 == (int64_t)K::List ? LIST_ETYPE : MAP_ETYPE)), i64c(i.k), op(I64_EQ);
        op(ELSE), i32c(0), close();
        op(ELSE), i32c(0), close();
        return;
      case ir::C_BUFET:  // an object, a buffer, of that type
        push(i.a, I64), set(R0), isPtr(R0, true), open(IF, I32);
        addr(R0), mem(I32_LOAD8_U, 0, 0), i32c((int32_t)K::Buf), op(I32_EQ), open(IF, I32);
        addr(R0), mem(I32_LOAD8_U, 0, BUF_ET), i32c((int32_t)i.k), op(I32_EQ);
        op(ELSE), i32c(0), close();
        op(ELSE), i32c(0), close();
        return;
      case ir::C_INBOUNDS:
        if (i.flags & 1) return push(i.a, I64), push(i.b, I64), op(I64_LT_U);  // (raw integers: unsigned, no negatives)
        return push(i.a, F64), f64c(0), op(F64_GE), push(i.a, F64), push(i.b, F64), op(F64_LT), op(I32_AND);
      case ir::C_EPOCH: return epochIs(i.k);
      case ir::C_POLL:  // the safepoint, then (if it ran) whether it ran code
        vmb(), mem(I32_LOAD, 2, vo(&vm->poll)), open(IF, I32, UNLIKELY), rareStores(v), callH(H_POLL), epochIs(i.k);
        op(ELSE), i32c(1), close();
        return;
      default: no("a condition");
    }
  }
  // A branch whose condition holds without a test: C_ENTRY, and C_EPOCH and C_POLL with no false edge
  bool always(int v) {
    Ins& i = f.ins[v];
    int fl = f.blocks[i.block].succ[1];
    if (i.sub == ir::C_ENTRY || ((i.sub == ir::C_EPOCH || i.sub == ir::C_POLL) && fl < 0)) {
      if (i.sub == ir::C_POLL) pollIf(v);
      return true;
    }
    return false;
  }
  void phiMoves(int b, int s) {  // all at once, through the operand stack
    auto ps = phis(s);
    if (ps.empty()) return;
    int idx = int(std::find(f.blocks[s].preds.begin(), f.blocks[s].preds.end(), b) - f.blocks[s].preds.begin());
    std::vector<std::pair<int, int>> ms;
    for (int ph : ps)
      if (loc[ph] >= 0 && idx < (int)f.ins[ph].args.size())
        if (int a = R(f.ins[ph].args[idx]); a != ph) ms.push_back({ph, a});
    for (auto [ph, a] : ms) push(a, wty(ph));
    for (size_t j = ms.size(); j-- > 0;) set((u32)loc[ms[j].first]);
  }
  void blockStart(int b, bool d) {  // phis that the collector must see; S's values D needs, on the way in from S
    for (int ph : phis(b)) if (spillDef[ph]) spill(ph);
    if (auto it = dEntry.find(b); d && it != dEntry.end()) for (int x : it->second) spill(x);
  }
  void body(int b, bool d) {  // b's instructions (as in S, or in D); then its terminator
    blockStart(b, d);
    for (int v : f.blocks[b].code) {
      if (f.fwd[v] >= 0) continue;
      line = f.ins[v].line;
      if (ir::isTerm(f.ins[v].op)) return d ? termD(b, v) : termS(b, v);
      emit(v);
    }
    no("a block with no end");
  }
  void noMoves(int t) { if (!phis(t).empty()) no("phis on a branch's edge"); }
  int coldHint(int t) { return f.blocks[t].cold || !inS[t] ? UNLIKELY : NOHINT; }

  // ---- S: structured ----
  bool isBr(int x, int t) { return !inS[t] || sAt[t] <= sAt[x] || merge[t]; }
  void go(int x, int t) {  // control from x to t (its moves made)
    if (!inS[t]) return i32c(dIdx[t]), set(lblL), op(BR), u(depthOf(TOD, -1));
    if (sAt[t] <= sAt[x]) return op(BR), u(depthOf(LOOPHEAD, t));
    if (merge[t]) return op(BR), u(depthOf(FOLLOW, t));
    doTree(t);
  }
  u32 brDepth(int x, int t) { return sAt[t] <= sAt[x] ? depthOf(LOOPHEAD, t) : depthOf(FOLLOW, t); }
  void termS(int x, int v) {
    Ins& i = f.ins[v];
    if (i.op == ir::RET) return push(i.a, I64), op(RETURN_);
    int t = f.blocks[x].succ[0], fl = f.blocks[x].succ[1];
    if (i.op == ir::JMP) return phiMoves(x, t), go(x, t);
    if (always(v)) return noMoves(t), go(x, t);
    noMoves(t), noMoves(fl);
    if (i.sub == ir::C_POLL && t != fl && (!inS[fl] || f.blocks[fl].cold)) {  // (one load and branch, the usual way)
      vmb(), mem(I32_LOAD, 2, vo(&vm->poll)), open(IF, VOID, UNLIKELY), rareStores(v), callH(H_POLL), epochIs(i.k);
      op(I32_EQZ), open(IF, VOID, UNLIKELY), go(x, fl), close(), close();
      return go(x, t);
    }
    cond(v);
    if (t == fl) return op(DROP), go(x, t);
    if (isBr(x, t) && inS[t]) return hint(coldHint(t)), op(BR_IF), u(brDepth(x, t)), go(x, fl);
    if (isBr(x, fl) && inS[fl]) return op(I32_EQZ), hint(coldHint(fl)), op(BR_IF), u(brDepth(x, fl)), go(x, t);
    if (!inS[fl] || f.blocks[fl].cold) return op(I32_EQZ), open(IF, VOID, UNLIKELY), go(x, fl), close(), go(x, t);
    if (!inS[t] || f.blocks[t].cold) return open(IF, VOID, UNLIKELY), go(x, t), close(), go(x, fl);
    open(IF), go(x, t), op(ELSE), go(x, fl), close();
  }
  void doTree(int x) {
    std::vector<int> ys;  // x's children in the dominator tree that edges merge into, the last in RPO first
    for (int y : kids[x]) if (merge[y]) ys.push_back(y);
    std::sort(ys.begin(), ys.end(), [&](int a, int c) { return sAt[a] > sAt[c]; });
    if (loopHead[x]) open(LOOP, VOID, NOHINT, {LOOPHEAD, x}), within(x, ys, 0), close();
    else within(x, ys, 0);
  }
  void within(int x, const std::vector<int>& ys, size_t j) {
    if (j == ys.size()) return body(x, false);
    open(BLOCK, VOID, NOHINT, {FOLLOW, ys[j]}), within(x, ys, j + 1), close();
    doTree(ys[j]);
  }

  // ---- D: the dispatcher ----
  void jumpD(int x, int t) {  // from D block x (its moves made) to t: the next case falls in
    if (dIdx[t] == dIdx[x] + 1) return;
    i32c(dIdx[t]), set(lblL), op(BR), u(depthOf(DISP, -1));
  }
  void termD(int x, int v) {
    Ins& i = f.ins[v];
    if (i.op == ir::RET) return push(i.a, I64), op(RETURN_);
    int t = f.blocks[x].succ[0], fl = f.blocks[x].succ[1];
    if (i.op == ir::JMP) return phiMoves(x, t), jumpD(x, t);
    if (always(v)) return noMoves(t), jumpD(x, t);
    noMoves(t), noMoves(fl);
    cond(v);
    if (t == fl) return op(DROP), jumpD(x, t);
    if (dIdx[t] == dIdx[x] + 1) return op(I32_EQZ), open(IF), jumpD(x, fl), close();
    open(IF), i32c(dIdx[t]), set(lblL), op(BR), u(depthOf(DISP, -1)), close(), jumpD(x, fl);
  }

  // A throw out of the body: with no try open here, on to the caller (the host's lastThrown keeps its trace); else
  // the state back as the try's record has it (tier 1's tryCatch), and its landing, through D.
  void catchAll() {
    set(excL);
    get(actL), op(I32_EQZ), open(IF, VOID, UNLIKELY), get(excL), op(THROW), u(0), close();
    get(FP), get(actL), i32c(1), op(I32_SUB), i32c(48), op(I32_MUL), op(I32_ADD), set(T);  // T = its record - tryBase
    u32 r = slotOff(tryBase);
    vmb(), mem(I32_LOAD, 2, vo(&vm->budgets)), get(T), mem(I32_LOAD, 2, r + 28), op(I32_NE), open(IF, VOID, UNLIKELY);
    get(T), mem(I32_LOAD, 2, r + 28), callH(H_BUDGET), close();  // (budget() calls in it give back their steps)
    vmb(), get(T), mem(I64_LOAD, 3, r + 8), mem(I64_STORE, 3, vo(&vm->allowed));
    vmb(), get(T), mem(I64_LOAD, 3, r + 16), mem(I64_STORE, 3, vo(&vm->hstack));
    vmb(), get(T), mem(I64_LOAD, 3, r + 24), mem(I64_STORE, 3, vo(&vm->who));
    vmb(), get(T), mem(I64_LOAD, 3, r + 32), mem(I64_STORE, 3, vo(&vm->inv));
    vmb(), mem(I32_LOAD, 2, vo(&vm->txn)), get(T), mem(I64_LOAD, 3, r), op(I32_WRAP), op(I32_GT_U), open(IF, VOID, UNLIKELY);
    get(excL), get(T), mem(I64_LOAD, 3, r), callH(H_TXUNWIND), set(excL), close();
    get(T), mem(I32_LOAD, 2, r + 44), set(lblL), get(T), mem(I32_LOAD, 2, r + 40), set(actL), i32c(1), set(resumeL);
    op(BR), u(0);  // (the loop: into the body again)
  }

  // ---- the function ----
  void bufferLoop(const ir::VLoop& loop, const Ins& i, u32 current, u32 limit, const std::vector<char>& canonical) {
    using VN = ir::VNode;
    using namespace bufferloop;
    const auto slots = loop.registerSlots();
    auto reg = [&](int j) { return j < 0 ? uint8_t(0) : (uint8_t)slots[j]; };
    auto floating = [&](bufferloop::Op op) {
      return loop.single ? (bufferloop::Op)(op - LOAD_F64 + LOAD_F32) : op;
    };
    for (int p = 0; p < loop.nbase; ++p) {
      get(FP), push(i.args[2 + p], I32);
      mem(I32_STORE, 2, bufferPlanOffset + offsetof(Plan, bases) + u32(p * 4));
    }
    u32 count = 0;
    for (size_t j = 0; j < loop.nodes.size(); ++j) {
      const VN& n = loop.nodes[j];
      Node op{SPLAT, n.op == VN::STORE ? uint8_t(0) : reg((int)j), reg(n.a), reg(n.b), 0};
      switch (n.op) {
        case VN::LOAD:
          if (n.sub == 'f' || n.sub == 'd') op = {floating(LOAD_F64), op.dst, (uint8_t)n.k, 0, u32(canonical[j])};
          else if (loop.interleavedLoad4(j)) {
            op = {LOAD4, op.dst, (uint8_t)n.k, reg(j + 1), u32(reg(j + 2) | (reg(j + 3) << 8))};
            j += 3;
          } else op = {LOAD, op.dst, (uint8_t)n.k, n.strideShift, n.offset};
          break;
        case VN::STORE:
          op = {n.sub == 'f' || n.sub == 'd' ? floating(STORE_F64) : STORE, 0, (uint8_t)n.k, reg(n.a), n.c < 0 ? 0 : u32(1 + reg(n.c))};
          break;
        case VN::WCONST: op.imm = (u32)n.k; break;
        case VN::WINV: break;
        case VN::CONST: case VN::INV:
          if (n.op == VN::CONST && n.k == -1) { op.imm = UINT32_MAX; break; }
          op.op = floating(SPLAT_F64);
          get(FP);
          if (n.op == VN::CONST) i64c(n.k);
          else push(i.args[2 + loop.nbase + n.k], F64), this->op(I64_REINTERPRET);
          mem(I64_STORE, 3, bufferPlanOffset + offsetof(Plan, constants) + u32(op.dst * 8));
          break;
        case VN::BIN: op.op = floating((bufferloop::Op)(ADD_F64 + n.sub)); break;
        case VN::CMP: {
          static constexpr bufferloop::Op compares[] = {EQ_F64, NE_F64, LT_F64, LE_F64, GT_F64, GE_F64};
          op.op = floating(compares[n.sub - O_EQ]);
          break;
        }
        case VN::NEG: op.op = floating(NEG_F64); break;
        case VN::SQRT: op.op = floating(SQRT_F64); break;
        case VN::FLOOR: op.op = floating(FLOOR_F64); break;
        case VN::F32BITS: op.op = F32_BITS; break;
        case VN::WCMP: op.op = n.sub == O_EQ ? EQ : NE; break;
        case VN::AND: op.op = AND; break;
        case VN::ANDN: op.op = AND_NOT; break;
        case VN::OR: op.op = OR; break;
        case VN::SEL: case VN::WSEL: op.op = bufferloop::SELECT, op.imm = reg(n.c); break;
        case VN::WBIN:
          if (n.sub == O_SHL || n.sub == O_SHR) {
            op.op = n.sub == O_SHL ? SHL : n.k & 32 ? SHR_S : SHR_U;
            op.imm = n.k & 31;
          } else {
            static constexpr bufferloop::Op arithmetic[] = {ADD, SUB, MUL};
            static constexpr bufferloop::Op bitwise[] = {AND, OR, XOR};
            op.op = n.sub <= O_MUL ? arithmetic[n.sub] : bitwise[n.sub - O_BAND];
          }
          break;
        default: no("an unsupported buffer loop operand");
      }
      u32 descriptor = bufferPlanOffset + sizeof(Plan) + count * sizeof(Node);
      get(FP), i64c(std::bit_cast<int64_t>(op));
      mem(I64_STORE, 3, descriptor);
      if (n.op == VN::WINV) {
        get(FP), push(i.args[2 + loop.nbase + n.k], I32);
        mem(I32_STORE, 2, descriptor + offsetof(Node, imm));
      }
      ++count;
    }
    get(FP), i64c((int64_t)((uint64_t)(loop.words || loop.single ? 4 : 2) << 32 | count));
    mem(I64_STORE, 3, bufferPlanOffset + offsetof(Plan, count));
    get(FP), i32c((int32_t)bufferPlanOffset), op(I32_ADD), op(I64_EXTEND_U);
    get(current), get(limit), callH(H_BUFFERLOOP), set(current);
  }
  void vectorLoop(const Ins& i, int v) {
    const ir::VLoop& loop = f.vloops[i.k];
    using VN = ir::VNode;
    enum { LOAD = 0, STORE = 11, CONST = 12, AND = 78, AND_NOT = 79, OR = 80, SELECT_LANES = 82,
           STORE64_LANE = 91, LOAD64_ZERO = 93, DEMOTE = 94, PROMOTE = 95 };
    int lanes = loop.single || loop.words ? 4 : 2;
    int splat = loop.single ? 19 : 20, eq = loop.single ? 65 : 71;
    int add = loop.single ? 228 : 240, neg = loop.single ? 225 : 237, sqrt = loop.single ? 227 : 239;
    auto simd = [&](int code) { op(0xfd), u(code); };
    auto io = [&](int code, int align, int offset = 0) { simd(code), u(align), u(offset); };
    u32 current = newLocal(I64), limit = newLocal(I64);
    push(i.args[0], I64), set(current);
    push(i.args[1], I64), set(limit);
    std::vector<int> scale = loop.scales();
    std::vector<int> stepScale = loop.stepScales();
    std::vector<char> canonical = loop.canonicalLoads();
    std::vector<bool> writes(loop.nbase);
    for (const VN& node : loop.nodes) if (node.op == VN::STORE) writes[node.k] = true;
    auto base = [&](int k) { push(i.args[2 + k], I32); };
    auto extent = [&](int k) {
      base(k), op(I64_EXTEND_U), get(limit), i64c(stepScale[k]), op(I64_SHL), op(I64_ADD);
    };
    auto address = [&](int k) {
      base(k), get(current), op(I32_WRAP), i32c(stepScale[k]), op(I32_SHL), op(I32_ADD);
    };
    open(BLOCK);
    int done = nest();
    get(limit), get(current), op(I64_SUB), i64c(2 * lanes), op(I64_LT_S), brA(BR_IF, done);
    for (int64_t epoch : loop.epochs) epochIs(epoch), op(I32_EQZ), brA(BR_IF, done);
    for (int a = 0; a < loop.nbase; ++a) {
      if (!writes[a]) continue;
      for (int b = 0; b < loop.nbase; ++b) {
        if (a == b || (writes[b] && b < a)) continue;
        base(b), op(I64_EXTEND_U), extent(a), op(I64_LT_U);
        base(a), op(I64_EXTEND_U), extent(b), op(I64_LT_U), op(I32_AND);
        if (scale[a] == scale[b] && scale[a] == stepScale[a] && scale[b] == stepScale[b])
          base(a), base(b), op(I32_NE), op(I32_AND);
        brA(BR_IF, done);
      }
    }
    if (staticBufferVectors) {
      bufferLoop(loop, i, current, limit, canonical);
      close(), get(current), def(v);
      return;
    }
    u32 nan = newLocal(V128);
    std::vector<u32> reg;
    for (const VN& node : loop.nodes) {
      reg.push_back(node.op == VN::STORE ? 0 : newLocal(V128));
      if (node.op == VN::WCONST || node.op == VN::WINV) {
        if (node.op == VN::WCONST) i32c((int32_t)node.k);
        else push(i.args[2 + loop.nbase + node.k], I32);
        simd(17), set(reg.back());  // i32x4.splat
        continue;
      }
      if (node.op != VN::INV && node.op != VN::CONST) continue;
      if (node.op == VN::CONST && node.k == -1) {
        simd(CONST);
        for (int i = 0; i < 16; ++i) b(255);
        set(reg.back());
        continue;
      }
      if (node.op == VN::INV) push(i.args[2 + loop.nbase + node.k], F64);
      else f64c(node.k);
      if (loop.single) op(F32_DEMOTE_F64);
      simd(splat), set(reg.back());
    }
    if (!loop.words || loop.single) {
      f64c(0x7ff8000000000000ull);
      if (loop.single) op(F32_DEMOTE_F64);
      simd(splat), set(nan);
    }
    std::vector<u32> cursor;
    if (loop.words)
      for (int k = 0; k < loop.nbase; ++k) {
        cursor.push_back(newLocal(I32));
        address(k), set(cursor.back());
      }
    auto packet = [&](int copy) {
      for (size_t j = 0; j < loop.nodes.size(); ++j) {
        const VN& node = loop.nodes[j];
        bool narrow = !loop.single && node.sub == 'f';
        auto at = [&] {
          if (loop.words) get(cursor[node.k]);
          else address((int)node.k);
        };
        auto offset = [&] { return (copy * lanes) << stepScale[node.k]; };
        switch (node.op) {
          case VN::LOAD:
            if (node.strideShift) {
              int start = offset() + 4 * node.offset;
              at(), mem(I32_LOAD, 2, start), simd(17);  // i32x4.splat
              set(reg[j]);
              for (int lane = 1; lane < 4; ++lane) {
                at(), get(reg[j]), io(86, 2, start + (lane << stepScale[node.k])), b(lane);  // v128.load32_lane
                set(reg[j]);
              }
              break;
            }
            at(), io(narrow ? LOAD64_ZERO : LOAD, scale[node.k], offset());
            if (narrow) simd(PROMOTE);
            if ((node.sub == 'f' || node.sub == 'd') && canonical[j])
              tee(reg[j]), get(nan), get(reg[j]), get(reg[j]), simd(eq), simd(SELECT_LANES);
            set(reg[j]);
            break;
          case VN::STORE:
            at(), get(reg[node.a]);
            if (node.c >= 0) {
              if (node.b >= 0 && !canonical[node.b]) get(reg[node.b]);
              else at(), io(LOAD, scale[node.k], offset());
              get(reg[node.c]), simd(SELECT_LANES);
            }
            if (narrow) simd(DEMOTE), io(STORE64_LANE, scale[node.k], offset()), b(0);
            else io(STORE, scale[node.k], offset());
            break;
          case VN::CMP: {
            static constexpr int offset[] = {0, 1, 2, 4, 3, 5};
            get(reg[node.a]), get(reg[node.b]), simd(eq + offset[node.sub - O_EQ]), set(reg[j]);
            break;
          }
          case VN::AND: get(reg[node.a]), get(reg[node.b]), simd(AND), set(reg[j]); break;
          case VN::ANDN: get(reg[node.b]), get(reg[node.a]), simd(AND_NOT), set(reg[j]); break;
          case VN::OR: get(reg[node.a]), get(reg[node.b]), simd(OR), set(reg[j]); break;
          case VN::SEL: case VN::WSEL: get(reg[node.b]), get(reg[node.c]), get(reg[node.a]), simd(SELECT_LANES), set(reg[j]); break;
          case VN::WCMP: get(reg[node.a]), get(reg[node.b]), simd(node.sub == O_EQ ? 55 : 56), set(reg[j]); break;
          case VN::BIN: get(reg[node.a]), get(reg[node.b]), simd(add + node.sub), set(reg[j]); break;
          case VN::WBIN:
            get(reg[node.a]);
            if (node.sub == O_SHL || node.sub == O_SHR)
              i32c(node.k & 31), simd(node.sub == O_SHL ? 171 : node.k & 32 ? 172 : 173);
            else {
              static constexpr int arithmetic[] = {174, 177, 181};
              static constexpr int bitwise[] = {AND, OR, 81};
              get(reg[node.b]), simd(node.sub <= O_MUL ? arithmetic[node.sub] : bitwise[node.sub - O_BAND]);
            }
            set(reg[j]);
            break;
          case VN::NEG: get(reg[node.a]), simd(neg), set(reg[j]); break;
          case VN::SQRT: get(reg[node.a]), simd(sqrt), set(reg[j]); break;
          case VN::FLOOR: get(reg[node.a]), simd(loop.single ? 104 : 117), set(reg[j]); break;
          case VN::F32BITS:
            get(reg[node.a]), get(nan), get(reg[node.a]), get(reg[node.a]), simd(eq), simd(SELECT_LANES), set(reg[j]);
            break;
          default: break;
        }
      }
    };
    u32 last = newLocal(I64);
    auto batches = [&](int copies, int tail) {
      int count = copies * lanes;
      get(limit), i64c(count), op(I64_SUB), set(last);
      open(LOOP);
      get(current), get(last), op(I64_GT_S), brA(BR_IF, tail);
      vmb(), mem(I32_LOAD, 2, vo(&vm->poll)), brA(BR_IF, done);
      for (int copy = 0; copy < copies; ++copy) packet(copy);
      for (size_t k = 0; k < cursor.size(); ++k)
        get(cursor[k]), i32c(count << stepScale[k]), op(I32_ADD), set(cursor[k]);
      get(current), i64c(count), op(I64_ADD), set(current);
      op(BR), u(0), close();
    };
    if (loop.words) {
      open(BLOCK);
      batches(4, nest());
      close();
    }
    batches(1, done);
    close();
    get(current), def(v);
  }

  void prologue() {
    // Replaced (reloaded): a direct call continues through the stub; except a failed guard of this code, which
    // enters the tier-1 body with the window's low bit set: it runs that body (gen_wasm.h finish).
    // (OSR's entry, from a tier-1 frame in its loop, has neither: gen_wasm.h loopCount)
    if (f.stub && f.osrBlock < 0) {
      op(I32_CONST), rel(f.stub, REL_OWN), mem(I32_LOAD8_U, 0, 0), open(IF, VOID, UNLIKELY);
      get(W), i32c(1), op(I32_AND), open(IF, VOID), get(W), i32c(1), op(I32_XOR), set(W), op(ELSE);
#if __wasm__ && !ONE_THREAD
      get(SP), op(GLOBAL_SET), u(0), i32c((int32_t)slotOf(vm->helpers[H_POLL])), op(CALL_INDIRECT), u(1 + H_POLL), u(0);
#endif
      for (u32 p = 0; p < A0 + NA; p++) get(p);
      op(I32_CONST), rel(f.stub, REL_SLOT), op(RETURN_CALL_INDIRECT), u(0), u(0), close(), close();
    }
    for (u32 g : f.guard) {  // a speculated argument that is not a number: the tier-1 body
      g < NA ? get(A0 + g) : (get(W), mem(I64_LOAD, 3, 8 * g));
      isNumTop(), op(I32_EQZ), open(IF, VOID, UNLIKELY);
      get(W);
      if (f.stub) i32c(1), op(I32_OR);
      for (u32 p = SP; p < A0 + NA; p++) get(p);
      i32c((int32_t)slotOf(f.deopt)), op(RETURN_CALL_INDIRECT), u(0), u(0), close();
    }
    op(GLOBAL_GET), u(1), set(vmL);
    get(SP);
    if (size) i32c(size), op(I32_SUB);
    set(FP);
    if (size) {  // FP < limit, or a safepoint wanted: one load and compare (see rt_stack)
      get(FP);
      if (f.entryPoll) op(I64_EXTEND_U), vmb(), mem(I64_LOAD, 3, vo(&vm->limit)), op(I64_LT_U);
      else vmb(), mem(I32_LOAD, 2, vo(&vm->limit)), op(I32_LT_U);
      int stack = f.entryPoll ? H_STACK : H_STACK_ONLY;
      open(IF, VOID, UNLIKELY), get(FP), op(GLOBAL_SET), u(0), i32c((int32_t)slotOf(vm->helpers[stack])), op(CALL_INDIRECT), u(1 + stack), u(0), close();
    }
    for (int v : f.blocks[0].code)
      if (f.ins[v].op == ir::PARAM && f.fwd[v] < 0 && loc[v] >= 0) {
        u32 a = (u32)f.ins[v].k;
        a < NA ? get(A0 + a) : (get(W), mem(I64_LOAD, 3, 8 * a));
        if (wty(v) == F64) op(F64_REINTERPRET);
        set((u32)loc[v]);
      }
  }
  Code run() {
    prepare();
    reach();  // (after split(): its blocks too)
    parts();
    liveness();
    frame();
    loc.assign(f.ins.size(), -1);
    for (int b : rpo)
      for (int v : f.blocks[b].code)
        if (tracked(v) && use[v]) loc[v] = (int)newLocal(wty(v));
    vmL = newLocal(I32), lblL = newLocal(I32);
    for (int b : rpo)
      for (int v : f.blocks[b].code)
        if (f.fwd[v] < 0 && f.ins[v].op == ir::REENTER) reL[v] = newLocal(I32);
    if (anyTry) actL = newLocal(I32), excL = newLocal(I64), resumeL = newLocal(I32);
    line = f.ins.size() > 1 ? f.ins[1].line : 0;
    k.lines.push_back({0, line});
    prologue();
    if (anyTry) {  // the body in a try_table: a throw while a try is open goes to its landing, through D
      for (auto& [var, j] : copyAt) get(FP), i64c(0), mem(I64_STORE, 3, slotOff(copyBase + j));  // (a copy not made yet)
      open(LOOP), open(BLOCK, I64), open(TRY_TABLE), u(1), b(0), u(0), u(0);  // one catch: tag 0, to the block
    }
    if (!dOrder.empty()) open(BLOCK, VOID, NOHINT, {TOD, -1});
    if (anyTry) get(resumeL), op(BR_IF), u(0);  // (a catch: to its landing)
    doTree(0);
    if (!dOrder.empty()) {
      close();
      int n = (int)dOrder.size();
      open(LOOP, VOID, NOHINT, {DISP, -1});
      for (int j = n - 1; j >= 0; j--) open(BLOCK);
      get(lblL), op(BR_TABLE), u(n);
      for (int j = 0; j < n; j++) u(j);
      u(0);
      for (int j = 0; j < n; j++) close(), body(dOrder[j], true);
      close();
    }
    op(UNREACHABLE);
    if (anyTry) close(), op(UNREACHABLE), close(), catchAll(), close(), op(UNREACHABLE);
    op(ENDOP);
    for (auto [l, b] : f.osrEntries) k.osrAt.push_back({l, 0});  // (one function: the caller says which loop)
    return std::move(k);
  }
};
}  // namespace lower

inline Code lowerWasm(ir::Func& f, bool* interpreted = nullptr) { return lower::LowerWasm(f, interpreted).run(); }
