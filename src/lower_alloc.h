// The optimizing tier's register allocation, which every native lowering shares (lower_a64.h, lower_x64.h): block
// order and types (opt_passes.h), then liveness, one interval per value, and linear scan over the machine's
// registers (a Machine: which are scratch, which callee-saved, and how big the save area for scratch ones is).
#pragma once
#include "opt_passes.h"
#include <algorithm>
#include <climits>
#include <functional>
#include <map>
#include <set>
#include <tuple>

namespace lower {
using ir::Ins;
struct Loc { enum K : uint8_t { NONE, X, D, MEM, PACKED_SAVE } k = NONE; int n = 0; bool operator==(const Loc&) const = default; };
struct Pool {  // registers, in the order they are taken
  const int* r;
  size_t n;
  int at(int x) const { for (size_t i = 0; i < n; i++) if (r[i] == x) return (int)i; return -1; }
};
struct Machine {
  Pool xs, xc, ds, dc;           // general and vector registers: scratch (saved around helpers), callee-saved
  int nsave;                     // the save area's words (every scratch register)
  bool (*cheap)(uint64_t bits);  // a constant (not a number) cheap enough to make at each use, even in a loop
};

struct Alloc : Passes {
  const Machine& m;
  std::vector<Loc> loc;
  std::vector<int> from, to;        // each value's interval (-1: none)
  std::vector<int> pos, bstart, bend;
  // The frame, from sp up: the argument window (wslots), the save area (scratch registers live across a helper),
  // the spill slots, then the callee-saved registers.
  int spills = 0, maxX = 0, maxD = 0;  // frame slots for spills; how many of m.xc, m.dc are used
  int wslots = 0;
  bool hasPacked = false;
  std::vector<int> packedScratch;
  int packedSaveBase() const { return (wslots + m.nsave + 1) & ~1; }
  int spillBase() const { return hasPacked ? packedSaveBase() + 2 * (int)packedScratch.size() : wslots + m.nsave; }
  u32 slotOff(int n) const { return u32(8 * (spillBase() + n)); }
  u32 packedSaveOff(int reg) const {
    int slot = (int)(std::find(packedScratch.begin(), packedScratch.end(), reg) - packedScratch.begin());
    return u32(8 * (packedSaveBase() + 2 * slot));
  }
  bool anyCall = false;
  int here = 0;  // the instruction being emitted's position
  bool scratch(Loc l) const { return l.k == Loc::X ? m.xs.at(l.n) >= 0 : l.k == Loc::D && m.ds.at(l.n) >= 0; }

  Alloc(ir::Func& fn, const Machine& mach) : Passes(fn), m(mach) { numSlots = !::optSwitch("WIKA_OPT_NONUMSLOTS"), carryEnds = true, f32Regs = true; }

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
    using Bits = std::vector<uint64_t>;
    size_t words = (n + 63) / 64, blocks = f.blocks.size();
    auto mask = [](int v) { return 1ull << (v & 63); };
    auto has = [&](const Bits& bits, int v) { return (bits[v >> 6] & mask(v)) != 0; };
    std::vector<Bits> in(blocks, Bits(words)), out = in;
    std::vector<std::vector<int>> defs(blocks), reads(blocks);
    std::vector<std::array<std::vector<int>, 2>> incoming(blocks);
    Bits defined(words), live(words);
    for (int b : order) {
      std::fill(defined.begin(), defined.end(), 0);
      for (int v : f.blocks[b].code) {
        if (f.fwd[v] >= 0) continue;
        uses(f.ins[v], [&](int a) { if (tracked(a) && !has(defined, a)) reads[b].push_back(a); });
        if (tracked(v)) defs[b].push_back(v), defined[v >> 6] |= mask(v);
      }
      for (int e = 0; e < 2; ++e) {
        int s = f.blocks[b].succ[e];
        if (s < 0) continue;
        int idx = int(std::find(f.blocks[s].preds.begin(), f.blocks[s].preds.end(), b) - f.blocks[s].preds.begin());
        for (int ph : phis(s))
          if (int a = R(f.ins[ph].args[idx]); tracked(a)) incoming[b][e].push_back(a);
      }
    }
    for (bool first = true, again = true; again; first = false) {
      again = false;
      for (int oi = (int)order.size() - 1; oi >= 0; oi--) {
        int b = order[oi];
        std::fill(live.begin(), live.end(), 0);
        for (int e = 0; e < 2; ++e) {
          int s = f.blocks[b].succ[e];
          if (s < 0) continue;
          // The successor's live-ins exclude its phi definitions. Each edge adds its own phi operands.
          for (size_t w = 0; w < words; ++w) live[w] |= in[s][w];
          for (int a : incoming[b][e]) live[a >> 6] |= mask(a);
        }
        if (!first && live == out[b]) continue;
        if (live != out[b]) out[b] = live, again = true;
        for (int v : defs[b]) live[v >> 6] &= ~mask(v);
        for (int v : reads[b]) live[v >> 6] |= mask(v);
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
      auto range = [&](int v, int s) {
        int e = has(out[b], v) ? bend[b] + 1 : std::max(s, last[v]);
        rng[v].push_back({s, e});
      };
      for (size_t w = 0; w < words; ++w)
        for (uint64_t bits = in[b][w]; bits; bits &= bits - 1)
          range((int)(64 * w + std::countr_zero(bits)), bstart[b]);
      for (int v : defs[b])
        if (f.ins[v].block == b && !has(in[b], v)) range(v, f.ins[v].op == ir::PARAM ? 0 : pos[v]);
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
            if (a > 0 && f.ins[a].op == ir::CONST && !(f.ins[a].flags & 1) && (f.ins[a].ty == ir::NUM || !m.cheap((uint64_t)f.ins[a].k)))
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
    hasPacked = std::find(ty.begin(), ty.end(), ir::V128) != ty.end();
    for (auto& i : f.ins) {
      if (i.op == ir::CALLW || i.op == ir::CONSTRUCT || i.op == ir::COLLECT || i.op == ir::CALL)
        wslots = std::max(wslots, (int)i.args.size());
      if (i.op == ir::LISTPUSH) wslots = std::max(wslots, 2);
    }
    wslots = (wslots + 1) & ~1;
    if (wslots + m.nsave > 4000) no("a window that large");
  }
  void allocate() {
    loc.assign(f.ins.size(), Loc{});
    std::vector<int> vs;
    for (int v = 1; v < (int)f.ins.size(); v++) if (from[v] >= 0 && tracked(v) && !dead(v)) vs.push_back(v);
    std::sort(vs.begin(), vs.end(), [&](int a, int b) { return from[a] != from[b] ? from[a] < from[b] : a < b; });
    const Pool &xs = m.xs, &xc = m.xc, &ds = m.ds, &dc = m.dc;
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
      bool wide = ty[v] == ir::V128, num = wide || ty[v] == ir::NUM, crosses = spansCall(v);
      auto& in = num ? inD : inX;
      int got = -1;
      auto take = [&](const Pool& p) { for (size_t i = 0; i < p.n && got < 0; i++) if (fits(in[p.r[i]], v)) got = p.r[i]; };
      // A value live across a call goes in a frame slot, not a callee-saved register: in a recursive function the
      // callee saving and restoring it is slower (fib: 19.5 ms against 11.3), as tier 2 found.
      if (!crosses) {
        if (int h = hint[v]; h >= 0 && (loc[h].k == Loc::X || loc[h].k == Loc::D) && (loc[h].k == Loc::D) == num && fits(in[loc[h].n], v))
          got = loc[h].n;
        take(num ? ds : xs);
        if (!wide) take(num ? dc : xc);
      }
      if (got < 0) {
        int sl = -1;
        for (int i = 0; i < (int)inSlot.size() && sl < 0; i++)
          if (fits(inSlot[i], v) && (!wide || (!(i & 1) && i + 1 < (int)inSlot.size() && fits(inSlot[i + 1], v)))) sl = i;
        if (sl < 0) {
          sl = wide ? ((int)inSlot.size() + 1) & ~1 : (int)inSlot.size();
          inSlot.resize(sl + (wide ? 2 : 1));
        }
        inSlot[sl].push_back(v);
        if (wide) inSlot[sl + 1].push_back(v);
        loc[v] = {Loc::MEM, sl};
        continue;
      }
      in[got].push_back(v), loc[v] = {num ? Loc::D : Loc::X, got};
      if (wide && std::find(packedScratch.begin(), packedScratch.end(), got) == packedScratch.end()) packedScratch.push_back(got);
      if (int c = (num ? dc : xc).at(got); c >= 0) (num ? maxD : maxX) = std::max(num ? maxD : maxX, c + 1);
    }
    spills = (int)inSlot.size();
    copies(vs, inX, inD);
    tryFrame();
  }
  // A value in a frame slot (it lives across a call) is also kept in a scratch register from where it's made up to
  // the first call after: its uses there read the register, not the slot (fib: n, n - 1). The copy holds over
  // positions (layout order) from the value to the call, so only while every block there is entered from there:
  // a path from the value to a use then never passes the call, or code before the value. rng[n + v]: the copy's ranges.
  std::vector<int> copyReg;
  void copies(const std::vector<int>& vs, std::vector<std::vector<int>>& inX, std::vector<std::vector<int>>& inD) {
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
      if (loc[v].k != Loc::MEM || ty[v] == ir::V128 || o == ir::PHI || o == ir::CONST || o == ir::UNDEF) continue;
      auto it = std::upper_bound(outs.begin(), outs.end(), from[v]);
      int c = it == outs.end() ? INT_MAX : *it;
      for (int c0 = -1; c0 != c;) {  // (again while it shrinks: a block passed may be entered from past the new end, a loop's back-edge)
        c0 = c;
        for (int b : order) {
          if (bstart[b] <= from[v]) continue;
          if (bstart[b] >= c) break;
          for (int p : f.blocks[b].preds) if (bend[p] < from[v] || bend[p] >= c) c = bstart[b];
        }
      }
      auto& cr = rng[n + v];
      cr.clear();
      for (auto [s0, e0] : rng[v]) if (s0 < c) cr.push_back({s0, std::min(e0, c - 1)});
      if (cr.empty() || cr.back().second <= from[v]) { cr.clear(); continue; }
      bool num = ty[v] == ir::NUM;
      auto& in = num ? inD : inX;
      const Pool& pool = num ? m.ds : m.xs;
      for (size_t i = 0; i < pool.n; i++) {
        bool fits = true;
        for (int u : in[pool.r[i]]) if (overlap(u, (int)n + v)) { fits = false; break; }
        if (fits) { in[pool.r[i]].push_back((int)n + v), copyReg[v] = pool.r[i]; break; }
      }
      if (copyReg[v] < 0) cr.clear();
    }
  }
  bool copied(int v) {  // v's register copy holds at `here`
    if (v <= 0 || (size_t)v >= copyReg.size() || copyReg[v] < 0) return false;
    for (auto [s0, e0] : rng[copyReg.size() + v]) if (s0 <= here && here <= e0) return true;
    return false;
  }

  // The IR as allocated (WIKA_OPT_IR)
  void dump() {
    static const char* names[] = {"undef", "const", "param", "phi", "fbin", "fneg", "fsqrt", "ffloor", "fround", "fwiden", "fmod", "ibin", "bin", "neg", "not", "addi", "iadd", "intof", "fofi", "gload", "gstore", "call", "helper", "poll",
                                  "field", "index", "callw", "construct", "listpush", "listend", "typechk", "collect", "numof", "vmload", "vmstore", "slots", "getslot", "setslot", "listbase", "listlen", "elem", "setelem", "osrload", "trybegin", "tryend", "tstore", "tload", "caught", "fuel", "capload", "capstore", "effin", "inventer", "invleave", "reenter", "widev", "bufbase", "buflen", "vecbase", "fpack", "fpackop", "flane", "vloop", "veclane", "f32r", "vecmake", "newinst", "vecset", "jmp", "branch", "ret", "ftoi32", "i32num", "f32bits", "fromf32bits"};
    static_assert(std::size(names) == ir::FROMF32BITS + 1);
    for (int b : order) {
      fprintf(stderr, "b%d [%d..%d] preds", b, bstart[b], bend[b]);
      for (int p : f.blocks[b].preds) fprintf(stderr, " b%d", p);
      fprintf(stderr, " succ b%d b%d\n", f.blocks[b].succ[0], f.blocks[b].succ[1]);
      for (int v : f.blocks[b].code) {
        if (f.fwd[v] >= 0) continue;
        Ins& i = f.ins[v];
        fprintf(stderr, "  v%d = %s.%d a=v%d b=v%d k=%lld args", v, names[i.op], i.sub, i.a, i.b, (long long)i.k);
        for (int a : i.args) fprintf(stderr, " v%d", a);
        fprintf(stderr, "  %s [%d,%d] loc %d:%d\n", ty[v] == ir::V128 ? "v128" : ty[v] == ir::NUM ? (i.ty == ir::F32 ? "f32" : "num") : "any", from[v], to[v], (int)loc[v].k, loc[v].n);
      }
    }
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
    if (anyTry) maxX = (int)m.xc.n, maxD = (int)m.dc.n;  // a throw leaves callee-saved registers as the code it left had them: all saved
  }
  u32 recOff(int k) { return slotOff(tryBase + 10 * k); }
  u32 copyOff(int64_t var) { return slotOff(copyBase + copyAt.at(var)); }
};
}  // namespace lower
