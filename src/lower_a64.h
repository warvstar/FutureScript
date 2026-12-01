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
#include "opt_passes.h"
#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <tuple>

namespace lower {
using namespace a64;
using ir::Ins;
constexpr u32 ldrdi(u32 t, u32 n, u32 off) { return 0xfd400000 | (off / 8) << 10 | n << 5 | t; }  // ldr d, [n, #off]
constexpr u32 strdi(u32 t, u32 n, u32 off) { return 0xfd000000 | (off / 8) << 10 | n << 5 | t; }
constexpr u32 fsqrt(u32 d, u32 n) { return 0x1e61c000 | n << 5 | d; }
constexpr u32 ldrsi(u32 t, u32 n, u32 off) { return 0xbd400000 | (off / 4) << 10 | n << 5 | t; }  // ldr s, [n, #off]
constexpr u32 strsi(u32 t, u32 n, u32 off) { return 0xbd000000 | (off / 4) << 10 | n << 5 | t; }  // str s, [n, #off]
constexpr u32 ldrhi(u32 t, u32 n, u32 off) { return 0x79400000 | (off / 2) << 10 | n << 5 | t; }  // ldrh w, [n, #off]
constexpr u32 fcvtds(u32 d, u32 n) { return 0x1e22c000 | n << 5 | d; }  // d = (double) s
constexpr u32 fcvtsd(u32 d, u32 n) { return 0x1e624000 | n << 5 | d; }  // s = (float) d, to nearest
static_assert(offsetof(Buf, gone) == offsetof(Buf, et) + 1 && offsetof(Buf, et) % 2 == 0);
constexpr u32 CC[] = {EQ, NE, MI, LS, GT, GE};  // O_EQ..O_GE after fcmp (false when unordered), as gen_a64.h
inline int fimm8(double v) {
  uint64_t b = std::bit_cast<uint64_t>(v), e = b >> 52 & 0x7ff;
  if ((b & 0xffffffffffff) || e < 0x3fc || e > 0x403) return -1;
  return int((b >> 63) << 7 | uint64_t(e < 0x400) << 6 | (e & 3) << 4 | (b >> 48 & 15));
}
struct Loc { enum K : uint8_t { NONE, X, D, MEM } k = NONE; int n = 0; bool operator==(const Loc&) const = default; };

struct Lower : Passes {
  Code k;
  std::vector<Loc> loc;
  std::vector<int> from, to;        // each value's interval (-1: none)
  std::vector<int> pos, bstart, bend;
  // The frame, from sp up: the argument window (wslots), the save area (scratch registers live across a helper),
  // the spill slots, then the callee-saved registers below x29.
  int spills = 0, maxX = 0, maxD = 0;  // frame slots for spills; callee-saved x19.. and d8.. used
  int wslots = 0;
  static constexpr int NSAVE = 27;     // x3..x7, x13..x15, d2..d7, d19..d31
  u32 slotOff(int n) const { return u32(8 * (wslots + NSAVE + n)); }
  bool anyCall = false;
  std::vector<std::pair<int, int>> fix;  // (instruction, block) branches to patch
  std::vector<int> deopts;               // guard branches to the deopt jump

  explicit Lower(ir::Func& fn) : Passes(fn) { numSlots = !::optSwitch("FUT_OPT_NONUMSLOTS"), carryEnds = true; }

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
           o != ir::TRYBEGIN && o != ir::TRYEND && o != ir::TSTORE && o != ir::FUEL && o != ir::CAPSTORE && o != ir::INVLEAVE && o != ir::REENTER;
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
    size_t nw = (n + 63) / 64;  // (sets of values as words: a big fn has 30000 values and 2000 blocks)
    using Set = std::vector<uint64_t>;
    auto has = [](const Set& x, size_t v) { return (x[v >> 6] >> (v & 63)) & 1; };
    auto on = [](Set& x, size_t v) { x[v >> 6] |= 1ull << (v & 63); };
    auto off = [](Set& x, size_t v) { x[v >> 6] &= ~(1ull << (v & 63)); };
    std::vector<Set> in(f.blocks.size(), Set(nw)), out = in;
    for (bool again = true; again;) {
      again = false;
      for (int oi = (int)order.size() - 1; oi >= 0; oi--) {
        int b = order[oi];
        Set live(nw);
        for (int s : f.blocks[b].succ) {  // what each successor takes in, less its phis, and their values from here
          if (s < 0) continue;
          Set takes = in[s];
          int idx = int(std::find(f.blocks[s].preds.begin(), f.blocks[s].preds.end(), b) - f.blocks[s].preds.begin());
          auto ps = phis(s);
          for (int ph : ps) off(takes, ph);  // (all first: a phi may be another's value, as when two swap)
          for (int ph : ps)
            if (int a = R(f.ins[ph].args[idx]); tracked(a)) on(takes, a);
          for (size_t w = 0; w < nw; w++) live[w] |= takes[w];
        }
        if (live != out[b]) out[b] = live, again = true;
        auto& code = f.blocks[b].code;
        for (int i = (int)code.size() - 1; i >= 0; i--) {
          int v = code[i];
          if (f.fwd[v] >= 0) continue;
          off(live, v);
          uses(f.ins[v], [&](int a) { if (tracked(a)) on(live, a); });
        }
        if (live != in[b]) in[b] = live, again = true;
      }
    }
    // Each value's live ranges, block by block (lifetime holes: a loop's phi and the value it takes next can share
    // a register although the phi is used after the loop).
    rng.assign(n, {});
    std::vector<int> last(n, -1);
    std::vector<int> here;  // a block's values: those live into it, and those it makes
    std::vector<std::vector<int>> made(f.blocks.size());
    for (size_t v = 1; v < n; v++) if (pos[v] >= 0 && f.ins[v].block >= 0 && (size_t)f.ins[v].block < made.size()) made[f.ins[v].block].push_back((int)v);
    for (int b : order) {
      for (int v : f.blocks[b].code)
        if (f.fwd[v] < 0) uses(f.ins[v], [&](int a) { if (tracked(a)) last[a] = pos[v]; });
      here.clear();
      for (size_t w = 0; w < nw; w++)
        for (uint64_t bits = in[b][w]; bits; bits &= bits - 1) here.push_back(int(w * 64 + __builtin_ctzll(bits)));
      for (int v : made[b]) if (!has(in[b], v)) here.push_back(v);
      for (int v : here) {
        if (!tracked(v)) continue;
        bool li = has(in[b], v), lo = has(out[b], v);
        int s = li ? bstart[b] : f.ins[v].op == ir::PARAM ? 0 : pos[v];
        int e = lo ? bend[b] + 1 : std::max(s, f.ins[v].block == b || li ? last[v] : s);
        if (last[v] < s && !lo) e = s;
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
        if (!m.empty() && x.first <= m.back().second + 1) m.back().second = std::max(m.back().second, x.second);  // (+1: one block's end and the next's start, nothing between)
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
  std::vector<char> loops() {  // the blocks in a loop: back-edges by a depth-first walk, each loop's blocks back from them
    size_t n = f.blocks.size();
    std::vector<char> state(n, 0), in(n, 0);
    std::vector<std::pair<int, int>> stack{{0, 0}}, back;
    state[0] = 1;
    while (!stack.empty()) {
      auto& [b, i] = stack.back();
      if (i == 2) { state[b] = 2, stack.pop_back(); continue; }
      int s2 = f.blocks[b].succ[i++];
      if (s2 < 0 || at[s2] < 0) continue;
      if (state[s2] == 1) back.push_back({b, s2});
      else if (!state[s2]) state[s2] = 1, stack.push_back({s2, 0});
    }
    for (auto [l, h] : back) {
      std::vector<int> work{l};
      std::vector<char> seen(n, 0);
      seen[h] = 1, in[h] = 1;
      while (!work.empty()) {
        int x = work.back();
        work.pop_back();
        if (seen[x]) continue;
        seen[x] = 1, in[x] = 1;
        for (int p : f.blocks[x].preds) if (p >= 0 && at[p] >= 0 && !seen[p]) work.push_back(p);
      }
    }
    return in;
  }
  void hoistConsts() {
    if (!f.landings.empty()) return;  // (a landing has nothing in registers: a constant there is made where it's used)
    std::vector<char> loopy = loops();
    std::vector<int> hoist;
    for (int b : order) {
      if (!loopy[b] || f.blocks[b].cold) continue;
      for (int v : f.blocks[b].code)
        if (f.fwd[v] < 0) {
          auto use = [&](int a) {
            if (a > 0 && f.ins[a].op == ir::CONST && !(f.ins[a].flags & 1) && (f.ins[a].ty == ir::NUM || !cheapConst((uint64_t)f.ins[a].k, false)))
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
    static const int ds[] = {2, 3, 4, 5, 6, 7, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31}, dc[] = {8, 9, 10, 11, 12, 13, 14, 15};
    std::vector<std::vector<int>> inX(32), inD(32), inSlot;  // the values given each register, each frame slot
    std::vector<int> hint(f.ins.size(), -1);  // a phi's operand: the phi (in its register, no move)
    for (int b : order)
      for (int ph : phis(b))
        for (int a : f.ins[ph].args) if (int r = R(a); tracked(r) && hint[r] < 0) hint[r] = ph;
    // (values come in the order they start: a holder that ended before v starts ends before every later one, so it
    // goes, and each list keeps only what may still overlap; else this is quadratic, 1.6 s for a 190-line fn)
    // (copies() reads the lists whole: act[k] are list k's holders that may still overlap; k: x registers, then d
    // registers from 32, then frame slots from 64)
    std::vector<std::vector<int>> act;
    std::vector<size_t> seen;
    auto fits = [&](const std::vector<int>& holders, int k, int v) {
      if ((size_t)k >= act.size()) act.resize(k + 1), seen.resize(k + 1);
      for (; seen[k] < holders.size(); seen[k]++) act[k].push_back(holders[seen[k]]);
      std::erase_if(act[k], [&](int u) { return to[u] <= from[v]; });
      for (int u : act[k]) if (overlap(u, v)) return false;
      return true;
    };
    for (int v : vs) {
      bool num = ty[v] == ir::NUM, crosses = spansCall(v);
      auto& in = num ? inD : inX;
      int got = -1;
      int base = num ? 32 : 0;
      auto take = [&](const int* r, size_t n) { for (size_t i = 0; i < n && got < 0; i++) if (fits(in[r[i]], base + r[i], v)) got = r[i]; };
      // A value live across a call goes in a frame slot, not a callee-saved register: in a recursive function the
      // callee saving and restoring it is slower (fib: 19.5 ms against 11.3), as tier 2 found.
      if (!crosses) {
        if (int h = hint[v]; h >= 0 && (loc[h].k == Loc::X || loc[h].k == Loc::D) && (loc[h].k == Loc::D) == num && fits(in[loc[h].n], base + loc[h].n, v))
          got = loc[h].n;
        num ? take(ds, std::size(ds)) : take(xs, std::size(xs));
        num ? take(dc, std::size(dc)) : take(xc, std::size(xc));
      }
      if (got < 0) {
        int sl = -1;
        for (int i = 0; i < (int)inSlot.size() && sl < 0; i++) if (fits(inSlot[i], 64 + i, v)) sl = i;
        if (sl < 0) sl = (int)inSlot.size(), inSlot.emplace_back();
        inSlot[sl].push_back(v), loc[v] = {Loc::MEM, sl};
        continue;
      }
      in[got].push_back(v), loc[v] = {num ? Loc::D : Loc::X, got};
      if (num && got >= 8 && got <= 15) maxD = std::max(maxD, got - 7);
      if (!num && got >= 19) maxX = std::max(maxX, got - 18);
    }
    spills = (int)inSlot.size();
    copies(vs, inX, inD, xs, std::size(xs), ds, std::size(ds));
    tryFrame();
  }
  // A value in a frame slot (it lives across a call) is also kept in a scratch register from where it's made up to
  // the first call after: its uses there read the register, not the slot (fib: n, n - 1). The copy holds over
  // positions (layout order) from the value to the call, so only while every block there is entered from there:
  // a path from the value to a use then never passes the call, or code before the value. rng[n + v]: the copy's ranges.
  std::vector<int> copyReg;
  void copies(const std::vector<int>& vs, std::vector<std::vector<int>>& inX, std::vector<std::vector<int>>& inD, const int* xs, size_t nx, const int* ds, size_t nd) {
    size_t n = f.ins.size();
    copyReg.assign(n, -1);
    if (f.osrBlock >= 0 || !f.landings.empty()) return;
    for (int b : order) for (int v : f.blocks[b].code) if (f.fwd[v] < 0 && f.ins[v].op == ir::TRYBEGIN) return;
    std::vector<int> outs;  // every call, cold ones too (cold calls save only what's in registers)
    for (int b : order) for (int v : f.blocks[b].code) if (f.fwd[v] < 0 && callsOut(f.ins[v])) outs.push_back(pos[v]);
    std::sort(outs.begin(), outs.end());
    rng.resize(2 * n);
    for (int v : vs) {
      ir::Op o = f.ins[v].op;
      if (loc[v].k != Loc::MEM || o == ir::PHI || o == ir::CONST || o == ir::UNDEF) continue;
      auto it = std::upper_bound(outs.begin(), outs.end(), from[v]);
      int c = it == outs.end() ? INT_MAX : *it;
      for (int b : order) {
        if (bstart[b] <= from[v]) continue;
        if (bstart[b] >= c) break;
        for (int p : f.blocks[b].preds) if (bend[p] < from[v] || bend[p] >= c) c = bstart[b];
      }
      auto& cr = rng[n + v];
      cr.clear();
      for (auto [s0, e0] : rng[v]) if (s0 < c) cr.push_back({s0, std::min(e0, c - 1)});
      if (cr.empty() || cr.back().second <= from[v]) { cr.clear(); continue; }
      bool num = ty[v] == ir::NUM;
      auto& in = num ? inD : inX;
      const int* pool = num ? ds : xs;
      for (size_t i = 0; i < (num ? nd : nx); i++) {
        bool fits = true;
        for (int u : in[pool[i]]) if (overlap(u, (int)n + v)) { fits = false; break; }
        if (fits) { in[pool[i]].push_back((int)n + v), copyReg[v] = pool[i]; break; }
      }
      if (copyReg[v] < 0) cr.clear();
    }
  }
  bool copied(int v) {  // v's register copy holds at `here`
    if (v <= 0 || (size_t)v >= copyReg.size() || copyReg[v] < 0) return false;
    for (auto [s0, e0] : rng[copyReg.size() + v]) if (s0 <= here && here <= e0) return true;
    return false;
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
    if (l.k == Loc::MEM && copied(v)) return ty[v] == ir::NUM ? (E(fmovxd(t, copyReg[v])), t) : (u32)copyReg[v];
    if (l.k == Loc::MEM) return E(ldr(t, SP, slotOff(l.n))), t;
    return t;
  }
  u32 getD(int v, u32 t) {
    if (isConst(v)) return dimm(t, v ? f.ins[v].k : 0), t;
    Loc l = loc[v];
    if (l.k == Loc::D) return l.n;
    if (l.k == Loc::X) return E(fmovdx(t, l.n)), t;
    if (l.k == Loc::MEM && copied(v)) return ty[v] == ir::NUM ? (u32)copyReg[v] : (E(fmovdx(t, copyReg[v])), t);
    if (l.k == Loc::MEM) return E(ldrdi(t, SP, slotOff(l.n))), t;
    return t;
  }
  u32 dstX(int v) { return loc[v].k == Loc::X ? loc[v].n : loc[v].k == Loc::MEM && ty[v] != ir::NUM && copied(v) ? copyReg[v] : 16; }
  u32 dstD(int v) { return loc[v].k == Loc::D ? loc[v].n : loc[v].k == Loc::MEM && ty[v] == ir::NUM && copied(v) ? copyReg[v] : 16; }
  void putX(int v, u32 r) {  // v was computed into x register r
    Loc l = loc[v];
    if (l.k == Loc::X && (u32)l.n != r) E(mov(l.n, r));
    else if (l.k == Loc::D) E(fmovdx(l.n, r));
    else if (l.k == Loc::MEM) {
      E(str(r, SP, slotOff(l.n)));
      if (copied(v)) ty[v] == ir::NUM ? (void)E(fmovdx(copyReg[v], r)) : r != (u32)copyReg[v] ? (void)E(mov(copyReg[v], r)) : (void)0;
    }
  }
  void putD(int v, u32 d) {
    Loc l = loc[v];
    if (l.k == Loc::D && (u32)l.n != d) E(fmovdd(l.n, d));
    else if (l.k == Loc::X) E(fmovxd(l.n, d));
    else if (l.k == Loc::MEM) {
      E(strdi(d, SP, slotOff(l.n)));
      if (copied(v)) ty[v] != ir::NUM ? (void)E(fmovxd(copyReg[v], d)) : d != (u32)copyReg[v] ? (void)E(fmovdd(copyReg[v], d)) : (void)0;
    }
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
  // Slow paths emitted after the function's blocks, as if where they were made (here, line)
  struct Later { int here, line; std::function<void()> f; };
  std::vector<Later> laters;
  void later(std::function<void()> f) { laters.push_back({here, line, std::move(f)}); }
  // The scratch registers live across `here` (not x0..x2, which carry operands), stored in the save area: a helper
  // call doesn't make them spill.
  std::vector<Loc> saveLive() {
    std::vector<Loc> live;
    for (size_t v = 1; v < loc.size(); v++)
      if ((loc[v].k == Loc::X || loc[v].k == Loc::D) && liveAt((int)v, here) && (loc[v].k == Loc::D ? loc[v].n < 8 || loc[v].n > 15 : loc[v].n < 19))
        live.push_back(loc[v]);
    for (size_t v = 1; v < copyReg.size(); v++)
      if (copyReg[v] >= 0 && liveAt(int(copyReg.size() + v), here)) live.push_back({ty[v] == ir::NUM ? Loc::D : Loc::X, copyReg[v]});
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
      case ir::IADD: {
        if (dead) return;
        u32 a = getX(i.a, 9), d;
        bool minus = i.flags & 1;
        if (int c = R(i.b); isConst(c) && (uint64_t)(c ? f.ins[c].k : 0) < 4096) {
          u32 n = u32(c ? f.ins[c].k : 0);
          d = dstX(v), E(minus ? subi(d, a, n) : addi(d, a, n));
        } else { u32 b = getX(i.b, 10); d = dstX(v), E(minus ? sub(d, a, b) : addlsr(d, a, b, 0)); }
        putX(v, d);
        return;
      }
      case ir::INTOF: {
        if (dead) return;
        u32 a = getD(i.a, 16), d = dstX(v);
        E(fcvtzs(d, a)), putX(v, d);
        return;
      }
      case ir::FOFI: {
        if (dead) return;
        u32 a = getX(i.a, 9), d = dstD(v);
        E(scvtf(d, a)), putD(v, d);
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
      case ir::VECLANE: {  // (a's check, C_VEC, dominates)
        if (dead) return;
        u32 a = getX(i.a, 9), d = dstD(v);
        E(andaddr(9, a)), E(ldr(9, 9, offsetof(Buf, p))), E(ldrsi(d, 9, 4 * (u32)i.k)), E(fcvtds(d, d)), putD(v, d);
        return;
      }
      case ir::NEWINST: {  // rt_newinst, the helper saving what's live (unused: none made)
        if (dead) return;
        auto live = saveLive();
        args({i.a}), call(H_NEWINST), restoreLive(live);
        return putX(v, 0);
      }
      case ir::VECSET: {  // (a's checks, C_VEC and C_NOTXN, dominate)
        u32 a = getX(i.a, 9), d = getD(i.b, 16);
        E(andaddr(9, a)), E(ldr(9, 9, offsetof(Buf, p))), E(fcvtsd(17, d)), E(strsi(17, 9, 4 * (u32)i.k));
        return;
      }
      case ir::F32R: {
        if (dead) return;
        u32 a = getD(i.a, 16), d = dstD(v);
        E(fcvtsd(d, a)), E(fcvtds(d, d)), putD(v, d);
        return;
      }
      case ir::VECMAKE: {  // vec2f..vec4f of the numbers (n_vec2..: they're f32s already), the helper saving what's live
        if (dead) return;
        auto live = saveLive();
        args(i.args), call(H_VEC2 + (int)i.k - 2), restoreLive(live);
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
        if (i.flags & 1) E(andaddr(d, a)), E(addi(d, d, sizeof(Inst)));  // (inline: just after the instance)
        else E(andaddr(9, a)), E(ldr(d, 9, INST_SLOTS));
        putX(v, d);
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
        E(andaddr(9, a)), E(ldr(d, 9, i.sub ? LIST_B : LIST_V)), putX(v, d);
        return;
      }
      case ir::LISTLEN: {  // (sub 0: the values' length plus the bytes', one of them 0; sub | 4: a raw integer)
        if (dead) return;
        int which = i.sub & 3;
        bool raw = i.sub & 4;
        u32 a = getX(i.a, 9), d = raw ? dstX(v) : dstD(v);
        E(andaddr(9, a));
        auto len = [&](u32 r, int at, u32 sh) {
          E(ldr(r, 9, (u32)at + 8));
          if (!vecCount) { E(ldr(11, 9, (u32)at)), E(sub(r, r, 11)); if (sh) E(lsri(r, r, sh)); }
        };
        if (which != 2) len(12, LIST_V, 3);
        if (which != 1) len(10, LIST_B, 0);
        if (which == 0) E(addlsr(12, 12, 10, 0));
        if (raw) E(mov(d, which == 2 ? 10 : 12)), putX(v, d);
        else E(ucvtf(d, which == 2 ? 10 : 12)), putD(v, d);
        return;
      }
      case ir::ELEM: case ir::SETELEM: {
        if (dead && i.op == ir::ELEM) return;
        u32 base = getX(i.a, 10), x = 11;  // the index (flags 1: a raw integer already)
        if (i.flags & 1) x = getX(i.b, 11);
        else E(fcvtzu(11, getD(i.b, 16)));
        if (i.op == ir::SETELEM && i.sub) {  // a byte: 0 false, 1 true
          int c = R(i.args[0]);
          if (isConst(c)) {
            if ((V)f.ins[c].k == TRUE_) E(movz(12, 1, 0)), E(strbreg(12, base, x));
            else E(strbreg(31, base, x));
          } else E(sub(12, getX(c, 12), 27)), E(subi(12, 12, 1)), E(strbreg(12, base, x));
          return;
        }
        if (i.op == ir::SETELEM) return void(E(strreg(getX(i.args[0], 12), base, x)));
        u32 d = dstX(v);
        if (i.sub && (i.flags & 2)) E(ldrbreg(d, base, x));
        else if (i.sub) E(ldrbreg(11, base, x)), E(addlsr(d, 27, 11, 0)), E(addi(d, d, 1));
        else E(ldrreg(d, base, x));
        putX(v, d);
        return;
      }
      case ir::OSRLOAD: {  // (in a way in, after the prologue: the stub before it filled vm->osrBuf)
        if (dead) return;
        u32 j = i.k < 0 ? 0 : osrAt.at(v);  // (-1: which loop, first)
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
      case ir::LISTPUSH:
        if (!i.args.empty()) return pushEnd(i, v);
        listPush(i);
        return putX(v, 0);
      case ir::LISTEND: {  // a list's bytes' end, or 0
        if (dead) return;
        u32 a = getX(i.a, 9), d = dstX(v);
        E(mvn(10, a)), E(tstptr(10));  // (not x9: a may be there)
        int np = E(bcond(NE));
        E(andaddr(9, a)), E(ldrh(10, 9)), E(cmpwi(10, (u32)K::List));
        int nl = E(bcond(NE));
        E(ldr(d, 9, LIST_B + 8));
        int done = E(B);
        patchHere(np), patchHere(nl), E(movz(d, 0, 0)), patchHere(done);
        return putX(v, d);
      }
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
      case ir::POLL: {  // (the call out of line, after the function: the loop goes on with no branch taken)
        E(ldrw(16, 28, 0));
        int go = E(cbzw(16) | 1 << 24), back = (int)k.c.size();  // cbnz
        later([this, go, back] { patchHere(go), helper(H_POLL), patchTo(E(B), back); });
        return;
      }
      case ir::JMP: {
        int s = i.block == -1 ? -1 : f.blocks[i.block].succ[0];
        phiMoves(i.block, s);
        if (int tb = s != next && s >= 0 && s != i.block && at[s] < at[i.block] && !::optSwitch("FUT_OPT_NOCHAIN") ? testOnly(s) : -1;
            tb >= 0 && tb != i.block)
          return branch(f.ins[f.blocks[tb].code.back()], next);  // (the head's test, here: `here` stays this jump's)
        if (s != next) branchTo(B, s);
        return;
      }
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
    E(fcmp(16, 17));
    int notVals = E(bcond(PL));
    E(fcvtzu(10, 16));
    if (set) E(strreg(2, 11, 10)), E(mov(0, 2));
    else E(ldrreg(0, 11, 10));
    int done = E(B);
    patchHere(notVals);  // a list of bytes (List::bits), whose values' length is 0: as gen_a64.h's bytesAt
    E(ldr(11, 9, LIST_B)), E(ldr(12, 9, LIST_B + 8));
    if (!vecCount) E(sub(12, 12, 11));
    E(ucvtf(17, 12)), E(fcmp(16, 17)), miss.push_back(E(bcond(PL)));
    E(fcvtzu(10, 16));
    if (set) E(sub(12, 2, 27)), E(subi(12, 12, 1)), E(cmpi(12, 1)), miss.push_back(E(bcond(HI))), E(strbreg(12, 11, 10)), E(mov(0, 2));
    else E(ldrbreg(10, 11, 10)), E(addlsr(0, 27, 10, 0)), E(addi(0, 0, 1));
    int done2 = E(B);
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
    helper(set ? H_SETI : H_GETI), patchHere(done), patchHere(done2);
    for (int d : typeDone) patchHere(d);
  }
  // x.push(v): appended inline to an untyped list with room, outside a transaction; else the method
  // a.push(b): x0 = the value, x1 = the list. Unchecked (flags 0): a list, untyped, with no transaction open, as tier
  // 1's. Then the values' way and the bytes' (sub 1: the bytes' first); the other, and the method, out of line.
  void pushWay(bool bytes, bool isBool, std::vector<int>& next) {  // x9: the list's address; x0 = x1 after
    u32 at = bytes ? LIST_B : LIST_V;
    E(ldr(11, 9, at + 8)), E(ldr(12, 9, at + 16)), E(cmp(11, 12)), next.push_back(E(bcond(HS)));
    if (bytes) {
      E(sub(12, 0, 27)), E(subi(12, 12, 1));
      if (!isBool) E(cmpi(12, 1)), next.push_back(E(bcond(HI)));
      if (vecCount) E(ldr(10, 9, LIST_B)), E(strbreg(12, 10, 11));
      else E(strbreg(12, 11, 31));
      E(addi(11, 11, 1));
    } else if (vecCount) E(ldr(12, 9, LIST_V)), E(strreg(0, 12, 11)), E(addi(11, 11, 1));
    else E(strpost(0, 11, 8));
    E(str(11, 9, at + 8)), E(mov(0, 1));
  }
  void listPush(Ins& i) {
    args({i.b, i.a});
    std::vector<int> miss, second;
    if (!(i.flags & 1)) {
      E(mvn(9, 1)), E(tstptr(9)), miss.push_back(E(bcond(NE))), E(andaddr(9, 1));
      E(ldrh(10, 9)), E(cmpwi(10, (u32)K::List)), miss.push_back(E(bcond(NE)));
      E(ldrw(10, 28, 4)), E(cmpwi(10, 0)), miss.push_back(E(bcond(NE)));
    } else E(andaddr(9, 1));
    int c = R(i.b);
    bool first = i.sub, isBool = isConst(c) && ((V)f.ins[c].k == TRUE_ || (V)f.ins[c].k == FALSE_);
    pushWay(first, isBool, second);
    int back = (int)k.c.size();
    later([this, miss, second, first, isBool, back, ic = i.ic] {
      for (int j : second) patchHere(j);
      std::vector<int> slow = miss;
      pushWay(!first, isBool, slow);
      patchTo(E(B), back);
      for (int j : slow) patchHere(j);
      auto live = saveLive();
      E(str(1, SP, 0)), E(str(0, SP, 8)), callWindow(1, S_push, false, ic, 0), restoreLive(live);
      patchTo(E(B), back);
    });
  }
  // A push whose bytes' end is carried (Passes::pushEnds): no reload of it; the new end is v's. Out of line: the
  // values' way, or the method, then the end read again.
  void pushEnd(Ins& i, int v) {
    E(andaddr(9, getX(i.a, 9)));
    u32 e = getX(i.args[0], 11), d = dstX(v);
    int c = R(i.b);
    E(ldr(12, 9, LIST_B + 16)), E(cmp(e, 12));
    int full = E(bcond(HS));
    E(movz(12, isConst(c) && (V)f.ins[c].k == TRUE_ ? 1 : 0, 0)), E(strbreg(12, e, 31));
    E(addi(d, e, 1)), E(str(d, 9, LIST_B + 8));
    putX(v, d);
    int back = (int)k.c.size();
    later([this, full, back, v, list = i.a, val = i.b, ic = i.ic] {
      patchHere(full);
      args({val, list}), E(andaddr(9, 1));
      std::vector<int> slow;
      pushWay(false, true, slow);
      int again = E(B);
      for (int j : slow) patchHere(j);
      auto live = saveLive();
      E(str(1, SP, 0)), E(str(0, SP, 8)), callWindow(1, S_push, false, ic, 0), restoreLive(live);
      patchHere(again);
      u32 d2 = dstX(v), lr = getX(list, 9);
      E(andaddr(9, lr)), E(ldr(d2, 9, LIST_B + 8)), putX(v, d2);
      patchTo(E(B), back);
    });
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
  void epochIs(u32 e) {  // flags: EQ if no poll has run code since epoch e (pollEpoch, through vm->epoch)
    E(ldr(10, 28, POFF)), E(ldrw(10, 10, 0));
    if (e < 4096) E(cmpwi(10, e));
    else imm(11, e), E(cmpw(10, 11));
  }
  void branch(Ins& i, int next) {
    int t = f.blocks[i.block].succ[0], fl = f.blocks[i.block].succ[1];
    u32 cc;
    switch (i.sub) {
      case ir::C_ICMP: {
        static constexpr u32 ICC[] = {EQ, NE, LT, LE, GT, GE};
        u32 a = getX(i.a, 9);
        if (int c = R(i.b); isConst(c) && (uint64_t)(c ? f.ins[c].k : 0) < 4096) E(cmpi(a, u32(c ? f.ins[c].k : 0)));
        else E(cmp(a, getX(i.b, 10)));
        cc = ICC[i.k - O_EQ];
        break;
      }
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
      case ir::C_ISNUM:
        if (int a = R(i.a); !isConst(a) && loc[a].k == Loc::D) {  // (a slot read into a d-register: types())
          // a number is ordered with itself; a NaN may be one too (not tagged), which the bits tell, out of line
          u32 d = (u32)loc[a].n;
          E(fcmp(d, d));
          int nan = E(bcond(VS)), back = (int)k.c.size();
          later([this, nan, back, d, fl] {
            patchHere(nan), E(fmovxd(9, d)), E(bicsz(27, 9)), branchTo(bcond(EQ), fl), patchTo(E(B), back);
          });
          if (t != next) branchTo(B, t);
          return;
        } else {
          u32 x = getX(i.a, 9);
          E(bicsz(27, x)), cc = NE;
        }
        break;
      case ir::C_NEBITS:
        if (int a = R(i.a); !isConst(a) && loc[a].k == Loc::D && !isNum((V)i.k)) {  // (ABSENT, of a slot read: types())
          // a number is ordered with itself, so not k's bits; a NaN is compared out of line
          u32 d = (u32)loc[a].n;
          E(fcmp(d, d));
          int nan = E(bcond(VS)), back = (int)k.c.size();
          later([this, nan, back, d, fl, bits = (uint64_t)i.k] {
            patchHere(nan), E(fmovxd(9, d)), imm(10, bits), E(cmp(9, 10)), branchTo(bcond(EQ), fl), patchTo(E(B), back);
          });
          if (t != next) branchTo(B, t);
          return;
        } else {
          u32 x = getX(i.a, 9);
          imm(10, (uint64_t)i.k), E(cmp(x, 10)), cc = NE;
        }
        break;
      case ir::C_NONZERO: {  // cbnz (flags 1: cbz) to t
        u32 a = getX(i.a, 9);
        auto cb = [&](bool nonzero) { return cbzx(a) | (nonzero ? 1u << 24 : 0); };
        bool nz = !(i.flags & 1);
        if (t == next) branchTo(cb(!nz), fl);
        else if (fl == next) branchTo(cb(nz), t);
        else branchTo(cb(nz), t), branchTo(B, fl);
        return;
      }
      case ir::C_ORDERED: {  // two at a time: unordered (V) if either is a NaN, and once V, it stays
        size_t n = i.args.size();
        for (size_t j = 0; j < n; j += 2) {
          u32 a = getD(i.args[j], 16), b = j + 1 < n ? getD(i.args[j + 1], 17) : a;
          E(j == 0 ? fcmp(a, b) : fccmp(a, b, 1, VC));
        }
        cc = VC;
        break;
      }
      case ir::C_WHOLE: {  // converts back to itself (not a NaN, no fraction), and its top 11 bits are all one sign
        u32 x = getD(i.a, 16);
        E(fcvtzs(9, x)), E(scvtf(17, 9)), E(fcmp(x, 17)), branchTo(bcond(NE), fl);
        E(asri(9, 9, 53)), E(addi(9, 9, 1)), E(cmpi(9, 1)), cc = LS;
        break;
      }
      case ir::C_BOOL: { u32 a = getX(i.a, 9); E(sub(9, a, 27)), E(subi(9, 9, 1)), E(cmpi(9, 1)), cc = LS; break; }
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
      case ir::C_CLASS: {  // an object, a class, of id k
        u32 a = getX(i.a, 12);
        E(mvn(9, a)), E(tstptr(9)), branchTo(bcond(NE), fl), E(andaddr(9, a));
        E(ldrb(10, 9)), E(cmpwi(10, (u32)K::Class)), branchTo(bcond(NE), fl);
        E(ldrw(10, 9, offsetof(Class, id))), imm(11, (uint64_t)i.k), E(cmpw(10, 11)), cc = EQ;
        break;
      }
      case ir::C_VEC: {  // an object, a buffer, of f32s (et 'f'), not gone, of k
        u32 a = getX(i.a, 12);
        E(mvn(9, a)), E(tstptr(9)), branchTo(bcond(NE), fl), E(andaddr(9, a));
        E(ldrb(10, 9)), E(cmpwi(10, (u32)K::Buf)), branchTo(bcond(NE), fl);
        E(ldrhi(10, 9, offsetof(Buf, et))), E(cmpwi(10, 'f')), branchTo(bcond(NE), fl);
        E(ldr(10, 9, offsetof(Buf, n))), E(cmpi(10, (u32)i.k)), cc = i.flags & 1 ? HS : EQ;
        break;
      }
      case ir::C_INBOUNDS: {
        if (i.flags & 1) { u32 x = getX(i.a, 9), n = getX(i.b, 10); E(cmp(x, n)), cc = LO; break; }  // (unsigned: no negatives)
        u32 x = getD(i.a, 16), n = getD(i.b, 17);
        E(fcmpz(x)), branchTo(bcond(LT), fl), E(fcmp(x, n)), cc = MI;  // (unordered: neither)
        break;
      }
      case ir::C_ENTRY: if (t != next) branchTo(B, t); return;
      case ir::C_EPOCH:  // (no way to pass 2: nothing to check)
        if (fl < 0) { if (t != next) branchTo(B, t); return; }
        epochIs((u32)i.k), cc = EQ;
        break;
      case ir::C_POLL: {  // the safepoint, then (if it ran) whether it ran code
        if (fl < 0) {  // (just the safepoint: its call out of line, as POLL's)
          E(ldrw(16, 28, 0));
          int go = E(cbzw(16) | 1 << 24), back = (int)k.c.size();
          later([this, go, back] { patchHere(go), helper(H_POLL), patchTo(E(B), back); });
          if (t != next) branchTo(B, t);
          return;
        }
        // (the call, and whether it ran code, out of line too: the way round is a load and an untaken cbnz)
        E(ldrw(16, 28, 0));
        int go = E(cbzw(16) | 1 << 24), back = (int)k.c.size();
        later([this, go, back, fl, epoch = (uint64_t)(u32)i.k] {
          patchHere(go), helper(H_POLL);
          epochIs((u32)epoch), branchTo(bcond(NE), fl);
          patchTo(E(B), back);
        });
        if (t != next) branchTo(B, t);
        return;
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
  // OSR's stubs, ahead of the prologue, each run in place of the rest of a tier-1 frame's loop safepoint (gen_a64.h
  // loopBack), one for each loop it has a way into (Func::osrEntries): which loop, and what that way in reads
  // (OSRLOAD) from tier 1's homes and frame slots, to vm->osrBuf; then tier 1's caller's registers back, and its frame
  // gone. The prologue then makes this code's frame in its place, and the entry block dispatches on which loop.
  std::map<int, u32> osrAt;  // an OSRLOAD -> where in vm->osrBuf its value is
  void osrStub() {
    std::vector<int> toPrologue;
    for (size_t e = 0; e < f.osrEntries.size(); e++) {
      auto [loop, b] = f.osrEntries[e];
      std::vector<int> vals;
      for (int v : f.blocks[b].code) if (f.ins[v].op == ir::OSRLOAD && f.fwd[v] < 0 && f.ins[v].k >= 0) vals.push_back(v);
      if (vals.size() + 1 > OSRMAX) no("OSR: too many values live at the loop's top");
      k.osrAt.push_back({loop, (int)k.c.size()});
      E(addi(16, 28, OSROFF & 0xfff)), E(addhi(16, 16, OSROFF >> 12)), E(str(31, 16, 0));  // vm->osr = 0: taken
      E(movz(17, (u32)loop, 0)), E(str(17, 16, 8));                                        // vm->osrBuf[0]: which loop
      for (size_t j = 0; j < vals.size(); j++) {
        int var = (int)f.ins[vals[j]].k;
        u32 at = u32(16 + 8 * j);
        osrAt[vals[j]] = at - 8;
        if (var >= 1000) E(ldr(17, SP, 8 * u32(var - 1000))), E(str(17, 16, at));
        else if (var >= 200) E(strdi(u32(var - 200), 16, at));
        else E(str((u32)var, 16, at));
      }
      for (int i = 0; i < f.osrPairs; i++) E(ldp_off(19 + 2 * i, 20 + 2 * i, 29, -16 * (i + 1)));
      for (int i = 0; i < f.osrFpairs; i++) E(ldpd(8 + 2 * i, 9 + 2 * i, 29, -16 * (f.osrPairs + i + 1)));
      E(addi(SP, 29, 0)), E(ldp_post(29, 30));
      if (e + 1 < f.osrEntries.size()) toPrologue.push_back(E(B));
    }
    for (int j : toPrologue) patchHere(j);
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
    here = 0;  // (the parameters' copies: copied())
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
        if (f.ins[v].k < 8) {
          ms.push_back({loc[v], -1, {Loc::X, (int)f.ins[v].k}});
          if (copyReg[v] >= 0) ms.push_back({{ty[v] == ir::NUM ? Loc::D : Loc::X, copyReg[v]}, -1, {Loc::X, (int)f.ins[v].k}});
        } else window.push_back({v, (int)f.ins[v].k});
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
    static const char* names[] = {"undef", "const", "param", "phi", "fbin", "fneg", "fsqrt", "bin", "neg", "not", "addi", "iadd", "intof", "fofi", "gload", "gstore", "call", "helper", "poll",
                                  "field", "index", "callw", "construct", "listpush", "listend", "typechk", "collect", "numof", "vmload", "vmstore", "slots", "getslot", "setslot", "listbase", "listlen", "elem", "setelem", "osrload", "trybegin", "tryend", "tstore", "tload", "caught", "fuel", "capload", "capstore", "effin", "inventer", "invleave", "reenter", "veclane", "f32r", "vecmake", "newinst", "vecset", "jmp", "branch", "ret"};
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
  // Where two ways meet goes right after the likely one when the other is marked unlikely (an element read's bytes
  // and values), which then jumps back; a branch whose false way is cold runs on into its true way. (Native only:
  // wasm's structure wants the reverse postorder.)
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
    for (int i = 0; i < (int)order.size(); i++) at[order[i]] = i;
  }
  // A block that is only a test of values it has (a loop's head: its phis, then the bound): a jump to it from
  // elsewhere makes the phi moves and the test itself, so the back-edge is the loop's one branch.
  int testOnly(int s) {  // the test's block (s, or one s jumps to that only s enters, with no phis), or -1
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
    if (!::optSwitch("FUT_OPT_NOCHAIN")) chain();
    hoistConsts(), windows(), intervals(), allocate();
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
    for (size_t j = 0; j < laters.size(); j++) here = laters[j].here, line = laters[j].line, laters[j].f();
    for (auto [i, b] : fix) patchTo(i, start[b]);
    if (!f.guard.empty()) {  // the deopt branch (to the tier-1 body) goes last; tier2() fills in its target
      for (int d : deopts) patchTo(d, (int)k.c.size());
      k.c.push_back(B);
    }
    if (getenv("FUT_OPT_IR")) {  // the machine code too, each block's start marked
      std::string tmp = "/tmp/fut-opt-" + std::to_string((uintptr_t)this), body = ".text\n";
      for (size_t w = 0; w < k.c.size(); w++) {
        for (size_t b = 0; b < start.size(); b++)
          if (start[b] == (int)w) body += "b" + std::to_string(b) + "_:\n";
        char x[32];
        snprintf(x, sizeof x, ".inst 0x%08x\n", (unsigned)k.c[w]), body += x;
      }
      if (FILE* o = fopen((tmp + ".s").c_str(), "w")) fputs(body.c_str(), o), fclose(o);
      std::string cmd = "clang -c -arch arm64 " + tmp + ".s -o " + tmp + ".o && otool -tV " + tmp + ".o | tail -n +2 >&2; rm -f " + tmp + ".s " + tmp + ".o";
      if (system(cmd.c_str())) {}
    }
    return std::move(k);
  }
};
}  // namespace lower

inline Code lowerA64(ir::Func& f) { return lower::Lower(f).run(); }
