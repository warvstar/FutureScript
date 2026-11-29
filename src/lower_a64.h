// The optimizing tier's arm64 lowering: an ir::Func (gen_ir.h) to machine code that tier 1's conventions can call
// and be called from (arguments in x0..x7 and the window x8; x26 the stack limit, x27 the tag, x28 the VM block;
// x19..x25 and d8..d15 callee-saved).
//
//   1. Blocks in reverse postorder (a branch's true side right after it), critical edges split for phi moves.
//   2. Types: a value is a number (NUM: it lives in a d-register) if it is an fadd and the like, a number constant,
//      a parameter the entry guard checks, or a phi of numbers. Everything else is boxed (ANY: an x-register).
//   3. Liveness, then one interval per value over the linear order: from its first to its last position live.
//   4. Linear scan (Poletto and Sarkar): an interval that spans a call gets a callee-saved register; others take a
//      scratch one first. With none free, the value lives in a frame slot. Constants take no register: each use
//      materializes them.
//   5. Emission. x0..x2 carry operands into calls, helpers and generic operations; x9..x12, x16, x17, d0, d1 and
//      d16..d18 are temporaries; none of them is ever allocated.
#pragma once
#include "ir.h"
#include "compile.h"
#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace lower {
using namespace a64;
using ir::Ins;
constexpr u32 ldrdi(u32 t, u32 n, u32 off) { return 0xfd400000 | (off / 8) << 10 | n << 5 | t; }  // ldr d, [n, #off]
constexpr u32 strdi(u32 t, u32 n, u32 off) { return 0xfd000000 | (off / 8) << 10 | n << 5 | t; }
constexpr u32 fsqrt(u32 d, u32 n) { return 0x1e61c000 | n << 5 | d; }
constexpr u32 CC[] = {EQ, NE, MI, LS, GT, GE};  // O_EQ..O_GE after fcmp (false when unordered), as gen_a64.h
inline int fimm8(double v) {
  uint64_t b = std::bit_cast<uint64_t>(v), e = b >> 52 & 0x7ff;
  if ((b & 0xffffffffffff) || e < 0x3fc || e > 0x403) return -1;
  return int((b >> 63) << 7 | uint64_t(e < 0x400) << 6 | (e & 3) << 4 | (b >> 48 & 15));
}
struct Loc { enum K : uint8_t { NONE, X, D, MEM } k = NONE; int n = 0; bool operator==(const Loc&) const = default; };

struct Lower {
  ir::Func& f;
  Code k;
  std::vector<int> order, at;       // blocks in layout order; each block's index there (-1: unreachable)
  std::vector<ir::Ty> ty;
  std::vector<Loc> loc;
  std::vector<int> from, to;        // each value's interval (-1: none)
  std::vector<int> pos, bstart, bend;
  // The frame, from sp up: the argument window (wslots), the save area (scratch registers live across a helper),
  // the spill slots, then the callee-saved registers below x29.
  int spills = 0, maxX = 0, maxD = 0;  // frame slots for spills; callee-saved x19.. and d8.. used
  int wslots = 0;
  static constexpr int NSAVE = 19;     // x3..x7, x13..x15, d2..d7, d19..d23
  u32 slotOff(int n) const { return u32(8 * (wslots + NSAVE + n)); }
  bool anyCall = false;
  std::vector<std::pair<int, int>> fix;  // (instruction, block) branches to patch
  std::vector<int> deopts;               // guard branches to the deopt jump

  explicit Lower(ir::Func& fn) : f(fn) {}
  [[noreturn]] void no(const char* what) { compileFail(std::string("opt: ") + what, false); }
  int R(int v) { return f.R(v); }
  bool isConst(int v) { return v == 0 || (f.ins[v].op == ir::CONST && !(f.ins[v].flags & 1)); }  // (1: hoisted)

  // ---- 0. speculation's clean-up: a checked value replaces its operand wherever the check dominates; operations
  // whose operands are now numbers become their number forms; a check of a number goes ----
  std::vector<int> rpo, rpoAt, idom;
  std::vector<char> reachable;
  int vroot = 0;  // the virtual root above block 0 and the landings (a block index past the last)
  // The graph's roots: block 0, then each try's landing whose TRYBEGIN is reached (a throw enters it: no edge does).
  // Nothing dominates a landing, so nothing computed before it is taken to be in a register there.
  template <class Succ> std::vector<int> walk(Succ succ, std::vector<int>& state) {
    size_t nb = f.blocks.size();
    std::vector<int> roots{0};
    state.assign(nb, 0);
    auto dfs = [&](int r, std::vector<int>* post) {
      std::vector<std::pair<int, int>> stack{{r, 0}};
      state[r] = 1;
      while (!stack.empty()) {
        auto& [b, i] = stack.back();
        if (i < 2) {
          int s = succ(b, i++);
          if (s >= 0 && !state[s]) state[s] = 1, stack.push_back({s, 0});
          continue;
        }
        if (post) post->push_back(b);
        stack.pop_back();
      }
    };
    dfs(0, nullptr);
    for (bool more = !f.landings.empty(); more;) {
      more = false;
      for (size_t v = 1; v < f.ins.size(); v++)
        if (f.ins[v].op == ir::TRYBEGIN && f.fwd[v] < 0 && f.ins[v].block >= 0 && state[f.ins[v].block])
          if (int L = (int)f.ins[v].k2; !state[L]) roots.push_back(L), dfs(L, nullptr), more = true;
    }
    std::vector<int> post;  // again, landings first, so that block 0 comes first in the reverse
    state.assign(nb, 0);
    for (size_t r = roots.size(); r-- > 0;) dfs(roots[r], &post);
    std::reverse(post.begin(), post.end());
    return post;
  }
  bool isRoot(int b) { return b == 0 || f.blocks[b].landing; }
  void reach() {
    size_t nb = f.blocks.size();
    std::vector<int> state;
    rpo = walk([&](int b, int i) { return f.blocks[b].succ[i]; }, state);
    vroot = (int)nb;
    rpoAt.assign(nb, -1), reachable.assign(nb, 0);
    for (int i = 0; i < (int)rpo.size(); i++) rpoAt[rpo[i]] = i, reachable[rpo[i]] = 1;
    idom.assign(nb, -1);
    for (int b : rpo) if (isRoot(b)) idom[b] = vroot;
    auto order = [&](int a) { return a == vroot ? -1 : rpoAt[a]; };
    auto meet = [&](int a, int b) {
      while (a != b) {
        while (order(a) > order(b)) a = idom[a];
        while (order(b) > order(a)) b = idom[b];
      }
      return a;
    };
    for (bool again = true; again;) {
      again = false;
      for (int b : rpo) {
        if (isRoot(b)) continue;
        int d = -1;
        for (int p : f.blocks[b].preds) if (reachable[p] && idom[p] >= 0) d = d < 0 ? p : meet(p, d);
        if (d != idom[b]) idom[b] = d, again = true;
      }
    }
  }
  bool dominates(int a, int b) {
    for (;;) {
      if (a == b) return true;
      if (b == vroot || idom[b] < 0) return false;
      b = idom[b];
    }
  }
  bool propagate() {
    std::unordered_map<int, std::vector<int>> checks;
    std::vector<int> at(f.ins.size(), 0);
    for (int b : rpo)
      for (int i = 0; i < (int)f.blocks[b].code.size(); i++) {
        int v = f.blocks[b].code[i];
        at[v] = i;
        if (f.ins[v].op == ir::NUMOF && f.fwd[v] < 0) checks[R(f.ins[v].a)].push_back(v);
      }
    if (checks.empty()) return false;
    auto best = [&](int v, int b, int pos) {  // a check of v that dominates position pos of block b
      auto it = checks.find(v);
      if (it == checks.end()) return -1;
      for (int c : it->second) {
        int cb = f.ins[c].block;
        if (cb == b ? at[c] < pos : dominates(cb, b)) return c;
      }
      return -1;
    };
    bool changed = false;
    for (int b : rpo)
      for (int idx = 0; idx < (int)f.blocks[b].code.size(); idx++) {
        int u = f.blocks[b].code[idx];
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        if (i.op == ir::PHI) {
          for (size_t k = 0; k < i.args.size(); k++) {
            int p = f.blocks[b].preds[k];
            if (!reachable[p]) continue;
            int c = best(R(i.args[k]), p, 1 << 30);
            if (c >= 0 && c != u && R(i.args[k]) != c) i.args[k] = c, changed = true;
          }
          continue;
        }
        auto fix = [&](int& slot) {
          if (slot <= 0) return;
          int c = best(R(slot), b, idx);
          if (c >= 0 && c != u) slot = c, changed = true;
        };
        fix(i.a), fix(i.b);
        for (int& a : i.args) fix(a);
      }
    return changed;
  }
  void fold(int b, int keep) {  // b's branch always goes to succ[keep]
    ir::Block& Bk = f.blocks[b];
    int live = Bk.succ[keep], dead = Bk.succ[1 - keep];
    f.ins[Bk.code.back()].op = ir::JMP, Bk.succ[0] = live, Bk.succ[1] = -1;
    if (dead < 0 || dead == live) return;
    auto& ps = f.blocks[dead].preds;
    int idx = int(std::find(ps.begin(), ps.end(), b) - ps.begin());
    if (idx == (int)ps.size()) return;
    ps.erase(ps.begin() + idx);
    for (int v : f.blocks[dead].code)
      if (f.ins[v].op == ir::PHI && idx < (int)f.ins[v].args.size()) {
        f.ins[v].args.erase(f.ins[v].args.begin() + idx);
        if (ps.size() == 1 && f.fwd[v] < 0 && R(f.ins[v].args[0]) != v) f.fwd[v] = R(f.ins[v].args[0]);  // (as prune())
      }
  }
  bool strengthen() {
    types();
    bool changed = false;
    for (int b : rpo)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        auto num = [&](int v) { return v >= 0 && ty[R(v)] == ir::NUM; };
        if (i.op == ir::NUMOF && num(i.a)) { f.fwd[u] = R(i.a), changed = true; continue; }
        if (i.op == ir::NEG && num(i.a)) { i.op = ir::FNEG, i.ty = ir::NUM, changed = true; continue; }
        if (i.op == ir::BIN || (i.op == ir::BRANCH && i.sub == ir::C_CMP)) {
          uint8_t fl = uint8_t(num(i.a) | num(i.b) << 1);
          if ((i.flags & 3) != fl) i.flags = uint8_t((i.flags & ~3) | fl), changed = true;
          if (i.op == ir::BIN && fl == 3 && i.sub <= O_DIV) i.op = ir::FBIN, i.ty = ir::NUM, changed = true;
        }
        if (i.op == ir::BRANCH && i.sub == ir::C_ISNUM && num(i.a)) fold(b, 0), changed = true;
        else if (i.op == ir::BRANCH && i.sub == ir::C_NONZERO && isConst(i.a)) fold(b, i.a && f.ins[i.a].k ? 0 : 1), changed = true;
      }
    return changed;
  }
  void speculated() {
    for (int round = 0; round < 8; round++) {
      reach();
      bool p = propagate();
      resolve();
      bool s = strengthen();
      resolve();
      reach();
      bool a = available();
      resolve();
      bool m = mergeChecks();
      if (!p && !s && !a && !m) break;
    }
  }
  // Checks and slot reads already made on every path here: a branch on a condition known true goes, a slot read again
  // (or just written) is the value it had. A header holds until something that may run arbitrary code (or grow an
  // instance's slots: rt_setf) runs; a slot, until then or a store to that slot of maybe the same object.
  // A slot read checked not to be ABSENT, then checked to be a number with only pure work between: the number check
  // alone (no number is ABSENT), its failure resuming at the read as the first check's did (the pure work runs again).
  static bool pure(const Ins& i) {
    switch (i.op) {
      case ir::CONST: case ir::PHI: case ir::FBIN: case ir::FNEG: case ir::FSQRT: case ir::NUMOF: case ir::GETSLOT:
      case ir::SLOTS: case ir::ADDI: case ir::GLOAD: case ir::NOT: case ir::JMP: case ir::LISTBASE: case ir::LISTLEN:
      case ir::ELEM: return true;
      case ir::BIN: return i.flags == 3;
      case ir::BRANCH: return (i.sub != ir::C_CMP || i.flags == 3) && i.sub != ir::C_POLL && i.sub != ir::C_ENTRY && i.sub != ir::C_EPOCH;
      default: return false;
    }
  }
  bool mergeChecks() {
    bool changed = false;
    for (int b : rpo) {
      Ins& t = f.ins[f.blocks[b].code.back()];
      if (t.op != ir::BRANCH || t.sub != ir::C_ISNUM || f.ins[R(t.a)].op != ir::GETSLOT) continue;
      int v = R(t.a), cur = b, A = -1;
      for (int steps = 0; steps < 64; steps++) {
        auto& code = f.blocks[cur].code;
        bool ok = true;
        for (int k = (int)code.size() - (cur == b ? 2 : 1); k >= 0 && ok; k--) ok = f.fwd[code[k]] >= 0 || pure(f.ins[code[k]]);
        if (!ok || f.blocks[cur].preds.size() != 1) break;
        int p = f.blocks[cur].preds[0];
        Ins& pt = f.ins[f.blocks[p].code.back()];
        if (pt.op == ir::BRANCH && pt.sub == ir::C_NEBITS && R(pt.a) == v && pt.k == (int64_t)ABSENT && f.blocks[p].succ[0] == cur) { A = p; break; }
        cur = p;
      }
      int ta = A >= 0 ? f.blocks[A].succ[1] : -1, tn = f.blocks[b].succ[1];
      if (ta < 0 || tn < 0 || ta == tn || ta == b) continue;
      auto& np = f.blocks[tn].preds;
      int in = int(std::find(np.begin(), np.end(), b) - np.begin());
      if (in == (int)np.size()) continue;
      np.erase(np.begin() + in);
      for (int u : f.blocks[tn].code)
        if (f.ins[u].op == ir::PHI && in < (int)f.ins[u].args.size()) f.ins[u].args.erase(f.ins[u].args.begin() + in);
      auto& ap = f.blocks[ta].preds;
      int ia = int(std::find(ap.begin(), ap.end(), A) - ap.begin());
      ap.push_back(b);
      for (int u : f.blocks[ta].code)
        if (f.ins[u].op == ir::PHI && ia < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[ia]);
      f.blocks[b].succ[1] = ta;
      fold(A, 0), changed = true;
    }
    return changed;
  }
  // Guards out of loops: a check in a loop of values from before it, made on every iteration, that nothing in the loop
  // can make false, is made once before the loop as well (at its C_ENTRY, failing to where the loop starts in the
  // generic copy); available() then drops the one inside.
  struct Loop {
    int e = -1, P = -1, H = -1, T = -1;  // the C_ENTRY's block, the block into the head, the head, the resume point
    int last = -1;                       // the block before P (e, or the last guard hoisted)
    std::vector<int> latches;
    std::vector<char> in;  // the loop's blocks
    bool kills = false;    // something in it may run code
  };
  bool loopAt(int e, Loop& L) {  // e ends in a C_ENTRY with a resume point: its loop
    if (!reachable[e] || f.blocks[e].cold) return false;
    Ins& t = f.ins[f.blocks[e].code.back()];
    L.e = e, L.P = f.blocks[e].succ[0], L.T = f.blocks[e].succ[1];
    if (t.op != ir::BRANCH || t.sub != ir::C_ENTRY || L.T < 0 || L.P < 0) return false;
    // e, then guards hoisted before (failing to T, or folded since), then P (a jump), then the head (with a back-edge)
    size_t nb = rpoAt.size();
    auto head = [&](int b, int from) {
      for (int p : f.blocks[b].preds) if (p != from && p < (int)nb && reachable[p] && b < (int)nb && dominates(b, p)) return true;
      return false;
    };
    int prev = e, cur = L.P;
    for (int steps = 0; cur >= 0 && !head(cur, prev); steps++) {
      if (steps > 64 || (f.blocks[cur].succ[1] >= 0 && f.blocks[cur].succ[1] != L.T)) return false;
      prev = cur, cur = f.blocks[cur].succ[0];
    }
    if (cur < 0 || prev == e) return false;
    L.H = cur, L.P = prev;
    if (f.blocks[L.P].succ[1] >= 0 || f.ins[f.blocks[L.P].code.back()].op != ir::JMP) return false;
    L.last = -1;
    for (int b = e; b != L.P; b = f.blocks[b].succ[0]) L.last = b;
    if (!reachable[L.H]) return false;
    for (int p : f.blocks[L.H].preds) if (p < (int)nb && reachable[p] && p != L.P && dominates(L.H, p)) L.latches.push_back(p);
    if (L.latches.empty()) return false;
    L.in.assign(f.blocks.size(), 0);
    std::vector<int> work = L.latches;
    L.in[L.H] = 1;
    while (!work.empty()) {
      int b = work.back();
      work.pop_back();
      if (L.in[b]) continue;
      L.in[b] = 1;
      for (int p : f.blocks[b].preds) if (p < (int)nb && reachable[p] && !L.in[p]) work.push_back(p);
    }
    for (size_t b = 0; b < nb; b++) if (L.in[b] && !dominates(L.H, (int)b)) return false;  // (a try's landing in it)
    for (size_t b = 0; b < nb; b++)
      if (L.in[b]) for (int u : f.blocks[b].code) if (f.fwd[u] < 0 && killsFacts(f.ins[u])) L.kills = true;
    return true;
  }
  bool invariant(Loop& L, int v, const std::vector<char>& moved) {  // defined before L (or moved out of it)
    if (v < 0) return true;
    v = R(v);
    if (v == 0 || f.ins[v].op == ir::CONST || moved[v]) return true;
    int b = f.ins[v].block;
    return b >= 0 && b < (int)rpoAt.size() && !L.in[b] && dominates(b, L.P);
  }
  bool everyIteration(Loop& L, int b) {
    for (int l : L.latches) if (!dominates(b, l)) return false;
    return true;
  }
  // Guards out of loops: a check in a loop of values from before it, made on every iteration, that nothing in the loop
  // can make false, is made once before the loop as well (at its C_ENTRY, failing to where the loop starts in the
  // generic copy); available() then drops the one inside.
  bool hoistGuards() {
    reach();
    bool any = false;
    size_t nb0 = f.blocks.size();
    std::vector<char> none(f.ins.size(), 0);
    for (size_t e = 0; e < nb0; e++) {
      Loop L;
      if (!loopAt((int)e, L)) continue;
      std::set<Key> done;
      bool grew = false;
      int last = L.P;  // the guards go between it and the head (then a new P, for loads that need them)
      auto between = [&](int n) {  // n between last and the head
        f.blocks[last].succ[0] = n, f.blocks[n].succ[0] = L.H, f.blocks[n].preds = {last};
        for (int& p : f.blocks[L.H].preds) if (p == last) p = n;
        last = n;
      };
      for (int b : rpo) {
        if (!L.in[b] || f.blocks[b].cold) continue;
        Ins g = f.ins[f.blocks[b].code.back()];
        if (g.op != ir::BRANCH) continue;
        bool holds = g.sub == ir::C_KIND || g.sub == ir::C_NEBITS || g.sub == ir::C_ISNUM || ((g.sub == ir::C_HDR || g.sub == ir::C_NOTXN) && !L.kills);
        if (!holds || !invariant(L, g.a, none) || !invariant(L, g.b, none) || !everyIteration(L, b)) continue;
        if (!done.insert(factOf(g)).second) continue;
        int n = f.newBlock(true, true);
        f.blocks[n].cold = false, f.cur = n, f.line = g.line;
        f.add({.op = ir::BRANCH, .sub = g.sub, .flags = g.flags, .a = g.a, .b = g.b, .k = g.k});
        between(n), f.blocks[n].succ[1] = L.T;
        auto& tp = f.blocks[L.T].preds;
        int ie = int(std::find(tp.begin(), tp.end(), (int)e) - tp.begin());
        tp.push_back(n);
        for (int u : f.blocks[L.T].code)
          if (f.ins[u].op == ir::PHI && ie < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[ie]);
        any = true, grew = true;
      }
      if (grew) {
        int n = f.newBlock(true, true);
        f.blocks[n].cold = false, f.cur = n, f.add({.op = ir::JMP}), between(n);
        reach();
      }  // (the next loop's analysis sees these blocks)
    }
    return any;
  }
  // Loads out of loops: an instance's slots, a slot, a list's elements and length, of values from before the loop, on
  // every iteration of a loop that calls nothing (nor stores to that slot), move to the block before its head, if the
  // checks they need hold there.
  bool hoistLoads() {
    reach();
    if (factsOut.size() != f.blocks.size()) return false;
    bool any = false;
    std::vector<char> moved(f.ins.size(), 0);
    for (size_t e = 0; e < rpoAt.size(); e++) {
      Loop L;
      if (!loopAt((int)e, L)) continue;
      if (L.kills) continue;
      const Facts& at = factsOut[L.P];
      std::set<int64_t> stored;  // slots stored to in the loop
      for (size_t b = 0; b < rpoAt.size(); b++)
        if (L.in[b]) for (int u : f.blocks[b].code) if (f.fwd[u] < 0 && f.ins[u].op == ir::SETSLOT) stored.insert(f.ins[u].k);
      auto headerOf = [&](int obj) -> int64_t {  // the header a check made sure of, or -1
        for (auto& [c, a, k] : at.conds) if (c == ir::C_HDR && a == obj) return k;
        return -1;
      };
      for (int b : rpo) {
        if (!L.in[b] || f.blocks[b].cold || !everyIteration(L, b)) continue;
        auto& code = f.blocks[b].code;
        for (size_t idx = 0; idx < code.size();) {
          int u = code[idx];
          Ins& i = f.ins[u];
          bool ok = f.fwd[u] < 0 && invariant(L, i.a, moved);
          if (ok) switch (i.op) {
            case ir::SLOTS: ok = headerOf(R(i.a)) >= 0; break;
            case ir::NUMOF: ok = (i.flags & 1) || at.conds.count(Key{ir::C_ISNUM, R(i.a), 0}); break;  // (1: proven)
            case ir::GETSLOT: {
              int s = R(i.a);  // its slots, of an object whose header (so its slot count) a check made sure of
              int64_t h = f.ins[s].op == ir::SLOTS ? headerOf(R(f.ins[s].a)) : -1;
              ok = h >= 0 && (h >> 16 & 0xffff) > i.k && !stored.count(i.k);
              break;
            }
            case ir::LISTBASE: case ir::LISTLEN: ok = at.conds.count(Key{ir::C_KIND, R(i.a), (int64_t)K::List * 2}) ||
                                                      at.conds.count(Key{ir::C_KIND, R(i.a), (int64_t)K::List * 2 + 1}); break;
            default: ok = false;
          }
          if (!ok) { idx++; continue; }
          code.erase(code.begin() + idx);
          auto& pc = f.blocks[L.P].code;
          pc.insert(pc.end() - 1, u), i.block = L.P, moved[u] = 1, any = true;
        }
      }
    }
    return any;
  }
  static bool killsFacts(const Ins& i) {
    switch (i.op) {
      case ir::CALL: case ir::CALLW: case ir::CONSTRUCT: case ir::HELPER: case ir::POLL: case ir::FIELD: case ir::INDEX:
      case ir::LISTPUSH: case ir::COLLECT: case ir::NEG: case ir::EFFIN: case ir::CAPSTORE: case ir::INVENTER: return true;
      case ir::BIN: return i.flags != 3;
      case ir::BRANCH: return i.sub == ir::C_CMP && i.flags != 3;
      default: return false;
    }
  }
  // What is known at a point: conditions (cond, a, k), and values loaded (op, a, k) -> the value. Conditions on a
  // value's bits or kind hold for good; a header, the transaction state and anything loaded from memory hold until
  // something that may run code. A fact about a value defined in a loop dies where the value is defined again.
  using Key = std::tuple<int, int, int64_t>;
  struct Facts {
    struct Conds {  // (sorted vectors: these are copied and compared a lot)
      std::vector<Key> v;
      bool count(const Key& k) const { return std::binary_search(v.begin(), v.end(), k); }
      void insert(const Key& k) { auto it = std::lower_bound(v.begin(), v.end(), k); if (it == v.end() || *it != k) v.insert(it, k); }
      bool empty() const { return v.empty(); }
      std::vector<Key>::const_iterator begin() const { return v.begin(); }
      std::vector<Key>::const_iterator end() const { return v.end(); }
      bool operator==(const Conds&) const = default;
    } conds;
    struct Vals {
      std::vector<std::pair<Key, int>> v;
      using It = std::vector<std::pair<Key, int>>::iterator;
      It find(const Key& k) {
        auto it = std::lower_bound(v.begin(), v.end(), k, [](auto& e, const Key& x) { return e.first < x; });
        return it != v.end() && it->first == k ? it : v.end();
      }
      It end() { return v.end(); }
      int& operator[](const Key& k) {
        auto it = std::lower_bound(v.begin(), v.end(), k, [](auto& e, const Key& x) { return e.first < x; });
        if (it == v.end() || it->first != k) it = v.insert(it, {k, 0});
        return it->second;
      }
      bool empty() const { return v.empty(); }
      void clear() { v.clear(); }
      bool operator==(const Vals&) const = default;
    } vals;
    bool operator==(const Facts&) const = default;
  };
  std::vector<Facts> factsOut;  // what available() found at each block's end (its last run)
  Key factOf(const Ins& i) {
    switch (i.sub) {
      case ir::C_HDR: return {i.sub, R(i.a), f.ins[R(i.b)].k};
      case ir::C_NEBITS: case ir::C_KIND: return {i.sub | (i.flags & 1) << 8, R(i.a), i.k};  // (flags 1 a fact of its own)
      case ir::C_NOTXN: return {i.sub, -1, 0};
      case ir::C_ISNUM: return {i.sub, R(i.a), 0};
      case ir::C_INBOUNDS: return {i.sub, R(i.a), R(i.b)};
      default: return {-1, 0, 0};
    }
  }
  static bool lasting(int cond) { cond &= 255; return cond == ir::C_NEBITS || cond == ir::C_KIND || cond == ir::C_INBOUNDS || cond == ir::C_ISNUM; }
  // Runs block b's code over s; with apply, also drops what s already knows. Returns whether anything changed.
  std::vector<char> mentioned;  // values some fact has named (in this run of available()): only they need forgetting
  void mention(int v) { if (v >= 0 && v < (int)mentioned.size()) mentioned[v] = 1; }
  bool transfer(int b, Facts& s, bool apply) {
    bool changed = false;
    for (int u : f.blocks[b].code) {
      if (f.fwd[u] >= 0) continue;
      Ins& i = f.ins[u];
      if (mentioned[u] && (!s.conds.empty() || !s.vals.empty())) {  // u is defined here: what was known about an earlier u goes
        std::erase_if(s.conds.v, [&](const Key& c) { return std::get<1>(c) == u || (std::get<0>(c) == ir::C_INBOUNDS && std::get<2>(c) == u); });
        std::erase_if(s.vals.v, [&](auto& e) { auto& [op, a, k] = e.first; return a == u || e.second == u || (op == ir::ELEM && k == u); });
      }
      int64_t k = i.op == ir::GETSLOT ? i.k : i.op == ir::ELEM ? R(i.b) : 0;
      switch (i.op) {
        case ir::SLOTS: case ir::GETSLOT: case ir::LISTBASE: case ir::LISTLEN: case ir::ELEM: {
          Key key{i.op, R(i.a), k};
          if (auto it = s.vals.find(key); it != s.vals.end()) {
            if (apply) f.fwd[u] = it->second, changed = true;
          } else s.vals[key] = u, mention(R(i.a)), mention(u), mention(i.op == ir::ELEM ? (int)k : -1);
          continue;
        }
        case ir::SETSLOT: case ir::SETELEM: {
          int load = i.op == ir::SETSLOT ? ir::GETSLOT : ir::ELEM;
          int64_t at = i.op == ir::SETSLOT ? i.k : R(i.b);
          std::erase_if(s.vals.v, [&](auto& e) { return std::get<0>(e.first) == load && (load == ir::ELEM || std::get<2>(e.first) == at); });
          int v = R(i.op == ir::SETSLOT ? i.b : i.args[0]);
          s.vals[{load, R(i.a), at}] = v, mention(R(i.a)), mention(v), mention(load == ir::ELEM ? (int)at : -1);
          continue;
        }
        default: break;
      }
      if (i.op == ir::BRANCH && apply) {
        Key c = factOf(i);
        if (std::get<0>(c) >= 0 && s.conds.count(c)) { fold(b, 0), changed = true; continue; }
      }
      if (killsFacts(i)) std::erase_if(s.conds.v, [](const Key& c) { return !lasting(std::get<0>(c)); }), s.vals.clear();
    }
    return changed;
  }
  bool available() {
    size_t nb = f.blocks.size();
    std::vector<Facts> out(nb);
    std::vector<char> known(nb, 0);  // out[b] computed (until then it is everything: the meet ignores it)
    mentioned.assign(f.ins.size(), 0);
    auto meet = [&](int b) {
      Facts in;
      bool first = true;
      for (int p : f.blocks[b].preds) {
        if (!reachable[p] || !known[p]) continue;
        Facts from = out[p];
        Ins& t = f.ins[f.blocks[p].code.back()];
        if (t.op == ir::BRANCH && f.blocks[p].succ[0] == b && f.blocks[p].succ[1] != b)
          if (Key c = factOf(t); std::get<0>(c) >= 0)
            from.conds.insert(c), mention(std::get<1>(c)), mention(std::get<0>(c) == ir::C_INBOUNDS ? (int)std::get<2>(c) : -1);
        if (first) { in = std::move(from), first = false; continue; }
        std::erase_if(in.conds.v, [&](const Key& c) { return !from.conds.count(c); });
        std::erase_if(in.vals.v, [&](auto& e) { auto it = from.vals.find(e.first); return it == from.vals.end() || it->second != e.second; });
      }
      return in;
    };
    for (int round = 0; round < 16; round++) {
      bool again = false;
      for (int b : rpo) {
        Facts s = meet(b);
        transfer(b, s, false);
        if (!known[b] || !(s == out[b])) out[b] = std::move(s), known[b] = 1, again = true;
      }
      if (!again) break;
    }
    factsOut = out;
    bool changed = false;
    for (int b : rpo) {
      Facts s = meet(b);
      changed |= transfer(b, s, true);
    }
    return changed;
  }

  // ---- 1. order ----
  void resolve() {
    for (auto& i : f.ins) {
      if (i.a >= 0) i.a = R(i.a);
      if (i.b >= 0) i.b = R(i.b);
      for (int& a : i.args) if (a >= 0) a = R(a);
    }
  }
  std::vector<int> phis(int b) {
    std::vector<int> out;
    for (int v : f.blocks[b].code) if (f.ins[v].op == ir::PHI && f.fwd[v] < 0) out.push_back(v);
    return out;
  }
  void split() {  // an edge from a branch into a block with phis gets a block of its own (the moves go there)
    for (int b = 0; b < (int)f.blocks.size(); b++) {
      if (f.blocks[b].succ[1] < 0) continue;
      for (int s = 0; s < 2; s++) {
        int t = f.blocks[b].succ[s];
        if (t < 0 || f.blocks[t].preds.size() < 2 || phis(t).empty()) continue;
        int n = f.newBlock(true, true);
        f.cur = n, f.add({.op = ir::JMP});
        f.blocks[n].succ[0] = t, f.blocks[n].preds = {b}, f.blocks[b].succ[s] = n;
        for (int& p : f.blocks[t].preds) if (p == b) { p = n; break; }
      }
    }
  }
  void layout() {
    at.assign(f.blocks.size(), -1);
    std::vector<int> state;  // DFS, the false side first, so the true side comes right after a branch in reverse
    order = walk([&](int b, int i) { return f.blocks[b].succ[1 - i]; }, state);
    std::stable_partition(order.begin(), order.end(), [&](int b) { return !f.blocks[b].cold; });  // cold code last
    reachable.assign(f.blocks.size(), 0);
    for (int i = 0; i < (int)order.size(); i++) at[order[i]] = i, reachable[order[i]] = 1;
  }

  // ---- 2. types ----
  void types() {
    ty.assign(f.ins.size(), ir::ANY);
    for (size_t v = 0; v < f.ins.size(); v++) {
      Ins& i = f.ins[v];
      if (i.op == ir::FBIN || i.op == ir::FNEG || i.op == ir::FSQRT || i.op == ir::PHI || i.op == ir::NUMOF || i.op == ir::LISTLEN) ty[v] = ir::NUM;
      else if (i.op == ir::CONST || i.op == ir::OSRLOAD) ty[v] = i.ty;
      else if (i.op == ir::PARAM) ty[v] = std::find(f.guard.begin(), f.guard.end(), (u32)i.k) != f.guard.end() ? ir::NUM : ir::ANY;
    }
    ty[0] = ir::NUM;  // UNDEF: anything
    for (bool again = true; again;) {  // a phi of anything boxed is boxed
      again = false;
      for (size_t v = 0; v < f.ins.size(); v++)
        if (f.ins[v].op == ir::PHI && f.fwd[v] < 0 && ty[v] == ir::NUM)
          for (size_t k = 0; k < f.ins[v].args.size(); k++) {
            int p = f.blocks[f.ins[v].block].preds[k];
            if (p < (int)reachable.size() && !reachable[p]) continue;  // (an edge nothing takes)
            if (ty[R(f.ins[v].args[k])] == ir::ANY) { ty[v] = ir::ANY, again = true; break; }
          }
    }
  }

  // ---- 3. liveness and intervals ----
  // Only calls to compiled code clobber the allocated registers: a helper (a safepoint, a generic operation's slow
  // path) saves what is live around it (helper()).
  static bool callsOut(const Ins& i) { return i.op == ir::CALL || i.op == ir::CALLW || i.op == ir::CONSTRUCT; }
  template <class F> void uses(const Ins& i, F fn) {
    if (i.op == ir::PHI) return;
    if (i.a >= 0) fn(i.a);
    if (i.b >= 0) fn(i.b);
    for (int a : i.args) if (a >= 0) fn(a);
  }
  bool tracked(int v) {  // a value that needs a place
    if (v <= 0 || isConst(v) || f.fwd[v] >= 0) return false;
    ir::Op o = f.ins[v].op;
    return !ir::isTerm(o) && o != ir::GSTORE && o != ir::POLL && o != ir::TYPECHK && o != ir::VMSTORE && o != ir::SETSLOT && o != ir::SETELEM &&
           o != ir::TRYBEGIN && o != ir::TRYEND && o != ir::TSTORE && o != ir::FUEL && o != ir::CAPSTORE && o != ir::INVLEAVE;
  }
  void intervals() {
    size_t n = f.ins.size();
    pos.assign(n, -1), bstart.assign(f.blocks.size(), 0), bend.assign(f.blocks.size(), 0);
    int p = 0;
    for (int b : order) {
      bstart[b] = p, p += 2;
      for (int v : f.blocks[b].code)
        if (f.ins[v].op != ir::PHI) pos[v] = p, p += 2;
        else pos[v] = bstart[b];
      bend[b] = p - 2;
    }
    for (int b : order)
      for (int v : f.blocks[b].code)
        if (callsOut(f.ins[v]) && !f.blocks[b].cold) calls_.push_back(pos[v]);
    std::sort(calls_.begin(), calls_.end());
    std::vector<std::vector<bool>> in(f.blocks.size(), std::vector<bool>(n)), out = in;
    for (bool again = true; again;) {
      again = false;
      for (int oi = (int)order.size() - 1; oi >= 0; oi--) {
        int b = order[oi];
        std::vector<bool> live(n);
        for (int s : f.blocks[b].succ) {
          if (s < 0) continue;
          for (size_t v = 0; v < n; v++) if (in[s][v]) live[v] = true;
          int idx = int(std::find(f.blocks[s].preds.begin(), f.blocks[s].preds.end(), b) - f.blocks[s].preds.begin());
          for (int ph : phis(s)) {
            live[ph] = false;
            if (int a = R(f.ins[ph].args[idx]); tracked(a)) live[a] = true;
          }
        }
        if (live != out[b]) out[b] = live, again = true;
        auto& code = f.blocks[b].code;
        for (int i = (int)code.size() - 1; i >= 0; i--) {
          int v = code[i];
          if (f.fwd[v] >= 0) continue;
          live[v] = false;
          uses(f.ins[v], [&](int a) { if (tracked(a)) live[a] = true; });
        }
        if (live != in[b]) in[b] = live, again = true;
      }
    }
    // Each value's live ranges, block by block (lifetime holes: a loop's phi and the value it takes next can share
    // a register although the phi is used after the loop).
    rng.assign(n, {});
    std::vector<int> last(n, -1);
    for (int b : order) {
      for (int v : f.blocks[b].code)
        if (f.fwd[v] < 0) uses(f.ins[v], [&](int a) { if (tracked(a)) last[a] = pos[v]; });
      for (size_t v = 1; v < n; v++) {
        if (!tracked((int)v)) continue;
        bool def = f.ins[v].block == b && pos[v] >= 0;
        if (!in[b][v] && !def) continue;
        int s = in[b][v] ? bstart[b] : f.ins[v].op == ir::PARAM ? 0 : pos[v];
        int e = out[b][v] ? bend[b] + 1 : std::max(s, f.ins[v].block == b || in[b][v] ? last[v] : s);
        if (last[v] < s && !out[b][v]) e = s;
        rng[v].push_back({s, e});
      }
      for (int v : f.blocks[b].code) if (f.fwd[v] < 0) uses(f.ins[v], [&](int a) { if (tracked(a)) last[a] = -1; });
    }
    from.assign(n, -1), to.assign(n, -1);
    for (size_t v = 0; v < n; v++) {
      auto& r = rng[v];
      if (r.empty()) continue;
      std::sort(r.begin(), r.end());
      std::vector<std::pair<int, int>> m;
      for (auto x : r)
        if (!m.empty() && x.first <= m.back().second) m.back().second = std::max(m.back().second, x.second);
        else m.push_back(x);
      r = m, from[v] = r.front().first, to[v] = r.back().second;
    }
  }
  std::vector<std::vector<std::pair<int, int>>> rng;
  std::vector<int> calls_;
  bool liveAt(int v, int p) {  // live across position p (not just used or defined there)
    for (auto [s, e] : rng[v]) if (s < p && p < e) return true;
    return false;
  }
  bool spansCall(int v) {
    for (auto [s, e] : rng[v]) {
      auto it = std::upper_bound(calls_.begin(), calls_.end(), s);
      if (it != calls_.end() && *it < e) return true;
    }
    return false;
  }
  bool overlap(int a, int b) {
    auto &x = rng[a], &y = rng[b];
    for (size_t i = 0, j = 0; i < x.size() && j < y.size();) {
      if (x[i].first < y[j].second && y[j].first < x[i].second) return true;
      x[i].second <= y[j].second ? i++ : j++;
    }
    return false;
  }
  bool dead(int v) { for (auto [s, e] : rng[v]) if (e > s) return false; return true; }

  // Constants that take more than one instruction, used inside a loop, get a place of their own (in the entry block)
  // rather than being made again at each use.
  static bool cheapConst(uint64_t bits, bool num) {
    if (num) return !bits || fimm8(std::bit_cast<double>(bits)) >= 0;
    if (bits >= QNAN && bits <= ABSENT) return true;
    int parts = 0;
    for (int hw = 0; hw < 4; hw++) parts += (bits >> (16 * hw) & 0xffff) != 0;
    return parts <= 1;
  }
  void hoistConsts() {
    if (!f.landings.empty()) return;  // (a landing has nothing in registers: a constant there is made where it's used)
    std::vector<char> loopy(f.blocks.size(), 0);
    for (int b : order)
      for (int sc : f.blocks[b].succ)
        if (sc >= 0 && at[sc] >= 0 && at[sc] <= at[b])
          for (int i = at[sc]; i <= at[b]; i++) loopy[order[i]] = 1;
    std::vector<int> hoist;
    for (int b : order) {
      if (!loopy[b] || f.blocks[b].cold) continue;
      for (int v : f.blocks[b].code)
        if (f.fwd[v] < 0) {
          auto use = [&](int a) {
            if (a > 0 && f.ins[a].op == ir::CONST && !(f.ins[a].flags & 1) && !cheapConst((uint64_t)f.ins[a].k, f.ins[a].ty == ir::NUM))
              f.ins[a].flags |= 1, hoist.push_back(a);
          };
          if (f.ins[v].op == ir::PHI) for (int a : f.ins[v].args) use(R(a));
          else uses(f.ins[v], use);
        }
    }
    for (int c : hoist) {
      auto& from = f.blocks[f.ins[c].block].code;
      from.erase(std::find(from.begin(), from.end(), c));
      auto& c0 = f.blocks[0].code;
      size_t at0 = 0;
      while (at0 < c0.size() && (f.ins[c0[at0]].op == ir::PARAM || f.ins[c0[at0]].op == ir::PHI)) at0++;
      c0.insert(c0.begin() + at0, c), f.ins[c].block = 0;
    }
  }

  // ---- 4. linear scan ----
  void windows() {  // the largest window an instruction passes in memory
    anyCall = f.calls;
    for (auto& i : f.ins) {
      if (i.op == ir::CALLW || i.op == ir::CONSTRUCT || i.op == ir::COLLECT || i.op == ir::CALL)
        wslots = std::max(wslots, (int)i.args.size());
      if (i.op == ir::LISTPUSH) wslots = std::max(wslots, 2);
    }
    wslots = (wslots + 1) & ~1;
    if (wslots + NSAVE > 4000) no("a window that large");
  }
  void allocate() {
    loc.assign(f.ins.size(), Loc{});
    std::vector<int> vs;
    for (int v = 1; v < (int)f.ins.size(); v++) if (from[v] >= 0 && tracked(v) && !dead(v)) vs.push_back(v);
    std::sort(vs.begin(), vs.end(), [&](int a, int b) { return from[a] != from[b] ? from[a] < from[b] : a < b; });
    static const int xs[] = {3, 4, 5, 6, 7, 13, 14, 15}, xc[] = {19, 20, 21, 22, 23, 24, 25};
    static const int ds[] = {2, 3, 4, 5, 6, 7, 19, 20, 21, 22, 23}, dc[] = {8, 9, 10, 11, 12, 13, 14, 15};
    std::vector<std::vector<int>> inX(32), inD(32), inSlot;  // the values given each register, each frame slot
    std::vector<int> hint(f.ins.size(), -1);  // a phi's operand: the phi (in its register, no move)
    for (int b : order)
      for (int ph : phis(b))
        for (int a : f.ins[ph].args) if (int r = R(a); tracked(r) && hint[r] < 0) hint[r] = ph;
    auto fits = [&](const std::vector<int>& holders, int v) {
      for (int u : holders) if (overlap(u, v)) return false;
      return true;
    };
    for (int v : vs) {
      bool num = ty[v] == ir::NUM, crosses = spansCall(v);
      auto& in = num ? inD : inX;
      int got = -1;
      auto take = [&](const int* r, size_t n) { for (size_t i = 0; i < n && got < 0; i++) if (fits(in[r[i]], v)) got = r[i]; };
      // A value live across a call goes in a frame slot, not a callee-saved register: in a recursive function the
      // callee saving and restoring it is slower (fib: 19.5 ms against 11.3), as tier 2 found.
      if (!crosses) {
        if (int h = hint[v]; h >= 0 && (loc[h].k == Loc::X || loc[h].k == Loc::D) && (loc[h].k == Loc::D) == num && fits(in[loc[h].n], v))
          got = loc[h].n;
        num ? take(ds, std::size(ds)) : take(xs, std::size(xs));
        num ? take(dc, std::size(dc)) : take(xc, std::size(xc));
      }
      if (got < 0) {
        int sl = -1;
        for (int i = 0; i < (int)inSlot.size() && sl < 0; i++) if (fits(inSlot[i], v)) sl = i;
        if (sl < 0) sl = (int)inSlot.size(), inSlot.emplace_back();
        inSlot[sl].push_back(v), loc[v] = {Loc::MEM, sl};
        continue;
      }
      in[got].push_back(v), loc[v] = {num ? Loc::D : Loc::X, got};
      if (num && got >= 8 && got <= 15) maxD = std::max(maxD, got - 7);
      if (!num && got >= 19) maxX = std::max(maxX, got - 18);
    }
    spills = (int)inSlot.size();
    tryFrame();
  }

  // ---- 5. emission ----
  int E(u32 i) {
    auto& ln = k.lines;
    if (ln.empty() || ln.back().second != line) ln.push_back({(int)k.c.size(), line});
    k.c.push_back(i);
    return (int)k.c.size() - 1;
  }
  int line = 0;
  void imm(u32 r, uint64_t v) {
    if (v >= QNAN && v <= ABSENT) return (void)E(v == QNAN ? mov(r, 27) : addi(r, 27, u32(v - QNAN)));
    bool first = true;
    for (u32 hw = 0; hw < 4; hw++)
      if (u32 part = (v >> (16 * hw)) & 0xffff) E(first ? movz(r, part, hw) : movk(r, part, hw)), first = false;
    if (first) E(movz(r, 0, 0));
  }
  void dimm(u32 d, uint64_t v) {
    int k8 = fimm8(std::bit_cast<double>(v));
    if (k8 >= 0) E(fmovi(d, k8));
    else if (!v) E(fmovdx(d, 31));
    else imm(16, v), E(fmovdx(d, 16));
  }
  // a value into a register of a class: where it is, or the temporary
  u32 getX(int v, u32 t) {
    if (isConst(v)) return imm(t, v ? f.ins[v].k : 0), t;
    Loc l = loc[v];
    if (l.k == Loc::X) return l.n;
    if (l.k == Loc::D) return E(fmovxd(t, l.n)), t;
    if (l.k == Loc::MEM) return E(ldr(t, SP, slotOff(l.n))), t;
    return t;
  }
  u32 getD(int v, u32 t) {
    if (isConst(v)) return dimm(t, v ? f.ins[v].k : 0), t;
    Loc l = loc[v];
    if (l.k == Loc::D) return l.n;
    if (l.k == Loc::X) return E(fmovdx(t, l.n)), t;
    if (l.k == Loc::MEM) return E(ldrdi(t, SP, slotOff(l.n))), t;
    return t;
  }
  u32 dstX(int v) { return loc[v].k == Loc::X ? loc[v].n : 16; }
  u32 dstD(int v) { return loc[v].k == Loc::D ? loc[v].n : 16; }
  void putX(int v, u32 r) {  // v was computed into x register r
    Loc l = loc[v];
    if (l.k == Loc::X && (u32)l.n != r) E(mov(l.n, r));
    else if (l.k == Loc::D) E(fmovdx(l.n, r));
    else if (l.k == Loc::MEM) E(str(r, SP, slotOff(l.n)));
  }
  void putD(int v, u32 d) {
    Loc l = loc[v];
    if (l.k == Loc::D && (u32)l.n != d) E(fmovdd(l.n, d));
    else if (l.k == Loc::X) E(fmovxd(l.n, d));
    else if (l.k == Loc::MEM) E(strdi(d, SP, slotOff(l.n)));
  }

  // Parallel moves: values into locations, all at once (a cycle goes through x17).
  struct Move { Loc dst; int v; Loc src; };
  void move1(Loc d, Loc s) {
    if (d == s) return;
    if (d.k == Loc::X) {
      if (s.k == Loc::X) E(mov(d.n, s.n));
      else if (s.k == Loc::D) E(fmovxd(d.n, s.n));
      else E(ldr(d.n, SP, slotOff(s.n)));
    } else if (d.k == Loc::D) {
      if (s.k == Loc::X) E(fmovdx(d.n, s.n));
      else if (s.k == Loc::D) E(fmovdd(d.n, s.n));
      else E(ldrdi(d.n, SP, slotOff(s.n)));
    } else {
      if (s.k == Loc::X) E(str(s.n, SP, slotOff(d.n)));
      else if (s.k == Loc::D) E(strdi(s.n, SP, slotOff(d.n)));
      else E(ldr(16, SP, slotOff(s.n))), E(str(16, SP, slotOff(d.n)));
    }
  }
  void moveConst(Loc d, int v) {
    uint64_t bits = v ? f.ins[v].k : 0;
    if (d.k == Loc::X) imm(d.n, bits);
    else if (d.k == Loc::D) dimm(d.n, bits);
    else imm(16, bits), E(str(16, SP, slotOff(d.n)));
  }
  void parallel(std::vector<Move> ms) {
    std::vector<Move> consts;
    for (size_t i = 0; i < ms.size();) {
      Move& m = ms[i];
      if (m.v == 0 || m.dst.k == Loc::NONE) { ms.erase(ms.begin() + i); continue; }
      if (isConst(m.v)) { consts.push_back(m), ms.erase(ms.begin() + i); continue; }
      m.src = loc[m.v];
      if (m.src == m.dst || m.src.k == Loc::NONE) { ms.erase(ms.begin() + i); continue; }
      i++;
    }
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
      Loc t{Loc::X, 17};  // a cycle: park one source
      move1(t, ms[0].src);
      Loc was = ms[0].src;
      for (auto& m : ms) if (m.src == was) m.src = t;
    }
    for (auto& m : consts) moveConst(m.dst, m.v);
  }
  void args(const std::vector<int>& vs) {  // into x0..
    std::vector<Move> ms;
    for (size_t i = 0; i < vs.size(); i++) if (vs[i] >= 0) ms.push_back({{Loc::X, (int)i}, vs[i], {}});
    parallel(ms);
  }
  int here = 0;  // the instruction being emitted's position
  // The scratch registers live across `here` (not x0..x2, which carry operands), stored in the save area: a helper
  // call doesn't make them spill.
  std::vector<Loc> saveLive() {
    std::vector<Loc> live;
    for (size_t v = 1; v < loc.size(); v++)
      if ((loc[v].k == Loc::X || loc[v].k == Loc::D) && liveAt((int)v, here) && (loc[v].k == Loc::D ? loc[v].n < 8 || loc[v].n > 15 : loc[v].n < 19))
        live.push_back(loc[v]);
    for (size_t i = 0; i < live.size(); i++) E(live[i].k == Loc::X ? str(live[i].n, SP, u32(8 * (wslots + i))) : strdi(live[i].n, SP, u32(8 * (wslots + i))));
    return live;
  }
  void restoreLive(const std::vector<Loc>& live) {
    for (size_t i = 0; i < live.size(); i++) E(live[i].k == Loc::X ? ldr(live[i].n, SP, u32(8 * (wslots + i))) : ldrdi(live[i].n, SP, u32(8 * (wslots + i))));
  }
  void call(int h) { E(ldr(16, 28, HOFF(h))), E(blr(16)); }
  void helper(int h) { auto live = saveLive(); call(h), restoreLive(live); }
  void toWindow(int i, int v) {  // window[i] = v
    u32 off = u32(8 * i);
    if (isConst(v)) imm(16, v ? f.ins[v].k : 0), E(str(16, SP, off));
    else if (loc[v].k == Loc::X) E(str(loc[v].n, SP, off));
    else if (loc[v].k == Loc::D) E(strdi(loc[v].n, SP, off));
    else if (loc[v].k == Loc::MEM) E(ldr(16, SP, slotOff(loc[v].n))), E(str(16, SP, off));
  }
  void fromWindow(int n) {  // x0..x7 = window[0..], x8 = the window (read past the 8th)
    if (n > 8) E(addi(8, SP, 0));
    for (int i = 0; i < n && i < 8; i++) E(ldr(i, SP, u32(8 * i)));
  }
  u32 icPage(u32 r, int ic) {  // r = the inline cache's 4 KB page; its offset there
    u32 off = IOFF(ic);
    E(addhi(r, 28, off >> 12));
    return off & 0xfff;
  }
  void isObject(std::vector<int>& miss) { E(mvn(9, 0)), E(tstptr(9)), miss.push_back(E(bcond(NE))), E(andaddr(9, 0)); }
  // window[0..n] (the receiver or callee first) through rt_prep (x4: the inline cache, or 0), then the call; tier
  // 1's callWindow. The registers it uses are free: this is a call, or (a push's slow path) they were saved.
  void callWindow(int n, int sym, bool super, int ic, int64_t superSlot) {
    std::vector<int> miss;
    int have = -1;
    if (sym && !super) {
      u32 lo = icPage(4, ic);
      E(ldr(0, SP, 0)), isObject(miss);
      E(ldrw(10, 9, 4)), E(ldrw(11, 4, lo + 4)), E(cmpw(10, 11)), miss.push_back(E(bcond(NE)));
      E(ldr(9, 4, lo + 8)), have = E(B);
      for (int m : miss) patchHere(m);
      if (lo) E(addi(4, 4, lo));
    } else imm(4, 0);
    E(addi(0, SP, 0)), imm(1, (uint64_t)n), imm(2, (uint64_t)sym);
    if (super) {
      u32 off = GOFF((int)superSlot), base = 28;
      if (off >= 32760) E(addhi(10, 28, off >> 12)), base = 10, off &= 0xfff;
      E(ldr(3, base, off));
    } else imm(3, 0);
    call(H_PREP), E(mov(9, 0));
    if (have >= 0) patchHere(have);
    fromWindow(n + 1), E(blr(9));
  }
  void branchTo(u32 ins, int b) { fix.push_back({E(ins), b}); }

  void emit(int v, int next) {
    Ins& i = f.ins[v];
    line = i.line, here = pos[v];
    bool dead = loc[v].k == Loc::NONE;  // (a pure operation whose result nothing uses)
    switch (i.op) {
      case ir::CONST:
        if (!isConst(v) && loc[v].k != Loc::NONE) moveConst(loc[v], v);  // a hoisted constant
        return;
      case ir::UNDEF: case ir::PARAM: case ir::PHI: return;
      case ir::FBIN: {
        if (dead) return;
        u32 a = getD(i.a, 0), b = getD(i.b, 1), d = dstD(v);
        E(farith(i.sub, d, a, b)), putD(v, d);
        return;
      }
      case ir::FNEG: case ir::FSQRT: {
        if (dead) return;
        u32 a = getD(i.a, 0), d = dstD(v);
        E(i.op == ir::FNEG ? fneg(d, a) : fsqrt(d, a)), putD(v, d);
        return;
      }
      case ir::BIN: {
        if (i.flags == 3 && i.sub >= O_EQ && i.sub <= O_GE) {
          if (dead) return;
          u32 a = getD(i.a, 0), b = getD(i.b, 1), d = dstX(v);
          E(fcmp(a, b)), E(addi(10, 27, 1)), E(cinc(d, 10, CC[i.sub - O_EQ])), putX(v, d);
          return;
        }
        args({i.a, i.b});
        binop(i.sub, i.flags);
        return putX(v, 0);
      }
      case ir::NEG: {
        args({i.a});
        int skip = (E(bicsz(27, 0)), E(bcond(EQ)));
        E(fmovdx(0, 0)), E(fneg(0, 0)), E(fmovxd(0, 0));
        int done = E(B);
        patchHere(skip), E(mov(1, 0)), E(movz(0, 0, 0)), E(movz(2, O_SUB, 0)), helper(H_BINOP), patchHere(done);
        return putX(v, 0);
      }
      case ir::NOT: {
        u32 a = getX(i.a, 9), d = dstX(v);
        E(andnot1(9, a)), E(cmp(9, 27)), E(addi(10, 27, 1)), E(cinc(d, 10, EQ)), putX(v, d);
        return;
      }
      case ir::ADDI: {
        if (i.k >= 4096) no("a large raw add");
        u32 a = getX(i.a, 9), d = dstX(v);
        E(addi(d, a, (u32)i.k)), putX(v, d);
        return;
      }
      case ir::GLOAD: case ir::GSTORE: {
        u32 off = GOFF((int)i.k), base = 28, r = i.op == ir::GSTORE ? getX(i.a, 9) : dstX(v);
        if (off >= 32760) E(addhi(10, 28, off >> 12)), base = 10, off &= 0xfff;
        E(i.op == ir::GSTORE ? str(r, base, off) : ldr(r, base, off));
        if (i.op == ir::GLOAD) putX(v, r);
        return;
      }
      case ir::CALL: case ir::CALLW: case ir::CONSTRUCT:
        if (f.blocks[i.block].cold) {  // live scratch registers saved around it (they don't spill: see intervals())
          for (size_t j = 0; j < i.args.size(); j++) toWindow((int)j, i.args[j]);
          auto live = saveLive();
          if (i.op == ir::CALL) fromWindow((int)i.args.size()), k.rel.push_back({(int)k.c.size(), (void*)(uintptr_t)i.k}), E(BL);
          else if (i.op == ir::CALLW) callWindow((int)i.args.size() - 1, (int)i.k, i.flags & 1, i.ic, i.k2);
          else construct((int)i.args.size() - 1, i.ic);
          restoreLive(live);
          return putX(v, 0);
        }
        if (i.op == ir::CALLW) {
          for (size_t j = 0; j < i.args.size(); j++) toWindow((int)j, i.args[j]);
          callWindow((int)i.args.size() - 1, (int)i.k, i.flags & 1, i.ic, i.k2);
          return putX(v, 0);
        }
        if (i.op == ir::CONSTRUCT) {
          for (size_t j = 0; j < i.args.size(); j++) toWindow((int)j, i.args[j]);
          construct((int)i.args.size() - 1, i.ic);
          return putX(v, 0);
        }
        if (i.args.size() > 8) {
          for (size_t j = 0; j < i.args.size(); j++) toWindow((int)j, i.args[j]);
          fromWindow((int)i.args.size());
        } else args(i.args);
        k.rel.push_back({(int)k.c.size(), (void*)(uintptr_t)i.k}), E(BL);
        return putX(v, 0);
      case ir::COLLECT: {
        for (size_t j = 0; j < i.args.size(); j++) toWindow((int)j, i.args[j]);
        auto live = saveLive();
        if (i.sub == H_CLOSURE) E(addi(2, SP, 0)), imm(1, (uint64_t)i.k), imm(0, (uint64_t)i.k2);  // rt_closure(fn, n, w)
        else E(addi(0, SP, 0)), imm(1, (uint64_t)i.k);
        call(i.sub), restoreLive(live);
        return putX(v, 0);
      }
      case ir::NUMOF: {
        if (dead) return;
        u32 d = dstD(v), a = getD(i.a, d);
        return putD(v, a);
      }
      case ir::VMLOAD: { u32 d = dstX(v); E(i.flags & 2 ? ldrw(d, 28, (u32)i.k) : ldr(d, 28, (u32)i.k)), putX(v, d); return; }
      case ir::VMSTORE: { u32 r = i.a >= 0 ? getX(i.a, 9) : 31; E(i.flags & 2 ? strw(r, 28, (u32)i.k) : str(r, 28, (u32)i.k)); return; }
      case ir::CAPLOAD: {
        if (dead) return;
        E(andaddr(10, getX(i.a, 10)));
        u32 d = dstX(v);
        E(ldr(d, 10, u32(CLO_ENV + 8 * i.k))), putX(v, d);
        return;
      }
      case ir::CAPSTORE: {  // as tier 1's capStore: straight in, unless a transaction is open
        E(andaddr(9, getX(i.a, 9)));
        u32 val = getX(i.b, 11);
        E(ldrw(16, 28, 4));
        int fast = E(cbzw(16));
        E(mov(0, val)), E(mov(1, 9)), E(movz(2, (u32)i.k, 0));
        auto live = saveLive();
        call(H_CAPSET), restoreLive(live);
        int done = E(B);
        patchHere(fast), E(str(val, 9, u32(CLO_ENV + 8 * i.k))), patchHere(done);
        return;
      }
      case ir::FUEL: {  // a step, as tier 1's FUEL (gen_a64.h), with what is live saved around rt_fuel
        E(ldr(16, 28, FOFF)), E(subsi(16, 16, 1)), E(str(16, 28, FOFF));
        int ok = E(bcond(PL));
        helper(H_FUEL), patchHere(ok);
        return;
      }
      case ir::EFFIN: {  // any declared effect the caller may not do raises; then only they, a level deeper
        E(ldr(9, 28, EOFF)), imm(10, (uint64_t)i.k), E(bicsz(10, 9));
        int ok = E(bcond(EQ));
        imm(0, (uint64_t)i.k2), helper(H_EFFECT), patchHere(ok);
        E(ldr(9, 28, EOFF)), imm(10, (uint64_t)i.k);
        E(lsri(11, 9, EFF_LEVEL)), E(addi(11, 11, 1)), E(orrlsl(10, 10, 11, EFF_LEVEL)), E(str(10, 28, EOFF));
        imm(11, (uint64_t)i.k2), E(strw(11, 28, EOFF + 16));
        return putX(v, 9);
      }
      case ir::SLOTS: {
        if (dead) return;
        u32 a = getX(i.a, 9), d = dstX(v);
        E(andaddr(9, a)), E(ldr(d, 9, INST_SLOTS)), putX(v, d);
        return;
      }
      case ir::GETSLOT: {
        if (dead) return;
        u32 s = getX(i.a, 10);
        if (loc[v].k == Loc::D) E(ldrdi(loc[v].n, s, 8 * (u32)i.k));
        else { u32 d = dstX(v); E(ldr(d, s, 8 * (u32)i.k)), putX(v, d); }
        return;
      }
      case ir::SETSLOT: {
        u32 s = getX(i.a, 10);
        if (!isConst(i.b) && loc[i.b].k == Loc::D) E(strdi(loc[i.b].n, s, 8 * (u32)i.k));
        else E(str(getX(i.b, 11), s, 8 * (u32)i.k));
        return;
      }
      case ir::LISTBASE: {
        if (dead) return;
        u32 a = getX(i.a, 9), d = dstX(v);
        E(andaddr(9, a)), E(ldr(d, 9, LIST_V)), putX(v, d);
        return;
      }
      case ir::LISTLEN: {
        if (dead) return;
        u32 a = getX(i.a, 9), d = dstD(v);
        E(andaddr(9, a)), E(ldr(12, 9, LIST_V + 8));
        if (!vecCount) E(ldr(11, 9, LIST_V)), E(sub(12, 12, 11)), E(lsri(12, 12, 3));
        E(ucvtf(d, 12)), putD(v, d);
        return;
      }
      case ir::ELEM: case ir::SETELEM: {
        if (dead && i.op == ir::ELEM) return;
        u32 base = getX(i.a, 10), x = getD(i.b, 16);
        E(fcvtzu(11, x));
        if (i.op == ir::SETELEM) return void(E(strreg(getX(i.args[0], 12), base, 11)));
        u32 d = dstX(v);
        E(ldrreg(d, base, 11)), putX(v, d);
        return;
      }
      case ir::OSRLOAD: {  // (in the entry, after the prologue: the stub before it filled vm->osrBuf)
        if (dead) return;
        u32 j = 8 * u32(std::find(osrVals.begin(), osrVals.end(), v) - osrVals.begin());
        E(addi(9, 28, (OSROFF + 8) & 0xfff)), E(addhi(9, 9, (OSROFF + 8) >> 12));
        if (loc[v].k == Loc::D) E(ldrdi(loc[v].n, 9, j));
        else { u32 d = dstX(v); E(ldr(d, 9, j)), putX(v, d); }
        return;
      }
      case ir::TRYBEGIN: {  // the record, as tier 1's tryBegin (gen_a64.h); a throw resumes at the landing
        u32 off = recOff((int)i.k);
        E(addi(9, SP, off & 0xfff));
        if (off >> 12) E(addhi(9, 9, off >> 12));
        E(ldr(10, 28, VM_HANDLER)), E(str(10, 9, 0)), E(addi(10, SP, 0)), E(str(10, 9, 8));
        E(str(29, 9, 16)), E(str(26, 9, 24)), E(ldrw(10, 28, 4)), E(str(10, 9, 40));
        for (u32 w = 0; w < 4; w++) E(ldr(10, 28, EOFF + 8 * w)), E(str(10, 9, 48 + 8 * w));
        fix.push_back({E(ADR | 10), (int)i.k2});
        E(str(10, 9, 32)), E(str(9, 28, VM_HANDLER));
        return;
      }
      case ir::TRYEND: E(ldr(9, SP, recOff((int)i.k))), E(str(9, 28, VM_HANDLER)); return;
      case ir::INVENTER: {  // rt_inventer(self, the record)
        auto live = saveLive();
        args({i.a});
        u32 off = slotOff(invBase + 2 * invAt.at(i.k));
        E(addi(1, SP, off & 0xfff));
        if (off >> 12) E(addhi(1, 1, off >> 12));
        call(H_INVENTER), restoreLive(live);
        return putX(v, 0);
      }
      case ir::INVLEAVE: E(ldr(9, SP, slotOff(invBase + 2 * invAt.at(i.k)))), E(str(9, 28, EOFF + 24)); return;
      case ir::TSTORE: E(str(getX(i.a, 9), SP, copyOff(i.k))); return;
      case ir::TLOAD: { if (dead) return; u32 d = dstX(v); E(ldr(d, SP, copyOff(i.k))), putX(v, d); return; }
      case ir::CAUGHT: if (!dead) putX(v, 0); return;
      case ir::FIELD: field(i); return putX(v, 0);
      case ir::INDEX: index(i); return putX(v, 0);
      case ir::LISTPUSH: listPush(i); return putX(v, 0);
      case ir::TYPECHK: {
        args({i.a});
        int skip = i.flags & 1 ? (E(bicsz(27, 0)), E(bcond(NE))) : -1;
        auto live = saveLive();
        imm(1, (uint64_t)i.k), imm(2, (uint64_t)i.k2), call(H_TYPECHK), restoreLive(live);
        if (skip >= 0) patchHere(skip);
        return;
      }
      case ir::HELPER: {  // (saved first: its arguments may go to registers that hold live values)
        auto live = saveLive();
        args(i.args), call(i.sub), restoreLive(live);
        return putX(v, 0);
      }
      case ir::POLL:
      {
        E(ldrw(16, 28, 0));
        int skip = E(cbzw(16));
        helper(H_POLL), patchHere(skip);
        return;
      }
      case ir::JMP:
        phiMoves(i.block, i.block == -1 ? -1 : f.blocks[i.block].succ[0]);
        if (f.blocks[i.block].succ[0] != next) branchTo(B, f.blocks[i.block].succ[0]);
        return;
      case ir::RET:
        args({i.a}), epilogue();
        return;
      case ir::BRANCH: return branch(i, next);
    }
  }
  // C(args): tier 1's constructCall. On an inline cache hit the instance is allocated here (see gen_a64.h).
  void construct(int n, int ic) {
    std::vector<int> miss;
    u32 lo = icPage(4, ic);
    E(ldr(0, SP, 0)), E(ldr(9, 4, lo)), E(cmp(0, 9)), miss.push_back(E(bcond(NE)));
    E(andaddr(9, 0)), E(addi(17, 9, CLS_IHDR)), E(ldar(17, 17));
    E(ldr(10, 9, CLS_IRUN));
    E(addxw(11, 28, 10)), E(ldp_off(12, 13, 11, 0));
    E(addlsr(14, 12, 10, 32)), E(cmp(14, 13)), miss.push_back(E(bcond(HI)));
    E(str(14, 11, 0)), E(addi(15, 12, 24));
    E(str(17, 12, 0)), E(stp_off(9, 15, 12, 8)), E(addi(16, 27, 4));
    int fill = (int)k.c.size();
    E(strpost(16, 15, 8)), E(cmp(15, 14)), patchTo(E(bcond(LO)), fill);
    E(orrptr(0, 12)), E(str(0, SP, 0)), E(ldr(9, 4, lo + 8));
    int have = E(B);
    for (int m : miss) patchHere(m);
    if (lo) E(addi(4, 4, lo));
    E(addi(0, SP, 0)), imm(1, (uint64_t)n), imm(2, 0), imm(3, 0), call(H_PREP), E(mov(9, 0));
    patchHere(have);
    fromWindow(n + 1), E(blr(9));
  }
  // x0 = the object (x2 = the value to store): tier 1's field, the inline cache's page in x17
  void field(Ins& i) {
    bool set = i.sub;
    args({i.a, -1, set ? i.b : -1});
    std::vector<int> miss;
    u32 lo = icPage(17, i.ic);
    isObject(miss);
    E(ldr(10, 9, 0)), E(ldr(11, 17, lo)), E(cmp(10, 11)), miss.push_back(E(bcond(NE)));
    E(ldr(11, 17, lo + 8)), E(ldr(10, 9, INST_SLOTS));
    if (set) {
      E(tbz32(11, 4)), E(mvn(12, 2)), E(tstq(12)), miss.push_back(E(bcond(EQ)));
      E(tbz33(11, 2)), E(str(0, 28, EOFF + 32));
      E(strregw(2, 10, 11)), E(mov(0, 2));
    } else E(ldrreg(10, 10, 11)), E(addi(12, 27, 4)), E(cmp(10, 12)), miss.push_back(E(bcond(EQ))), E(mov(0, 10));
    int done = E(B);
    for (int m : miss) patchHere(m);
    auto live = saveLive();
    E(addi(set ? 3 : 2, 17, lo)), imm(1, (uint64_t)i.k), call(set ? H_SETF : H_GETF), restoreLive(live);
    patchHere(done);
  }
  // x0[x1] (= x2): tier 1's index, with x16 and x17 for its x13 and x14
  void index(Ins& i) {
    bool set = i.sub;
    args({i.a, i.b, set ? i.args[0] : -1});
    std::vector<int> miss;
    isObject(miss);
    E(set ? ldrh(10, 9) : ldrb(10, 9)), E(cmpwi(10, (u32)K::List));
    int notList = E(bcond(NE));
    if (set) E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), miss.push_back(E(bcond(NE)));
    E(fmovdx(16, 1)), E(fcmpz(16)), miss.push_back(E(bcond(LT)));
    E(ldr(11, 9, LIST_V)), E(ldr(12, 9, LIST_V + 8));
    if (!vecCount) E(sub(12, 12, 11)), E(lsri(12, 12, 3));
    E(ucvtf(17, 12));
    E(fcmp(16, 17)), miss.push_back(E(bcond(PL)));
    E(fcvtzu(10, 16));
    if (set) E(strreg(2, 11, 10)), E(mov(0, 2));
    else E(ldrreg(0, 11, 10));
    int done = E(B);
    patchHere(notList);
    E(cmpwi(10, (u32)K::Buf)), miss.push_back(E(bcond(NE)));
    if (set) E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), miss.push_back(E(bcond(NE)));
    if (set) E(mvn(12, 2)), E(tstq(12)), miss.push_back(E(bcond(EQ)));
    E(fmovdx(16, 1)), E(fcmpz(16)), miss.push_back(E(bcond(LT)));
    E(ldr(12, 9, BUF_N)), E(ucvtf(17, 12)), E(fcmp(16, 17)), miss.push_back(E(bcond(PL)));
    E(fcvtzu(10, 16)), E(ldr(11, 9, BUF_P)), E(ldrbo(12, 9, BUF_ET));
    if (set) E(fmovdx(18, 2));
    std::vector<int> typeMiss, typeDone;
    for (char et : {'d', 'f', 'i', 'b', 'u'}) {
      E(cmpwi(12, (u32)et));
      int next = E(bcond(NE));
      switch (et) {
        case 'd':
          if (set) E(strreg(2, 11, 10)), E(mov(0, 2));
          else E(ldrreg(0, 11, 10));
          break;
        case 'f':
          if (set) E(fcvtsd(18, 18)), E(strsreg(18, 11, 10)), E(mov(0, 2));
          else E(ldrsreg(16, 11, 10)), E(fcvtds(16, 16)), E(fcmp(16, 16)), typeMiss.push_back(E(bcond(VS))), E(fmovxd(0, 16));
          break;
        case 'i': case 'b':
          if (set) {
            E(fcvtzs(16, 18));
            if (et == 'i') E(cmpsxtw(16, 16)), typeMiss.push_back(E(bcond(NE)));
            else E(cmpi(16, 255)), typeMiss.push_back(E(bcond(HI)));
            E(scvtf(17, 16)), E(fcmp(18, 17)), typeMiss.push_back(E(bcond(NE)));
            E(et == 'i' ? strwreg(16, 11, 10) : strbreg(16, 11, 10)), E(mov(0, 2));
          } else E(et == 'i' ? ldrswreg(16, 11, 10) : ldrbreg(16, 11, 10)), E(scvtf(17, 16)), E(fmovxd(0, 17));
          break;
        case 'u':
          if (set) {
            E(fcvtzu(16, 18)), E(lsri(17, 16, 32)), E(cmpi(17, 0)), typeMiss.push_back(E(bcond(NE)));
            E(ucvtf(17, 16)), E(fcmp(18, 17)), typeMiss.push_back(E(bcond(NE)));
            E(strwreg(16, 11, 10)), E(mov(0, 2));
          } else E(ldrwreg(16, 11, 10)), E(ucvtf(17, 16)), E(fmovxd(0, 17));
          break;
      }
      typeDone.push_back(E(B));
      patchHere(next);
    }
    for (int m : miss) patchHere(m);
    for (int m : typeMiss) patchHere(m);
    helper(set ? H_SETI : H_GETI), patchHere(done);
    for (int d : typeDone) patchHere(d);
  }
  // x.push(v): appended inline to an untyped list with room, outside a transaction; else the method
  void listPush(Ins& i) {
    args({i.b, i.a});
    std::vector<int> miss;
    E(mvn(9, 1)), E(tstptr(9)), miss.push_back(E(bcond(NE))), E(andaddr(9, 1));
    E(ldrh(10, 9)), E(cmpwi(10, (u32)K::List)), miss.push_back(E(bcond(NE)));
    E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), miss.push_back(E(bcond(NE)));
    E(ldr(11, 9, LIST_V + 8)), E(ldr(12, 9, LIST_V + 16)), E(cmp(11, 12)), miss.push_back(E(bcond(HS)));
    if (vecCount) E(ldr(12, 9, LIST_V)), E(strreg(0, 12, 11)), E(addi(11, 11, 1));
    else E(strpost(0, 11, 8));
    E(str(11, 9, LIST_V + 8)), E(mov(0, 1));
    int done = E(B);
    for (int m : miss) patchHere(m);
    auto live = saveLive();
    E(str(1, SP, 0)), E(str(0, SP, 8)), callWindow(1, S_push, false, i.ic, 0), restoreLive(live);
    patchHere(done);
  }
  void patchHere(int at) { patchTo(at, (int)k.c.size()); }
  void patchTo(int at, int to) {
    u32& c = k.c[at];
    u32 d = u32(to - at);
    c |= (c >> 26) == 5 ? d & 0x3ffffff : (d & 0x7ffff) << 5;
  }
  // x0 op x1 into x0, as tier 1's binop: inline when both are numbers, else rt_binop
  void binop(int op, int known) {
    if (op >= O_BAND || op == O_MOD) return (void)(E(movz(2, op, 0)), helper(H_BINOP));
    std::vector<int> slow;
    for (u32 r = 0; r < 2; r++) if (!(known >> r & 1)) E(bicsz(27, r)), slow.push_back(E(bcond(EQ)));
    E(fmovdx(0, 0)), E(fmovdx(1, 1));
    if (op <= O_DIV) E(farith(op, 0, 0, 1)), E(fmovxd(0, 0));
    else E(fcmp(0, 1)), E(addi(10, 27, 1)), E(cinc(0, 10, CC[op - O_EQ]));
    if (slow.empty()) return;
    int done = E(B);
    for (int s : slow) patchHere(s);
    E(movz(2, op, 0)), helper(H_BINOP), patchHere(done);
  }
  void branch(Ins& i, int next) {
    int t = f.blocks[i.block].succ[0], fl = f.blocks[i.block].succ[1];
    u32 cc;
    switch (i.sub) {
      case ir::C_CMP:
        if (i.flags == 3) { u32 a = getD(i.a, 0), b = getD(i.b, 1); E(fcmp(a, b)), cc = CC[i.k - O_EQ]; break; }
        {  // tier 1's compareCond: inline when both are numbers, else rt_binop and a truth test
          args({i.a, i.b});
          std::vector<int> slow;
          for (u32 r = 0; r < 2; r++) if (!(i.flags >> r & 1)) E(bicsz(27, r)), slow.push_back(E(bcond(EQ)));
          E(fmovdx(0, 0)), E(fmovdx(1, 1)), E(fcmp(0, 1)), branchTo(bcond(CC[i.k - O_EQ] ^ 1), fl), branchTo(B, t);
          for (int s : slow) patchHere(s);
          E(movz(2, (u32)i.k, 0)), helper(H_BINOP), E(andnot1(9, 0)), E(cmp(9, 27)), cc = NE;
        }
        break;
      case ir::C_TRUTHY: { u32 a = getX(i.a, 9); E(andnot1(9, a)), E(cmp(9, 27)), cc = NE; break; }
      case ir::C_NONNIL: { u32 a = getX(i.a, 9); E(cmp(a, 27)), cc = NE; break; }
      case ir::C_ISNUM: { u32 a = getX(i.a, 9); E(bicsz(27, a)), cc = NE; break; }
      case ir::C_NEBITS: { u32 a = getX(i.a, 9); imm(10, (uint64_t)i.k), E(cmp(a, 10)), cc = NE; break; }
      case ir::C_NONZERO: { u32 a = getX(i.a, 9); E(cmpi(a, 0)), cc = NE; break; }
      case ir::C_HDR: {
        u32 a = getX(i.a, 12);
        E(mvn(9, a)), E(tstptr(9)), branchTo(bcond(NE), fl), E(andaddr(9, a)), E(ldr(10, 9, 0));
        u32 h = getX(i.b, 11);
        E(cmp(10, h)), cc = EQ;
        break;
      }
      case ir::C_NOTXN: E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), cc = EQ; break;
      case ir::C_KIND: {
        u32 a = getX(i.a, 12);
        E(mvn(9, a)), E(tstptr(9)), branchTo(bcond(NE), fl), E(andaddr(9, a));
        E(i.flags & 1 ? ldrh(10, 9) : ldrb(10, 9)), E(cmpwi(10, (u32)i.k)), cc = EQ;
        break;
      }
      case ir::C_INBOUNDS: {
        u32 x = getD(i.a, 16), n = getD(i.b, 17);
        E(fcmpz(x)), branchTo(bcond(LT), fl), E(fcmp(x, n)), cc = MI;  // (unordered: neither)
        break;
      }
      case ir::C_ENTRY: if (t != next) branchTo(B, t); return;
      case ir::C_EPOCH:  // (no way to pass 2: nothing to check)
        if (fl < 0) { if (t != next) branchTo(B, t); return; }
        imm(10, (uint64_t)&pollEpoch), E(ldrw(10, 10, 0)), imm(11, (uint64_t)(u32)i.k), E(cmpw(10, 11)), cc = EQ;
        break;
      case ir::C_POLL: {  // the safepoint, then (if it ran) whether it ran code
        E(ldrw(16, 28, 0)), branchTo(cbzw(16), t);
        helper(H_POLL);
        if (fl < 0) { if (t != next) branchTo(B, t); return; }
        imm(10, (uint64_t)&pollEpoch), E(ldrw(10, 10, 0)), imm(11, (uint64_t)(u32)i.k), E(cmpw(10, 11)), cc = EQ;
        break;
      }
      default: no("a condition");
    }
    if (t == next) branchTo(bcond(cc ^ 1), fl);
    else if (fl == next) branchTo(bcond(cc), t);
    else branchTo(bcond(cc), t), branchTo(B, fl);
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
  int frame() { return (((wslots + NSAVE + spills) * 8 + 15) & ~15) + 16 * ((maxX + 1) / 2 + (maxD + 1) / 2); }
  void epilogue() {
    int pairs = (maxX + 1) / 2, fpairs = (maxD + 1) / 2;
    for (int i = 0; i < pairs; i++) E(ldp_off(19 + 2 * i, 20 + 2 * i, 29, -16 * (i + 1)));
    for (int i = 0; i < fpairs; i++) E(ldpd(8 + 2 * i, 9 + 2 * i, 29, -16 * (pairs + i + 1)));
    E(addi(SP, 29, 0)), E(ldp_post(29, 30)), E(RET);
  }
  // OSR's stub, ahead of the prologue, run in place of the rest of a tier-1 frame's loop safepoint (gen_a64.h
  // loopBack): what the entry reads (OSRLOAD) from tier 1's homes and frame slots to vm->osrBuf, then tier 1's
  // caller's registers back, and its frame gone. The prologue then makes this code's frame in its place.
  std::vector<int> osrVals;
  void osrStub() {
    for (int v : f.blocks[0].code) if (f.ins[v].op == ir::OSRLOAD && f.fwd[v] < 0) osrVals.push_back(v);
    if (osrVals.size() > OSRMAX) no("OSR: too many values live at the loop's top");
    E(addi(16, 28, OSROFF & 0xfff)), E(addhi(16, 16, OSROFF >> 12)), E(str(31, 16, 0));  // vm->osr = 0: taken
    for (size_t j = 0; j < osrVals.size(); j++) {
      int var = (int)f.ins[osrVals[j]].k;
      u32 at = u32(8 + 8 * j);
      if (var >= 1000) E(ldr(17, SP, 8 * u32(var - 1000))), E(str(17, 16, at));
      else if (var >= 200) E(strdi(u32(var - 200), 16, at));
      else E(str((u32)var, 16, at));
    }
    for (int i = 0; i < f.osrPairs; i++) E(ldp_off(19 + 2 * i, 20 + 2 * i, 29, -16 * (i + 1)));
    for (int i = 0; i < f.osrFpairs; i++) E(ldpd(8 + 2 * i, 9 + 2 * i, 29, -16 * (f.osrPairs + i + 1)));
    E(addi(SP, 29, 0)), E(ldp_post(29, 30));
  }
  // try: each record's ten words (as tier 1's), then each location's copy for the landings (TSTORE, TLOAD), in the frame
  int tryBase = 0, copyBase = 0, invBase = 0;
  std::map<int64_t, int> copyAt;  // location -> its copy's index past copyBase
  std::map<int64_t, int> invAt;   // an invariant record (tier 1's slot) -> its two words' index past invBase, over 2
  bool anyTry = false;
  void tryFrame() {
    int n = 0;
    for (int b : order)
      for (int v : f.blocks[b].code) {
        Ins& i = f.ins[v];
        if (f.fwd[v] >= 0) continue;
        if (i.op == ir::TRYBEGIN || i.op == ir::TRYEND) n = std::max(n, (int)i.k + 1), anyTry |= i.op == ir::TRYBEGIN;
        if (i.op == ir::TSTORE || i.op == ir::TLOAD) copyAt.try_emplace(i.k, (int)copyAt.size());
        if (i.op == ir::INVENTER || i.op == ir::INVLEAVE) invAt.try_emplace(i.k, (int)invAt.size());
      }
    tryBase = spills, copyBase = spills + 10 * n, invBase = copyBase + (int)copyAt.size(), spills = invBase + 2 * (int)invAt.size();
    if (anyTry) maxX = 7, maxD = 8;  // a throw leaves callee-saved registers as the code it left had them: all saved
  }
  u32 recOff(int k) { return slotOff(tryBase + 10 * k); }
  u32 copyOff(int64_t var) { return slotOff(copyBase + copyAt.at(var)); }
  void prologue() {
    for (u32 g : f.guard) E(bicsz(27, g)), deopts.push_back(E(bcond(EQ)));
    int bytes = frame(), pairs = (maxX + 1) / 2, fpairs = (maxD + 1) / 2;
    if (bytes >= (1 << 24)) no("a frame that large");
    E(stp_pre(29, 30)), E(addi(29, SP, 0));
    if (bytes & 0xfff) E(subi(SP, SP, bytes & 0xfff));
    if (bytes >> 12) E(subhi(SP, SP, bytes >> 12));
    for (int i = 0; i < pairs; i++) E(stp_off(19 + 2 * i, 20 + 2 * i, 29, -16 * (i + 1)));
    for (int i = 0; i < fpairs; i++) E(stpd(8 + 2 * i, 9 + 2 * i, 29, -16 * (pairs + i + 1)));
    if (anyCall) E(cmpsp(26)), E(bcond(HS) | 3 << 5), call(H_STACK);
    std::vector<Move> ms;  // the arguments, from x0..x7 (and the window) into their places
    std::vector<std::pair<int, int>> window;
    for (int v : f.blocks[0].code)
      if (f.ins[v].op == ir::PARAM && loc[v].k != Loc::NONE) {
        if (f.ins[v].k < 8) ms.push_back({loc[v], -1, {Loc::X, (int)f.ins[v].k}});
        else window.push_back({v, (int)f.ins[v].k});
      }
    paramMoves(ms);  // then the window's (x8 is never allocated; its destinations may be x3..x7)
    for (auto& [v, n] : window) E(ldr(16, 8, 8 * n)), putX(v, 16);
    if (anyTry) for (auto& [var, j] : copyAt) E(str(31, SP, slotOff(copyBase + j)));  // (a copy not made yet: 0)
  }
  void paramMoves(std::vector<Move> ms) {  // like parallel(), with sources given as locations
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
      Loc t{Loc::X, 17}, was = ms[0].src;
      move1(t, was);
      for (auto& m : ms) if (m.src == was) m.src = t;
    }
  }

  void dump() {
    static const char* names[] = {"undef", "const", "param", "phi", "fbin", "fneg", "fsqrt", "bin", "neg", "not", "addi", "gload", "gstore", "call", "helper", "poll",
                                  "field", "index", "callw", "construct", "listpush", "typechk", "collect", "numof", "vmload", "vmstore", "slots", "getslot", "setslot", "listbase", "listlen", "elem", "setelem", "osrload", "trybegin", "tryend", "tstore", "tload", "caught", "fuel", "capload", "capstore", "effin", "inventer", "invleave", "jmp", "branch", "ret"};
    for (int b : order) {
      fprintf(stderr, "b%d [%d..%d] preds", b, bstart[b], bend[b]);
      for (int p : f.blocks[b].preds) fprintf(stderr, " b%d", p);
      fprintf(stderr, " succ b%d b%d\n", f.blocks[b].succ[0], f.blocks[b].succ[1]);
      for (int v : f.blocks[b].code) {
        if (f.fwd[v] >= 0) continue;
        Ins& i = f.ins[v];
        fprintf(stderr, "  v%d = %s.%d a=v%d b=v%d k=%lld args", v, names[i.op], i.sub, i.a, i.b, (long long)i.k);
        for (int a : i.args) fprintf(stderr, " v%d", a);
        fprintf(stderr, "  %s [%d,%d] loc %d:%d\n", ty[v] == ir::NUM ? "num" : "any", from[v], to[v], (int)loc[v].k, loc[v].n);
      }
    }
  }
  void sameConsts() {  // one value per constant (they're made at each use, or hoisted to the entry: either dominates)
    std::map<std::pair<int64_t, int>, int> first;
    for (int v = 1; v < (int)f.ins.size(); v++)
      if (f.ins[v].op == ir::CONST && f.fwd[v] < 0)
        if (auto [it, fresh] = first.try_emplace({f.ins[v].k, f.ins[v].ty}, v); !fresh) f.fwd[v] = it->second;
  }
  void prune() {  // edges from blocks nothing reaches go, and their phi arguments (OSR: the code before the loop)
    for (size_t b = 0; b < f.blocks.size(); b++) {
      if (!reachable[b]) { f.blocks[b].succ[0] = f.blocks[b].succ[1] = -1; continue; }
      auto& ps = f.blocks[b].preds;
      for (int k = (int)ps.size(); k-- > 0;) {
        if (reachable[ps[k]]) continue;
        for (int v : f.blocks[b].code)
          if (f.ins[v].op == ir::PHI && k < (int)f.ins[v].args.size()) f.ins[v].args.erase(f.ins[v].args.begin() + k);
        ps.erase(ps.begin() + k);
      }
      for (int v : f.blocks[b].code)  // a phi left with one value is that value (split() expects phis only where edges meet)
        if (f.ins[v].op == ir::PHI && f.fwd[v] < 0 && !f.ins[v].args.empty() &&
            std::all_of(f.ins[v].args.begin(), f.ins[v].args.end(), [&](int a) { return R(a) == R(f.ins[v].args[0]) && R(a) != v; }))
          f.fwd[v] = R(f.ins[v].args[0]);
    }
    resolve();
  }
  Code run() {
    if (!f.inlined)  // the checks after calls guard inlined code alone
      for (size_t b = 0; b < f.blocks.size(); b++)
        if (!f.blocks[b].code.empty()) {
          Ins& t = f.ins[f.blocks[b].code.back()];
          if (t.op == ir::BRANCH && t.sub == ir::C_EPOCH) fold((int)b, 0);
        }
    sameConsts(), resolve(), reach(), prune(), speculated();
    for (int round = 0; round < 4 && !getenv("FUT_OPT_NOHOIST"); round++) {
      bool g = hoistGuards();
      if (g) speculated();
      bool l = hoistLoads();
      if (l) speculated();
      if (!g && !l) break;
    }
    split(), layout(), types(), hoistConsts(), windows(), intervals(), allocate();
    if (getenv("FUT_OPT_IR")) dump();
    line = f.ins.size() > 1 ? f.ins[1].line : 0;
    if (f.osrBlock >= 0) osrStub();
    prologue();
    std::vector<int> start(f.blocks.size(), -1);
    for (size_t oi = 0; oi < order.size(); oi++) {
      int b = order[oi], next = oi + 1 < order.size() ? order[oi + 1] : -1;
      start[b] = (int)k.c.size();
      for (int v : f.blocks[b].code) if (f.fwd[v] < 0) emit(v, next);
    }
    for (auto [i, b] : fix) patchTo(i, start[b]);
    if (!f.guard.empty()) {  // the deopt branch (to the tier-1 body) goes last; tier2() fills in its target
      for (int d : deopts) patchTo(d, (int)k.c.size());
      k.c.push_back(B);
    }
    return std::move(k);
  }
};
}  // namespace lower

inline Code lowerA64(ir::Func& f) { return lower::Lower(f).run(); }
