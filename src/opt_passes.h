// The optimizing tier's passes over an ir::Func that every lowering shares (lower_a64.h, lower_wasm.h): the
// clean-up after speculation, hoisting out of loops, block order and types. A lowering runs prepare(), then its own
// liveness, allocation and emission.
#pragma once
#include "ir.h"
#include "compile.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace lower {
using ir::Ins;
struct Passes {
  ir::Func& f;
  std::vector<int> order, at;       // blocks in layout order; each block's index there (-1: unreachable)
  std::vector<ir::Ty> ty;
  [[noreturn]] void no(const char* what) { compileFail(std::string("opt: ") + what, false); }
  int R(int v) { return f.R(v); }
  bool isConst(int v) { return v == 0 || (f.ins[v].op == ir::CONST && !(f.ins[v].flags & 1)); }  // (1: hoisted)
  explicit Passes(ir::Func& fn) : f(fn) {}
  bool carryEnds = false;  // the lowering carries a list's end through a loop that pushes onto it (pushEnds())
  bool numSlots = false;
  int vectorLanes = 0;  // the lowering runs VLOOP this many doubles at a time
  bool vectorSums = false;
  bool bufferOnlyVectors = false;
  bool staticBufferVectors = false;  // the static Wasm runner handles word and f64 plans
  bool quietPolls = false;  // nothing but the code itself sets the poll bits (wasm's one thread: pollsOut())  // the lowering reads a slot that is checked to be a number into a d-register (types())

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
    Ins& j = f.ins[Bk.code.back()];
    j.op = ir::JMP, j.a = j.b = -1, j.args.clear(), Bk.succ[0] = live, Bk.succ[1] = -1;  // (its operands no longer used)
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
        if (i.op == ir::NUMOF && !(i.flags & 1) && f.ins[R(i.a)].op == ir::HELPER && f.ins[R(i.a)].sub == H_NUMCHK)
          i.flags |= 1, changed = true;  // (the helper returns only a number)
        if (i.op == ir::TYPECHK && (i.flags & 1) && num(i.a)) { f.fwd[u] = R(i.a), changed = true; continue; }  // (a number type's, of a number)
        if (i.op == ir::NEG && num(i.a)) { i.op = ir::FNEG, i.ty = ir::NUM, changed = true; continue; }
        if (i.op == ir::BIN || (i.op == ir::BRANCH && i.sub == ir::C_CMP)) {
          uint8_t fl = uint8_t(num(i.a) | num(i.b) << 1);
          if ((i.flags & 3) != fl) i.flags = uint8_t((i.flags & ~3) | fl), changed = true;
          if (i.op == ir::BIN && fl == 3 && i.sub <= O_DIV) i.op = ir::FBIN, i.ty = ir::NUM, changed = true;
        }
        if (i.op == ir::BRANCH && i.sub == ir::C_ISNUM && num(i.a)) fold(b, 0), changed = true;
        else if (i.op == ir::BRANCH && i.sub == ir::C_NONZERO && isConst(i.a)) fold(b, (i.a && f.ins[i.a].k) != (i.flags & 1) ? 0 : 1), changed = true;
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
      case ir::CONST: case ir::PHI: case ir::FBIN: case ir::FNEG: case ir::FSQRT: case ir::FFLOOR: case ir::FROUND: case ir::FWIDEN: case ir::FMOD: case ir::IBIN: case ir::NUMOF: case ir::GETSLOT: case ir::VECLANE: case ir::F32R:
      case ir::SLOTS: case ir::ADDI: case ir::IADD: case ir::INTOF: case ir::FTOI32: case ir::I32NUM: case ir::F32BITS: case ir::FROMF32BITS: case ir::FOFI: case ir::GLOAD: case ir::NOT: case ir::JMP: case ir::LISTBASE: case ir::LISTLEN:
      case ir::ELEM: case ir::BUFBASE: case ir::BUFLEN: case ir::WIDEV: case ir::VECBASE: return true;
      case ir::FPACK: case ir::FPACKOP: case ir::FLANE: return true;
      case ir::BIN: return i.flags == 3;
      case ir::BRANCH: return (i.sub != ir::C_CMP || i.flags == 3) && i.sub != ir::C_POLL && i.sub != ir::C_ENTRY && i.sub != ir::C_EPOCH;
      default: return false;
    }
  }
  static int swizzleOf(int sym, int w, int* at) {  // v.x, v.zy of an f32s of w: how many it names (at: which), or 0
    const std::string& nm = symName(sym);
    if (nm.empty() || nm.size() > 4) return 0;
    for (const char* set : {"xyzw", "rgba"}) {
      size_t k = 0;
      for (; k < nm.size(); k++) {
        const char* c = nm[k] ? strchr(set, nm[k]) : nullptr;
        if (!c || c - set >= w) break;
        at[k] = int(c - set);
      }
      if (k == nm.size()) return (int)k;
    }
    return 0;
  }
  // f32s that gen_ir.h made (VECMAKE), and phis of them (a loop's vector, carried round), that go nowhere that could
  // change them: all that uses one reads its numbers (C_VEC, VECLANE, v.x, v.zy), is such a phi, or is cold. Their
  // numbers are read straight, and such a phi becomes a phi of each number, made into an f32s only where it is used
  // (sinkVecs: on cold ways).
  void vecPhis() {
    std::map<int, std::vector<int>> users;
    for (auto& B : f.blocks)
      for (int u : B.code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        auto note = [&](int x) { if (int r = R(x); r > 0 && (f.ins[r].op == ir::PHI || f.ins[r].op == ir::VECMAKE)) users[r].push_back(u); };
        if (i.a >= 0) note(i.a);
        if (i.b >= 0) note(i.b);
        for (int x : i.args) note(x);
      }
    std::map<int, int> width;  // the candidates: hot phis of f32s, and VECMAKEs; each one's width
    for (auto& B : f.blocks)
      for (int v : B.code)
        if (f.fwd[v] < 0 && !B.cold && (f.ins[v].op == ir::PHI || f.ins[v].op == ir::VECMAKE)) width[v] = f.ins[v].op == ir::VECMAKE ? (int)f.ins[v].k : 0;
    for (bool again = true; again;) {  // (phis' widths from their operands, until none changes)
      again = false;
      for (auto& [v, w] : width) {
        if (f.ins[v].op != ir::PHI) continue;
        int got = w;
        for (int x : f.ins[v].args) {
          int r = R(x);
          if (r == v) continue;
          auto it = width.find(r);
          int rw = it == width.end() ? -1 : it->second;
          if (rw < 0 || (rw && got && rw != got)) { got = -1; break; }
          if (rw) got = rw;
        }
        if (got != w) w = got, again = true;
      }
    }
    auto reads = [&](const Ins& i, int v, int w) {  // reads v's numbers
      int at[4];
      return R(i.a) == v && (i.op == ir::VECLANE || (i.op == ir::BRANCH && i.sub == ir::C_VEC && i.k == w) ||
                             (i.op == ir::FIELD && !i.sub && swizzleOf((int)i.k, w, at) > 0));
    };
    for (bool again = true; again;) {  // (those used otherwise go, and phis of them)
      again = false;
      for (auto it = width.begin(); it != width.end();) {
        auto [v, w] = *it;
        bool ok = w > 0;
        if (ok && f.ins[v].op == ir::PHI)
          for (int x : f.ins[v].args) ok = ok && (R(x) == v || width.count(R(x)));
        for (int u : users[v]) {
          const Ins& i = f.ins[u];
          ok = ok && (f.blocks[i.block].cold || reads(i, v, w) || (i.op == ir::PHI && width.count(u)));
        }
        if (ok) { ++it; continue; }
        it = width.erase(it), again = true;
      }
    }
    std::map<int, std::vector<int>> lanes;  // each one's numbers: a VECMAKE's own, a phi's new phis
    for (auto [v, w] : width) {
      if (f.ins[v].op == ir::VECMAKE) { lanes[v] = f.ins[v].args; continue; }
      for (int l = 0; l < w; l++) lanes[v].push_back(f.make({.op = ir::PHI, .ty = ir::NUM}, f.ins[v].block));
    }
    for (auto [v, w] : width) {
      if (f.ins[v].op != ir::PHI) continue;
      for (int l = 0; l < w; l++)
        for (int x : f.ins[v].args) f.ins[lanes[v][l]].args.push_back(lanes[R(x)][l]);
    }
    auto vecmake = [&](int b, int before, const std::vector<int>& args) {  // a VECMAKE in b, before `before` (-1: the phis' end)
      ir::Ins m{.op = ir::VECMAKE, .block = b, .k = (int64_t)args.size(), .args = args};
      m.line = before >= 0 ? f.ins[before].line : f.line;
      f.ins.push_back(m), f.fwd.push_back(-1);
      int M = (int)f.ins.size() - 1;
      auto& c = f.blocks[b].code;
      auto pos = before >= 0 ? std::find(c.begin(), c.end(), before) : c.begin();
      if (before < 0) while (pos != c.end() && f.ins[*pos].op == ir::PHI) ++pos;
      c.insert(pos, M);
      return M;
    };
    for (auto [v, w] : width) {
      const std::vector<int>& L = lanes[v];
      for (int u : users[v]) {
        Ins& i = f.ins[u];
        int at[4], n;
        if (!reads(i, v, w)) continue;
        if (i.op == ir::VECLANE) f.fwd[u] = L[i.k];
        else if (i.op == ir::BRANCH) fold(i.block, 0);
        else if ((n = swizzleOf((int)i.k, w, at)) == 1) f.fwd[u] = L[at[0]];
        else {  // (v.zy: an f32s of those)
          std::vector<int> s;
          for (int j = 0; j < n; j++) s.push_back(L[at[j]]);
          f.fwd[u] = vecmake(i.block, u, s);
        }
      }
      if (f.ins[v].op == ir::PHI) f.line = f.ins[v].line, f.fwd[v] = vecmake(f.ins[v].block, -1, L);  // (made where it is used)
    }
  }
  // Instances gen_ir.h made (NEWINST: an inlined construction) that go nowhere: on the ways that run, all that uses
  // one reads or sets its slots or checks its header (the one it was made with). Its slots become values, a phi of
  // them where ways meet, and the instance is made only on cold ways that take it (a check's failure carrying it into
  // pass 2), with its slots as they are there: the way that runs makes nothing.
  void scalarize() {
    std::map<int, std::vector<std::pair<int, int>>> uses;  // NEWINST, or SLOTS of one -> (user, operand: -1 a, -2 b, else args[i])
    for (size_t b = 0; b < f.blocks.size(); b++)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        auto note = [&](int x, int at) {
          int r = R(x);
          if (r > 0 && (f.ins[r].op == ir::NEWINST || (f.ins[r].op == ir::SLOTS && f.ins[R(f.ins[r].a)].op == ir::NEWINST))) uses[r].push_back({u, at});
        };
        if (i.a >= 0) note(i.a, -1);
        if (i.b >= 0) note(i.b, -2);
        for (size_t j = 0; j < i.args.size(); j++) note(i.args[j], (int)j);
      }
    for (auto& [n, us] : uses) {
      if (f.ins[n].op != ir::NEWINST || f.blocks[f.ins[n].block].cold) continue;
      const int64_t hdr = f.ins[n].k;
      auto coldAt = [&](std::pair<int, int> u) {  // as sinkVecs': the block a copy goes in, -1 a warm use, -2 an edge to split
        const ir::Ins& i = f.ins[u.first];
        if (i.op != ir::PHI) return f.blocks[i.block].cold ? i.block : -1;
        if (!f.blocks[i.block].cold) return -1;
        return f.blocks[f.blocks[i.block].preds[u.second]].cold ? f.blocks[i.block].preds[u.second] : -2;
      };
      bool ok = hdr != 0;
      std::vector<int> slotsOf, checks, gets, sets;
      std::vector<std::pair<int, int>> cold;
      for (auto u : us) {
        const Ins& i = f.ins[u.first];
        if (coldAt(u) != -1) cold.push_back(u);
        else if (i.op == ir::SLOTS && u.second == -1) slotsOf.push_back(u.first);
        else if (i.op == ir::BRANCH && i.sub == ir::C_HDR && u.second == -1 && f.ins[R(i.b)].k == hdr) checks.push_back(u.first);
        else ok = false;
      }
      for (int s : slotsOf)
        for (auto [u, at] : uses[s]) {
          const Ins& i = f.ins[u];
          if (f.blocks[i.block].cold || at != -1) ok = false;
          else if (i.op == ir::GETSLOT) gets.push_back(u);
          else if (i.op == ir::SETSLOT) sets.push_back(u);
          else ok = false;
        }
      if (!ok) continue;
      // each slot's value: what the last SETSLOT before a point set, else what it was coming in (a phi where ways
      // meet), ABSENT just after n
      std::set<int> setAt(sets.begin(), sets.end());
      std::set<int64_t> ks;
      for (int u : gets) ks.insert(f.ins[u].k);
      for (int u : sets) ks.insert(f.ins[u].k);
      int nb = f.ins[n].block, absent = -1;
      auto absentVal = [&] {
        if (absent < 0) {
          f.ins.push_back({.op = ir::CONST, .k = (int64_t)ABSENT}), f.fwd.push_back(-1);
          absent = (int)f.ins.size() - 1, f.ins[absent].block = nb, f.ins[absent].line = f.ins[n].line;
          auto& c = f.blocks[nb].code;
          c.insert(std::find(c.begin(), c.end(), n) + 1, absent);
        }
        return absent;
      };
      std::map<std::pair<int, int64_t>, int> in;  // (block, slot) -> its value coming in
      std::function<int(int, int64_t)> valIn, valOut;
      auto before = [&](int b, size_t end, int64_t k) -> int {  // in b before its code[end] (-1: none of its own)
        auto& c = f.blocks[b].code;
        for (size_t j = end; j-- > 0;) {
          int u = c[j];
          if (u == n) return absentVal();
          if (f.fwd[u] < 0 && setAt.count(u) && f.ins[u].k == k) return f.ins[u].b;
        }
        return -1;
      };
      valOut = [&](int b, int64_t k) { int v = before(b, f.blocks[b].code.size(), k); return v >= 0 ? v : valIn(b, k); };
      valIn = [&](int b, int64_t k) -> int {
        if (auto it = in.find({b, k}); it != in.end()) return it->second;
        auto& ps = f.blocks[b].preds;
        if (ps.size() == 1) return in[{b, k}] = valOut(ps[0], k);
        int phi = f.make({.op = ir::PHI}, b);
        f.ins[phi].line = f.ins[n].line;
        in[{b, k}] = phi;
        std::vector<int> args;
        for (int p : ps) args.push_back(valOut(p, k));
        f.ins[phi].args = args;
        int same = -1;
        bool trivial = true;
        for (int a : args) {
          int r = R(a);
          if (r == phi) continue;
          if (same >= 0 && r != same) { trivial = false; break; }
          same = r;
        }
        if (trivial && same >= 0) f.fwd[phi] = same, in[{b, k}] = same;
        return in[{b, k}];
      };
      auto valAt = [&](int u, int64_t k) {  // just before u
        int b = f.ins[u].block;
        auto& c = f.blocks[b].code;
        int v = before(b, size_t(std::find(c.begin(), c.end(), u) - c.begin()), k);
        return v >= 0 ? v : valIn(b, k);
      };
      std::vector<std::pair<int, int>> got;  // GETSLOT -> its value
      for (int u : gets) got.push_back({u, valAt(u, f.ins[u].k)});
      // the copies on cold ways (sinkVecs' way: one per block, an edge into a cold phi split into a block of its own)
      std::map<int, int> copies;
      for (auto [user, at] : cold) {
        int b = coldAt({user, at});
        if (b == -2) {
          int ph = f.ins[user].block, p = f.blocks[ph].preds[at];
          b = f.newBlock(true, true), f.blocks[b].cold = f.blocks[b].generic = true;
          f.blocks[b].preds = {p}, f.blocks[b].succ[0] = ph, f.blocks[ph].preds[at] = b;
          for (int& s2 : f.blocks[p].succ) if (s2 == ph) { s2 = b; break; }
          f.make({.op = ir::JMP}, b);
          f.blocks[b].ended = true;
        }
        auto [it, fresh] = copies.try_emplace(b, 0);
        if (fresh) {
          std::vector<std::pair<int64_t, int>> vals;  // (the slots' values there, before the copy is made)
          for (int64_t k : ks) vals.push_back({k, valIn(b, k)});
          auto& code = f.blocks[b].code;
          size_t at0 = 0;
          while (at0 < code.size() && f.ins[code[at0]].op == ir::PHI) at0++;
          auto put = [&](Ins x) {
            x.block = b, x.line = f.ins[n].line;
            f.ins.push_back(std::move(x)), f.fwd.push_back(-1);
            int v = (int)f.ins.size() - 1;
            f.blocks[b].code.insert(f.blocks[b].code.begin() + at0++, v);
            return v;
          };
          int c = put({.op = ir::NEWINST, .a = f.ins[n].a, .k = hdr});
          int s = put({.op = ir::SLOTS, .a = c});
          for (auto [k, v] : vals) if (R(v) != absent || absent < 0) put({.op = ir::SETSLOT, .a = s, .b = v, .k = k});
          it->second = c;
        }
        Ins& i = f.ins[user];
        (at == -1 ? i.a : at == -2 ? i.b : i.args[at]) = it->second;
      }
      for (auto [u, v] : got) f.fwd[u] = v;
      for (int u : sets) f.fwd[u] = 0;
      for (int s : slotsOf) f.fwd[s] = 0;
      for (int u : checks) fold(f.ins[u].block, 0);
      auto& c = f.blocks[nb].code;
      c.erase(std::find(c.begin(), c.end(), n));
      f.fwd[n] = 0;
    }
    // the checks of slots it read, now constants (an ABSENT for a field's default, a number): decided
    for (size_t b = 0; b < f.blocks.size(); b++) {
      auto& code = f.blocks[b].code;
      if (code.empty() || f.blocks[b].succ[1] < 0) continue;
      const Ins& t = f.ins[code.back()];
      int a = t.op == ir::BRANCH && t.a >= 0 ? R(t.a) : -1;
      if (a <= 0 || f.ins[a].op != ir::CONST || (f.ins[a].flags & 1)) continue;
      V k = (V)f.ins[a].k;
      if (t.sub == ir::C_NEBITS) fold((int)b, (int64_t)k != t.k ? 0 : 1);
      else if (t.sub == ir::C_ISNUM) fold((int)b, isNum(k) ? 0 : 1);
    }
  }
  // A VECMAKE used only on cold ways (a check's failure carrying it into pass 2, its note) is made there instead, a
  // copy on each: the way that runs makes no f32s.
  void sinkVecs() {
    std::map<int, std::vector<std::pair<int, int>>> uses;  // VECMAKE -> (user, operand: -1 a, -2 b, else args[i])
    for (size_t b = 0; b < f.blocks.size(); b++)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        auto note = [&](int x, int at) { if (int r = R(x); r > 0 && f.ins[r].op == ir::VECMAKE) uses[r].push_back({u, at}); };
        ir::Ins& i = f.ins[u];
        if (i.a >= 0) note(i.a, -1);
        if (i.b >= 0) note(i.b, -2);
        for (size_t j = 0; j < i.args.size(); j++) note(i.args[j], (int)j);
      }
    for (auto& [v, us] : uses) {
      if (f.blocks[f.ins[v].block].cold) continue;
      auto coldAt = [&](std::pair<int, int> u) {  // the block a copy goes in (-1: a warm use), splitting an edge into a phi
        const ir::Ins& i = f.ins[u.first];
        if (i.op != ir::PHI) return f.blocks[i.block].cold ? i.block : -1;
        if (!f.blocks[i.block].cold) return -1;
        return f.blocks[f.blocks[i.block].preds[u.second]].cold ? f.blocks[i.block].preds[u.second] : -2;
      };
      if (std::any_of(us.begin(), us.end(), [&](auto u) { return coldAt(u) == -1; })) continue;
      std::map<int, int> copies;  // block -> the copy there
      for (auto [user, at] : us) {
        int b = coldAt({user, at});
        if (b == -2) {  // (the edge from a warm block into a cold phi's: a block of its own)
          int ph = f.ins[user].block, p = f.blocks[ph].preds[at];
          b = f.newBlock(true, true), f.blocks[b].cold = f.blocks[b].generic = true;
          f.blocks[b].preds = {p}, f.blocks[b].succ[0] = ph, f.blocks[ph].preds[at] = b;
          for (int& s2 : f.blocks[p].succ) if (s2 == ph) { s2 = b; break; }
          f.make({.op = ir::JMP}, b);
          f.blocks[b].ended = true;
        }
        auto [it, fresh] = copies.try_emplace(b, 0);
        if (fresh) {
          ir::Ins c = f.ins[v];
          c.line = f.ins[v].line, c.block = b;
          f.ins.push_back(std::move(c)), f.fwd.push_back(-1);
          it->second = (int)f.ins.size() - 1;
          auto& code = f.blocks[b].code;  // (first, after the phis: v's block dominates b, so v's numbers are there)
          size_t at0 = 0;
          while (at0 < code.size() && f.ins[code[at0]].op == ir::PHI) at0++;
          code.insert(code.begin() + at0, it->second);
        }
        ir::Ins& i = f.ins[user];
        (at == -1 ? i.a : at == -2 ? i.b : i.args[at]) = it->second;
      }
    }
  }
  bool noting(int b) {  // a check's way out that notes what failed it (gen_ir.h guard), then jumps on
    for (int v : f.blocks[b].code)
      if (f.fwd[v] < 0 && f.ins[v].op != ir::CONST && f.ins[v].op != ir::JMP && !(f.ins[v].op == ir::HELPER && f.ins[v].sub == H_DEOPT)) return false;
    return f.blocks[b].succ[1] < 0 && f.blocks[b].succ[0] >= 0;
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
      int ta = A >= 0 ? f.blocks[A].succ[1] : -1, tn = f.blocks[b].succ[1], from = b;
      if (tn >= 0 && noting(tn) && f.blocks[tn].preds.size() == 1) from = tn, tn = f.blocks[tn].succ[0];  // (it notes first, then goes on to ta)
      if (ta < 0 || tn < 0 || ta == tn || ta == b) continue;
      auto& np = f.blocks[tn].preds;
      int in = int(std::find(np.begin(), np.end(), from) - np.begin());
      if (in == (int)np.size()) continue;
      np.erase(np.begin() + in);
      for (int u : f.blocks[tn].code)
        if (f.ins[u].op == ir::PHI && in < (int)f.ins[u].args.size()) f.ins[u].args.erase(f.ins[u].args.begin() + in);
      auto& ap = f.blocks[ta].preds;
      int ia = int(std::find(ap.begin(), ap.end(), A) - ap.begin());
      ap.push_back(from);
      for (int u : f.blocks[ta].code)
        if (f.ins[u].op == ir::PHI && ia < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[ia]);
      f.blocks[from].succ[from == b ? 1 : 0] = ta;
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
    bool kills = false;    // something in it may run code (or change what loads read: a push)
    bool runs = false;     // something in it may run code (a checked list's push only appends: its method is built in)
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
      if (steps > 64) return false;
      int miss = f.blocks[cur].succ[1];
      // Hoisted guards can record a deopt before jumping to the same resume point.
      if (miss >= 0 && miss != L.T && !(noting(miss) && f.blocks[miss].succ[0] == L.T)) return false;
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
      if (L.in[b])
        for (int u : f.blocks[b].code)
          if (f.fwd[u] < 0 && killsFacts(f.ins[u]))
            L.kills = true, L.runs = L.runs || !(f.ins[u].op == ir::LISTPUSH && (f.ins[u].flags & 1));
    return true;
  }
  bool invariant(Loop& L, int v, const std::vector<char>& moved) {  // defined before L (or moved out of it)
    if (v < 0) return true;
    v = R(v);
    if (v == 0 || f.ins[v].op == ir::CONST || (v < (int)moved.size() && moved[v])) return true;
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
        // (a check: its false way resumes the generic copy; a branch with two ways of its own stays)
        if (g.op != ir::BRANCH || f.blocks[b].succ[1] < 0 || !f.blocks[f.blocks[b].succ[1]].generic) continue;
        bool holds = g.sub == ir::C_KIND || g.sub == ir::C_BUFET || g.sub == ir::C_NEBITS || g.sub == ir::C_ISNUM || ((g.sub == ir::C_HDR || g.sub == ir::C_NOTXN) && !L.runs);
        // (a check of a value's kind, or that no transaction is open, made on some iterations only: made before the
        // loop all the same; tier 1 saw it hold, else it wouldn't be speculated on)
        bool some = g.sub == ir::C_KIND || g.sub == ir::C_BUFET || g.sub == ir::C_NOTXN;
        if (!holds || !invariant(L, g.a, none) || !invariant(L, g.b, none) || !(some || everyIteration(L, b))) continue;
        if (!done.insert(factOf(g)).second) continue;
        int n = f.newBlock(true, true);
        f.blocks[n].cold = f.blocks[n].generic = false, f.cur = n, f.line = g.line;
        f.add({.op = ir::BRANCH, .sub = g.sub, .flags = g.flags, .a = g.a, .b = g.b, .k = g.k});
        between(n), f.blocks[n].succ[1] = L.T;
        int into = n;  // (the way to L.T: the check's, or a note like the one in the loop: gen_ir.h guard)
        if (int fs = f.blocks[b].succ[1]; noting(fs)) {
          Ins h{};
          for (int v : f.blocks[fs].code) if (f.fwd[v] < 0 && f.ins[v].op == ir::HELPER) h = f.ins[v];
          int m = f.newBlock(true, true);
          f.blocks[m].cold = f.blocks[m].generic = true, f.cur = m, f.line = g.line;
          int t = f.add({.op = ir::CONST, .k = f.ins[R(h.args[0])].k}), c = f.add({.op = ir::CONST, .k = f.ins[R(h.args[1])].k});
          f.add({.op = ir::HELPER, .sub = H_DEOPT, .args = {t, c, g.a, f.konst(NIL)}}), f.add({.op = ir::JMP});
          f.blocks[n].succ[1] = m, f.blocks[m].preds = {n}, f.blocks[m].succ[0] = L.T, into = m;
        }
        auto& tp = f.blocks[L.T].preds;
        int ie = int(std::find(tp.begin(), tp.end(), (int)e) - tp.begin());
        tp.push_back(into);
        for (int u : f.blocks[L.T].code)
          if (f.ins[u].op == ir::PHI && ie < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[ie]);
        any = true, grew = true;
      }
      if (grew) {
        int n = f.newBlock(true, true);
        f.blocks[n].cold = f.blocks[n].generic = false, f.cur = n, f.add({.op = ir::JMP}), between(n);
        reach();
      }  // (the next loop's analysis sees these blocks)
    }
    return any;
  }
  // Polls out of loops: where only the program's own code sets the poll bits (quietPolls), a loop that runs no code,
  // allocates nothing and asks for nothing can't see them change, so its safepoints become one before it (at its
  // C_ENTRY, failing to where the loop starts in the generic copy, as a hoisted guard).
  bool pollsOut() {
    reach();
    bool any = false;
    size_t nb0 = f.blocks.size();
    for (size_t e = 0; e < nb0; e++) {
      Loop L;
      if (!loopAt((int)e, L) || L.kills) continue;
      std::vector<int> polls;
      bool ok = true;
      for (size_t b = 0; b < L.in.size() && ok; b++) {
        if (!L.in[b]) continue;
        if (f.blocks[b].generic) { ok = false; break; }
        for (int v : f.blocks[b].code) {
          if (f.fwd[v] >= 0) continue;
          Ins& i = f.ins[v];
          if (i.op == ir::BRANCH && i.sub == ir::C_POLL) { polls.push_back((int)b); continue; }
          if (!(pure(i) || i.op == ir::SETSLOT || i.op == ir::SETELEM || i.op == ir::VECSET || i.op == ir::REENTER || (i.op == ir::BRANCH && i.sub == ir::C_ENTRY))) { ok = false; break; }
        }
      }
      if (!ok || polls.empty()) continue;
      Ins g = f.ins[f.blocks[polls[0]].code.back()];
      for (int b : polls) fold(b, 0);
      int n = f.newBlock(true, true);
      f.blocks[n].cold = f.blocks[n].generic = false, f.cur = n, f.line = g.line;
      f.add({.op = ir::BRANCH, .sub = ir::C_POLL, .k = g.k});
      int j = f.newBlock(true, true);
      f.blocks[j].cold = f.blocks[j].generic = false, f.cur = j, f.add({.op = ir::JMP});
      f.blocks[L.P].succ[0] = n, f.blocks[n].preds = {L.P}, f.blocks[n].succ[0] = j, f.blocks[n].succ[1] = L.T;
      f.blocks[j].preds = {n}, f.blocks[j].succ[0] = L.H;
      for (int& p : f.blocks[L.H].preds) if (p == L.P) p = j;
      auto& tp = f.blocks[L.T].preds;
      int ie = int(std::find(tp.begin(), tp.end(), (int)e) - tp.begin());
      tp.push_back(n);
      for (int u : f.blocks[L.T].code)
        if (f.ins[u].op == ir::PHI && ie < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[ie]);
      reach();
      any = true;
    }
    return any;
  }
  // Loads out of loops: an instance's slots, a slot, a list's elements and length, of values from before the loop, on
  // every iteration of a loop that calls nothing (nor stores to that slot), move to the block before its head, if the
  // checks they need hold there. A list's elements and length move from any block of it.
  bool hoistLoads() {
    reach();
    if (factsOut.size() != f.blocks.size()) return false;
    bool any = false;
    std::vector<char> moved(f.ins.size(), 0);
    for (size_t e = 0; e < rpoAt.size(); e++) {
      Loop L;
      if (!loopAt((int)e, L)) continue;
      if (L.runs) continue;  // (a push: lists' lengths and bytes stay in)
      const Facts& at = factsOut[L.P];
      std::set<int64_t> stored;  // slots stored to in the loop
      for (size_t b = 0; b < rpoAt.size(); b++)
        if (L.in[b]) for (int u : f.blocks[b].code) if (f.fwd[u] < 0 && f.ins[u].op == ir::SETSLOT) stored.insert(f.ins[u].k);
      auto headerOf = [&](int obj) -> int64_t {  // the header a check made sure of, or -1
        for (auto& [c, a, k] : at.conds) if (c == ir::C_HDR && a == obj) return k;
        return -1;
      };
      for (int b : rpo) {
        if (!L.in[b] || f.blocks[b].cold) continue;
        bool every = everyIteration(L, b);
        auto& code = f.blocks[b].code;
        for (size_t idx = 0; idx < code.size();) {
          int u = code[idx];
          Ins& i = f.ins[u];
          // (a list's: a load from a list, which can't fault, so out of a block not run every time round too)
          bool ok = f.fwd[u] < 0 && invariant(L, i.a, moved) && (every || i.op == ir::LISTBASE || i.op == ir::LISTLEN || i.op == ir::BUFBASE || i.op == ir::BUFLEN);
          if (ok) switch (i.op) {
            case ir::SLOTS: ok = headerOf(R(i.a)) >= 0; break;
            case ir::NUMOF: ok = (i.flags & 1) || at.conds.count(Key{ir::C_ISNUM, R(i.a), 0}); break;  // (1: proven)
            case ir::INTOF: ok = i.sub == O_U32 || i.sub == O_I32; break;
            case ir::GETSLOT: {
              int s = R(i.a);  // its slots, of an object whose header (so its slot count) a check made sure of
              int64_t h = f.ins[s].op == ir::SLOTS ? headerOf(R(f.ins[s].a)) : -1;
              ok = h >= 0 && (h >> 16 & 0xffff) > i.k && !stored.count(i.k);
              break;
            }
            case ir::LISTBASE: case ir::LISTLEN: ok = !L.kills && (at.conds.count(Key{ir::C_KIND, R(i.a), (int64_t)K::List}) ||
                                                      at.conds.count(Key{ir::C_KIND | 1 << 8, R(i.a), (int64_t)K::List})); break;  // (factOf)
            case ir::BUFBASE: case ir::BUFLEN: ok = !L.kills && (at.conds.count(Key{ir::C_KIND, R(i.a), (int64_t)K::Buf}) ||
                                                      at.conds.count(Key{ir::C_KIND | 1 << 8, R(i.a), (int64_t)K::Buf})); break;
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
  // Whole-number loop counters, for the indices they make: a phi at a loop's head that starts at a whole number and
  // goes up or down by the same whole number on every way round, and indexes a list, gets a copy as a raw integer
  // (a phi of INTOF of its start, then IADD of the step), which the index's bounds check (against the length as a
  // raw integer, unsigned) and the element's address use, with no conversion. Starting and stepping by whole numbers
  // under 2^53 keeps the number whole and exactly the copy until it passes 2^53, after which it never comes back (the
  // step's sign is the same every time) and both are out of any list's range; the copy's wrapping past 2^63 is too.
  // A start or step not known whole is checked at the loop's entry (C_WHOLE, failing to where the loop starts in
  // the generic copy, as hoisted guards do).
  // A raw integer made a number and back (an integer operator's result, or a loop counter's copy, met by another
  // integer operator): when it is under 2^53 the number is exact, so its INTOF is itself and its C_WHOLE holds.
  // Under 2^53 (in magnitude): raw constants that are, INTOF of a number C_WHOLE checked so (flags 0), & | ^ of two
  // such (the bits past 52 all the sign's in each, so in the result), & with one that is >= 0, >> of one, a counter
  // stepping by 1 from one (2^53 steps away from passing it), and phis of such.
  bool rawFolds() {
    std::vector<char> memo(f.ins.size(), 0);  // 0 unknown, 1 small, 2 not, 3 being decided (a phi's cycle: small)
    std::function<bool(int)> small = [&](int v) -> bool {
      v = R(v);
      if (v <= 0) return false;
      if (memo[v]) return memo[v] != 2;
      memo[v] = 3;
      const Ins& i = f.ins[v];
      bool s = false;
      auto isSmallK = [&](int c, bool nonneg) {
        c = R(c);
        if (!isConst(c) || (c && f.ins[c].ty != ir::ANY)) return false;
        int64_t k = c ? f.ins[c].k : 0;
        return k < (int64_t(1) << 53) && k >= (nonneg ? 0 : -(int64_t(1) << 53));
      };
      switch (i.op) {
        case ir::CONST: s = isSmallK(v, false); break;
        case ir::INTOF: s = !(i.flags & 1); break;
        case ir::FTOI32: case ir::F32BITS: s = true; break;
        case ir::ELEM: s = i.flags & ir::ELEM_RAW_WORD; break;
        case ir::IBIN:
          if (i.sub == O_U32 || i.sub == O_I32) s = true;  // (32 bits)
          else if (i.sub <= O_MUL) s = false;            // (+ - * may pass 2^53: always wrapped after)
          else if (i.sub == O_SHR) s = small(i.a);
          else if (i.sub == O_BAND && (isSmallK(i.a, true) || isSmallK(i.b, true))) s = true;
          else s = i.sub != O_SHL && small(i.a) && small(i.b);
          break;
        case ir::IADD: {
          int c = R(i.b);
          s = isConst(c) && c && f.ins[c].ty == ir::ANY && (f.ins[c].k == 1 || f.ins[c].k == -1) && small(i.a);
          break;
        }
        case ir::PHI: {
          s = true;
          for (int a : i.args) if (!small(a)) { s = false; break; }
          break;
        }
        default: break;
      }
      memo[v] = s ? 1 : 2;
      return s;
    };
    bool changed = false;
    for (int b : rpo)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        bool onFofi = i.a >= 0 && f.ins[R(i.a)].op == ir::FOFI;
        if (!onFofi) continue;
        int x = f.ins[R(i.a)].a;
        if (i.op == ir::INTOF && small(x)) f.fwd[u] = R(x), changed = true;
        else if (i.op == ir::BRANCH && i.sub == ir::C_WHOLE && small(x)) fold(b, 0), changed = true;
      }
    if (changed) resolve(), reach(), prune();
    return changed;
  }
  // Keep one checked load at its original position. Only uses that need the
  // language's numeric representation read the conversion after it.
  void rawBufferWords() {
    int n = (int)f.ins.size();
    std::vector<int> raw(n, 0), comparisons;
    auto load = [&](int v) {
      if (v <= 0) return 0;
      v = R(v);
      const Ins& i = f.ins[v];
      return i.op == ir::ELEM && (i.sub == 'i' || i.sub == 'u' || i.sub == 'b') ? v : 0;
    };
    for (int b : rpo)
      for (int v : f.blocks[b].code) {
        if (f.fwd[v] >= 0) continue;
        const Ins& i = f.ins[v];
        if (i.op == ir::INTOF) {
          if (int a = load(i.a)) raw[a] = -1;
        } else if (i.op == ir::BRANCH && i.sub == ir::C_CMP && i.flags == 3) {
          int a = load(i.a), c = load(i.b);
          if (a && c) raw[a] = raw[c] = -1, comparisons.push_back(v);
        }
      }
    bool changed = false;
    for (int v = 1; v < n; ++v) {
      if (raw[v] != -1) continue;
      Ins elem = f.ins[v];
      int b = elem.block, line = elem.line;
      elem.flags |= ir::ELEM_RAW_WORD, elem.ty = ir::ANY;
      int word = raw[v] = (int)f.ins.size();
      f.ins.push_back(std::move(elem)), f.fwd.push_back(-1);
      auto& code = f.blocks[b].code;
      code.insert(std::find(code.begin(), code.end(), v), word);
      f.ins[v] = {.op = ir::FOFI, .ty = ir::NUM, .block = b, .line = line, .a = word};
      changed = true;
    }
    if (!changed) return;
    for (int v : comparisons) {
      Ins& i = f.ins[v];
      i.sub = ir::C_ICMP, i.flags = 0, i.a = raw[R(i.a)], i.b = raw[R(i.b)];
    }
    rawFolds();
  }
  // Checks of what a u32's or i32's arithmetic already proves: its result (FOFI of IBIN O_U32 / O_I32), constants and
  // phis of those are whole and in that type's range, so a C_WHOLE of one and a comparison with the range's ends (a
  // typed var's store, a typed result) are true. (A phi starts in range and is dropped when a value isn't: fixpoint.)
  bool rangeFolds() {
    int n = (int)f.ins.size();
    std::vector<char> in(n, 0);  // 1: an i32's range, 2: a u32's, 4: whole (|v| < 2^53)
    auto direct = [&](int v) -> int {
      const Ins& i = f.ins[v];
      if (i.op == ir::CONST && i.ty == ir::NUM) {
        double d = std::bit_cast<double>((uint64_t)i.k);
        if (!(d == std::trunc(d) && std::abs(d) < 9007199254740992.0) || (d == 0 && std::signbit(d))) return 0;  // (-0: no raw integer)
        return 4 | (d >= -2147483648.0 && d < 2147483648.0 ? 1 : 0) | (d >= 0 && d < 4294967296.0 ? 2 : 0);
      }
      if (i.op == ir::FOFI) {
        const Ins& r = f.ins[R(i.a)];
        if (r.op == ir::F32BITS) return 6;
        if (r.op == ir::IBIN) return r.sub == O_I32 ? 5 : r.sub == O_U32 ? 6 : 0;
        return 0;
      }
      if (i.op == ir::ELEM) {
        if (i.sub == 'i') return 5;
        if (i.sub == 'u') return 6;
        if (i.sub == 'b') return 7;
      }
      return 0;
    };
    bool anyPhi = false;
    for (int b : rpo)
      for (int v : f.blocks[b].code)
        if (f.fwd[v] < 0) in[v] = f.ins[v].op == ir::PHI ? (anyPhi = true, 7) : direct(v);
    for (bool again = anyPhi; again;) {
      again = false;
      for (int b : rpo)
        for (int v : f.blocks[b].code) {
          if (f.fwd[v] >= 0 || f.ins[v].op != ir::PHI || !in[v]) continue;
          int k = in[v];
          for (int a : f.ins[v].args) k &= R(a) <= 0 ? 0 : f.ins[R(a)].op == ir::PHI ? in[R(a)] : direct(R(a));  // (a constant may be in no block)
          if (k != in[v]) in[v] = (char)k, again = true;
        }
    }
    bool changed = false;
    // A phi in that range of such results and constants (an i32 counter): its raw copy, the number made from it (so
    // INTOF of it folds: rawFolds), and its comparisons with constants or such results on the raw integers
    auto rawK = [&](int64_t k) {
      f.ins.push_back({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = k}), f.fwd.push_back(-1);
      int c = (int)f.ins.size() - 1;
      f.ins[c].block = 0, f.ins[c].line = f.line;
      auto& code = f.blocks[0].code;
      code.insert(code.end() - 1, c);
      return c;
    };
    std::set<int> smallRaw;  // raw integers in an i32's or u32's range
    for (int b : rpo)
      for (int p : phis(b)) {
        if (!(in[p] & 3)) continue;
        bool ok = true;
        for (int a : f.ins[p].args) {
          const Ins& i = f.ins[R(a)];
          ok = ok && R(a) > 0 && (i.op == ir::FOFI || (i.op == ir::CONST && i.ty == ir::NUM && std::bit_cast<double>((uint64_t)i.k) >= 0));
        }
        if (!ok) continue;
        std::vector<int> args;
        for (int a : f.ins[p].args) {
          const Ins& i = f.ins[R(a)];
          args.push_back(i.op == ir::FOFI ? R(i.a) : rawK((int64_t)std::bit_cast<double>((uint64_t)i.k)));
        }
        f.ins.push_back({.op = ir::PHI, .ty = ir::ANY, .args = args}), f.fwd.push_back(-1);
        int rp = (int)f.ins.size() - 1;
        f.ins[rp].block = b, f.ins[rp].line = f.ins[p].line;
        auto& code = f.blocks[b].code;
        code.insert(std::find(code.begin(), code.end(), p) + 1, rp);
        f.ins.push_back({.op = ir::FOFI, .ty = ir::NUM, .a = rp}), f.fwd.push_back(-1);
        int nv = (int)f.ins.size() - 1;
        f.ins[nv].block = b, f.ins[nv].line = f.ins[p].line;
        auto it = code.begin();
        while (it != code.end() && f.ins[*it].op == ir::PHI) ++it;
        code.insert(it, nv);
        f.fwd[p] = nv, smallRaw.insert(rp), changed = true;
      }
    if (changed) resolve();
    auto rawOf = [&](int v) -> int {
      v = R(v);
      if (v <= 0) return -1;
      const Ins& i = f.ins[v];
      if (i.op == ir::FOFI) {
        int x = R(i.a);
        const Ins& r = f.ins[x];
        return smallRaw.count(x) || (r.op == ir::IBIN && (r.sub == O_I32 || r.sub == O_U32)) ? x : -1;
      }
      if (i.op == ir::CONST && i.ty == ir::NUM) {
        double d = std::bit_cast<double>((uint64_t)i.k);
        return d == std::trunc(d) && d >= 0 && d < 9007199254740992.0 && !std::signbit(d) ? -2 : -1;  // (a raw constant below 0: wasm's
        // constants take such bits for an object's)
      }
      return -1;
    };
    for (int b : rpo) {
      Ins& t = f.ins[f.blocks[b].code.back()];
      if (t.op != ir::BRANCH || t.a < 0) continue;
      int a = R(t.a), k = a <= 0 || a >= n ? 0 : f.ins[a].op == ir::PHI ? in[a] : direct(a);
      if (!k) continue;
      bool yes = false;
      if (t.sub == ir::C_WHOLE) yes = k & 4;
      else if (t.sub == ir::C_CMP && t.flags == 3 && t.b >= 0 && f.ins[R(t.b)].op == ir::CONST) {
        double x = std::bit_cast<double>((uint64_t)f.ins[R(t.b)].k);
        if (t.k == O_GE) yes = (x == -2147483648.0 && (k & 3)) || (x == 0 && (k & 2));
        else if (t.k == O_LT) yes = (x == 2147483648.0 && (k & 1)) || (x == 4294967296.0 && (k & 3));
      }
      if (yes) fold(b, 0), changed = true;
    }
    for (int b : rpo) {
      Ins& t = f.ins[f.blocks[b].code.back()];
      if (t.op != ir::BRANCH || t.sub != ir::C_CMP || t.flags != 3) continue;
      int x = rawOf(t.a), y = rawOf(t.b);
      if (x == -1 || y == -1 || (x == -2 && y == -2)) continue;
      auto raw = [&](int r, int v) { return r >= 0 ? r : rawK((int64_t)std::bit_cast<double>((uint64_t)f.ins[R(v)].k)); };
      int ra = raw(x, t.a), rb = raw(y, t.b);
      Ins& tt = f.ins[f.blocks[b].code.back()];  // (rawK may have moved f.ins)
      tt.sub = ir::C_ICMP, tt.flags = 0, tt.a = ra, tt.b = rb, changed = true;
    }
    // For a checked word index, the unsigned bounds test also rejects negative
    // indices. Keep the original length for any uses that need it as a number.
    std::map<int, int> rawLengths;
    for (int b : rpo) {
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        if ((i.op == ir::ELEM || i.op == ir::SETELEM) && i.sub > 1 && !(i.flags & 1)) {
          int index = rawOf(i.b);
          if (index >= 0) i.b = index, i.flags |= 1, changed = true;
        }
      }
      int branch = f.blocks[b].code.back();
      const Ins& t = f.ins[branch];
      if (t.op != ir::BRANCH || t.sub != ir::C_INBOUNDS || (t.flags & 1)) continue;
      int index = rawOf(t.a), len = R(t.b);
      if (index < 0 || f.ins[len].op != ir::BUFLEN || (f.ins[len].sub & 4)) continue;
      auto [it, fresh] = rawLengths.try_emplace(len, (int)f.ins.size());
      if (fresh) {
        Ins rawLen = f.ins[len];
        rawLen.sub |= 4, rawLen.ty = ir::ANY;
        int block = rawLen.block;
        f.ins.push_back(std::move(rawLen)), f.fwd.push_back(-1);
        auto& code = f.blocks[block].code;
        code.insert(std::find(code.begin(), code.end(), len), it->second);
      }
      Ins& guard = f.ins[branch];
      guard.a = index, guard.b = it->second, guard.flags |= 1, changed = true;
    }
    if (changed) resolve(), reach(), prune();
    return changed;
  }
  struct AffineIndex {
    int64_t stride, offset;
  };
  // The supported expressions increase with the counter and have no
  // intermediate value larger than the final index for a nonnegative counter.
  std::optional<AffineIndex> affineIndex(int v, int counter, int depth = 4) {
    v = R(v);
    if (v == counter) return AffineIndex{1, 0};
    const Ins& i = f.ins[v];
    if (depth == 0 || i.op != ir::FBIN || (i.sub != O_ADD && i.sub != O_MUL)) return {};
    for (auto [arg, literal] : {std::pair{R(i.a), R(i.b)}, std::pair{R(i.b), R(i.a)}}) {
      if (!isConst(literal) || (literal && f.ins[literal].ty != ir::NUM)) continue;
      double d = literal ? std::bit_cast<double>((uint64_t)f.ins[literal].k) : 0.0;
      if (!(d >= 0 && d <= INT32_MAX && d == std::trunc(d)) || (i.sub == O_MUL && d < 1)) continue;
      auto index = affineIndex(arg, counter, depth - 1);
      if (!index) continue;
      int64_t k = (int64_t)d;
      if (i.sub == O_ADD) index->offset += k;
      else index->stride *= k, index->offset *= k;
      if (index->stride <= INT32_MAX && index->offset <= INT32_MAX) return index;
    }
    return {};
  }
  bool intIndices() {
    reach();
    types();
    std::map<int, std::vector<int>> uses;  // phi -> what indexes with it
    for (int b : rpo)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        int p = i.op == ir::BRANCH && i.sub == ir::C_INBOUNDS && !(i.flags & 1) ? R(i.a)
              : (i.op == ir::ELEM || i.op == ir::SETELEM) && !(i.flags & 1) ? R(i.b) : -1;
        if (p > 0 && f.ins[p].op == ir::PHI && ty[p] == ir::NUM) uses[p].push_back(u);
        if (i.op == ir::BRANCH && i.sub == ir::C_CMP && i.flags == 3)  // (a counter only compared: a candidate too)
          for (int o : {R(i.a), R(i.b)}) if (o > 0 && f.ins[o].op == ir::PHI && ty[o] == ir::NUM) uses[o];
      }
    if (uses.empty()) return false;
    std::map<int, int> raw;     // phi -> its raw copy
    std::map<int, int> rawLen;  // a LISTLEN -> the same as a raw integer
    auto whole = [&](int v) {   // a constant whole number, |v| < 2^53
      if (!isConst(v) || (v && f.ins[v].ty != ir::NUM)) return false;
      double d = v ? std::bit_cast<double>((uint64_t)f.ins[v].k) : 0;
      return d > -9007199254740992.0 && d < 9007199254740992.0 && d == std::trunc(d);
    };
    auto put = [&](Ins i, int b, int after) {  // a new value in block b, just after value after (-1: after the phis)
      i.block = b, i.line = after >= 0 ? f.ins[after].line : f.line;
      f.ins.push_back(std::move(i)), f.fwd.push_back(-1);
      int v = (int)f.ins.size() - 1;
      auto& c = f.blocks[b].code;
      auto it = after >= 0 ? std::find(c.begin(), c.end(), after) + 1 : c.begin();
      while (after < 0 && it != c.end() && f.ins[*it].op == ir::PHI) ++it;
      c.insert(it, v);
      return v;
    };
    std::vector<char> none(f.ins.size(), 0);
    bool any = false;
    struct Drop { int p, rp, H; std::map<int, int> rawAdd; };
    std::vector<Drop> drops;  // counters bounded by their loop's test: made from the raw copy where used
    std::vector<int> inRange;  // bounds checks the loop's entry made (folded after every loop is found)
    struct Made { int r; std::vector<char> in; };
    std::map<int, Made> wholeRaw;  // a value an entry checked whole -> its raw copy, made there: good in that loop's blocks
    std::set<int> upCounters;      // counters going up under their loop's test's bound (< 2^53): one more is still exact
    auto knownRaw = [&](int v, Loop& L) {  // v's raw copy from an enclosing loop's entry, or -1
      auto it = wholeRaw.find(v);
      return it != wholeRaw.end() && L.H < (int)it->second.in.size() && it->second.in[L.H] ? it->second.r : -1;
    };
    auto onePast = [&](int v) {  // v = c + 1 for such a counter c (whose raw copy is in raw): c, or -1
      Ins& d = f.ins[v];
      if (d.op != ir::FBIN || d.sub != O_ADD) return -1;
      for (auto [x, y] : {std::pair{R(d.a), R(d.b)}, std::pair{R(d.b), R(d.a)}})
        if (upCounters.count(x) && raw.count(x) && isConst(y) && y && f.ins[y].ty == ir::NUM &&
            std::bit_cast<double>((uint64_t)f.ins[y].k) == 1.0) return x;
      return -1;
    };
    for (int e : rpo) {
      Loop L;
      if (!loopAt(e, L)) continue;
      int last = L.P;  // the blocks made here go between it and the head
      auto between = [&](int n) {
        f.blocks[last].succ[0] = n, f.blocks[n].succ[0] = L.H, f.blocks[n].preds = {last};
        for (int& q : f.blocks[L.H].preds) if (q == last) q = n;
        last = n;
      };
      for (int p : phis(L.H)) {
        int nPreds = (int)f.blocks[L.H].preds.size();
        if (!uses.count(p) || (int)f.ins[p].args.size() != nPreds) continue;
        int init = -1, step = -1, inAt = -1, down = -1;  // down: the step is subtracted
        std::vector<int> adds(nPreds, -1);  // per predecessor: the add making the next value
        bool ok = true;
        for (int k = 0; k < nPreds && ok; k++) {
          int pr = f.blocks[L.H].preds[k], a = R(f.ins[p].args[k]);
          if (pr == last) { init = a, inAt = k; continue; }
          if (std::find(L.latches.begin(), L.latches.end(), pr) == L.latches.end()) { ok = false; break; }
          Ins& d = f.ins[a];
          int s = -1, dn = d.sub == O_SUB;
          if (d.op == ir::FBIN && d.sub == O_ADD) s = R(d.a) == p ? R(d.b) : R(d.b) == p ? R(d.a) : -1;
          else if (d.op == ir::FBIN && d.sub == O_SUB && R(d.a) == p) s = R(d.b);
          if (s < 0 || !invariant(L, s, none) || (step >= 0 && (s != step || dn != down))) ok = false;
          else step = s, down = dn, adds[k] = a;
        }
        // (a start or step that is a constant but not whole: the check would always fail)
        auto fraction = [&](int v) { return isConst(v) && !whole(v); };
        if (!ok || init < 0 || step < 0 || !invariant(L, init, none) || fraction(init) || fraction(step)) continue;
        none.resize(f.ins.size(), 0);
        auto num = [&](int v) { return v ? std::bit_cast<double>((uint64_t)f.ins[v].k) : 0.0; };
        // compares of the counter with what the loop doesn't change: of the raw copies (C_ICMP)
        std::vector<int> cmps, bounds;
        for (int b2 = 0; b2 < (int)L.in.size(); b2++) {
          if (!L.in[b2] || !reachable[b2] || f.blocks[b2].code.empty()) continue;
          int tv = f.blocks[b2].code.back();
          Ins& t = f.ins[tv];
          if (t.op != ir::BRANCH || t.sub != ir::C_CMP || t.flags != 3 || t.k < O_EQ || t.k > O_GE) continue;
          int x = R(t.a), y = R(t.b), m = x == p ? y : y == p ? x : -1;
          if (m < 0 || m == p || !invariant(L, m, none) || fraction(m)) continue;
          cmps.push_back(tv), bounds.push_back(m);
        }
        // The head's own test bounding the counter the way it goes: the number is then made from the raw copy where
        // it's used, and is no longer counted (a step that is not above 0 is checked: the counter goes the other way,
        // past 2^53, and the number's sums round)
        int tb = L.H;  // (the test may be in a block the head jumps to)
        for (int steps = 0; steps < 8 && f.ins[f.blocks[tb].code.back()].op == ir::JMP; steps++) {
          int nx = f.blocks[tb].succ[0];
          if (nx < 0 || nx >= (int)L.in.size() || !L.in[nx] || nx == L.H) break;
          tb = nx;
        }
        int ht = f.blocks[tb].code.back(), hs0 = f.blocks[tb].succ[0], hs1 = f.blocks[tb].succ[1];
        bool drop = false;
        int testAt = -1, testOp = -1;  // (drop: the test among cmps, and how it bounds the counter)
        if (size_t at = std::find(cmps.begin(), cmps.end(), ht) - cmps.begin(); at < cmps.size() && hs0 >= 0 && hs1 >= 0 &&
            hs0 < (int)L.in.size() && hs1 < (int)L.in.size() && L.in[hs0] && !L.in[hs1]) {
          int o = (int)f.ins[ht].k;
          if (R(f.ins[ht].b) == p) o = o == O_LT ? O_GT : o == O_LE ? O_GE : o == O_GT ? O_LT : o == O_GE ? O_LE : o;
          drop = (down ? o == O_GT || o == O_GE : o == O_LT || o == O_LE) && (!isConst(step) || num(step) > 0);
          if (drop) testAt = (int)at, testOp = o;
        }
        auto guard = [&](Ins g) {  // a check between P and the head, failing to the resume point
          int n = f.newBlock(true, true);
          f.blocks[n].cold = f.blocks[n].generic = false, f.cur = n, f.line = f.ins[p].line;
          if (g.op == ir::CONST) g = {.op = ir::BRANCH, .sub = ir::C_CMP, .flags = 3, .k = O_GT, .a = (int)g.k, .b = f.add({.op = ir::CONST, .ty = ir::NUM, .k = 0})};
          f.add(std::move(g));
          between(n), f.blocks[n].succ[1] = L.T;
          auto& tp = f.blocks[L.T].preds;
          int ie = int(std::find(tp.begin(), tp.end(), e) - tp.begin());
          tp.push_back(n);
          for (int u : f.blocks[L.T].code)
            if (f.ins[u].op == ir::PHI && ie < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[ie]);
        };
        auto lenOf = [&](int v) { return (f.ins[v].op == ir::LISTLEN || f.ins[v].op == ir::BUFLEN) && !(f.ins[v].sub & 4); };
        // the start, step and bounds as raw integers, made (and checked whole, where not known) between P and the head
        std::vector<int> made;
        for (int v : {init, step}) made.push_back(v);
        for (int m : bounds) if (std::find(made.begin(), made.end(), m) == made.end()) made.push_back(m);
        std::vector<int> checked;  // (made whole here: inner loops may use the raw copies)
        for (int v : made)
          if (!whole(v) && !raw.count(v) && !lenOf(v) && knownRaw(v, L) < 0 && onePast(v) < 0)
            guard({.op = ir::BRANCH, .sub = ir::C_WHOLE, .a = v}), checked.push_back(v);
        if (drop && !isConst(step)) {
          if (raw.count(step)) guard({.op = ir::BRANCH, .sub = ir::C_ICMP, .k = O_GT, .a = raw[step], .b = f.add({.op = ir::CONST, .ty = ir::ANY, .k = 0})});
          else guard({.op = ir::CONST, .k = step});
        }
        int n = f.newBlock(true, true);
        f.blocks[n].cold = f.blocks[n].generic = false, f.cur = n, f.line = f.ins[p].line;
        std::map<int, int> rawOf;
        auto make = [&](int v) {
          if (rawOf.count(v)) return rawOf[v];
          int r;
          if (raw.count(v)) r = raw[v];
          else if (int k = knownRaw(v, L); k >= 0) r = k;
          else if (int c = onePast(v); c >= 0) r = f.add({.op = ir::IADD, .a = raw[c], .b = f.add({.op = ir::CONST, .ty = ir::ANY, .k = 1})});
          else if (whole(v)) r = f.add({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = (int64_t)num(v)});
          else if (lenOf(v)) {
            if (!rawLen.count(v)) {
              Ins l = f.ins[v];
              l.sub |= 4, l.ty = ir::ANY;
              rawLen[v] = put(l, f.ins[v].block, v);
            }
            r = rawLen[v];
          } else r = f.add({.op = ir::INTOF, .a = v});
          return rawOf[v] = r;
        };
        for (int v : made) make(v);
        for (int v : checked) wholeRaw[v] = {rawOf[v], L.in};
        int r0 = make(init), rs = make(step);
        f.add({.op = ir::JMP}), between(n);
        // the raw phi, and its adds next to the number's
        Ins phi{.op = ir::PHI};
        phi.args.assign(nPreds, 0);
        int rp = put(phi, L.H, -1);
        std::map<int, int> rawAdd;
        for (int k = 0; k < nPreds; k++) {
          if (k == inAt) { f.ins[rp].args[k] = r0; continue; }
          int a = adds[k];
          if (!rawAdd.count(a)) rawAdd[a] = put({.op = ir::IADD, .flags = uint8_t(down), .a = rp, .b = rs}, f.ins[a].block, a);
          f.ins[rp].args[k] = rawAdd[a];
        }
        raw[p] = rp, any = true;
        for (int u : uses[p]) {
          Ins& i = f.ins[u];
          if (i.op != ir::BRANCH) { i.flags |= 1, i.b = rp; continue; }
          int len = R(i.b);
          if (!lenOf(len)) continue;
          if (!rawLen.count(len)) {
            Ins l = f.ins[len];
            l.sub |= 4, l.ty = ir::ANY;
            rawLen[len] = put(l, f.ins[len].block, len);
          }
          f.ins[u].flags |= 1, f.ins[u].a = rp, f.ins[u].b = rawLen[len];
        }
        for (size_t c = 0; c < cmps.size(); c++) {
          Ins& t = f.ins[cmps[c]];
          bool left = R(t.a) == p;
          t.sub = ir::C_ICMP, t.flags = 0, t.a = left ? rp : rawOf[bounds[c]], t.b = left ? rawOf[bounds[c]] : rp;
        }
        // Bounds checks out of the loop: going up from a start >= 0, under the test's bound m (< or <=), the counter
        // is in range wherever the test's true way dominates, if m <= the length (< for <=), a length the loop doesn't
        // change; those are checked at the entry instead
        if (drop && !down && hs0 >= 0 && f.blocks[hs0].preds.size() == 1) {
          none.resize(f.ins.size(), 0);
          int mr = rawOf[bounds[testAt]];
          std::vector<int> lens;
          for (int u : uses[p]) {
            Ins& i = f.ins[u];
            if (i.op != ir::BRANCH || i.sub != ir::C_INBOUNDS || !(i.flags & 1) || R(i.a) != rp) continue;
            int lr = R(i.b);
            if (!invariant(L, lr, none) || !dominates(hs0, i.block) || (f.ins[lr].op != ir::LISTLEN && f.ins[lr].op != ir::BUFLEN)) continue;
            // (under another compare of the counter, as `if i < len(xs)`: the bound may well pass the length)
            if (std::any_of(cmps.begin(), cmps.end(), [&](int c) { return c != ht && dominates(f.ins[c].block, i.block); })) continue;
            if (f.ins[lr].op == ir::LISTLEN && (f.ins[lr].sub & 3)) {  // (one way's length: the entry knows neither, so checks both's sum, one of them 0)
              Ins t = f.ins[lr];
              t.sub = 4;
              auto it = std::find_if(lens.begin(), lens.end(), [&](int x) { return f.ins[x].sub == 4 && R(f.ins[x].a) == R(t.a); });
              lr = it != lens.end() ? *it : put(t, f.ins[lr].block, lr);
              none.resize(f.ins.size(), 0);
            }
            if (std::find(lens.begin(), lens.end(), lr) == lens.end()) lens.push_back(lr);
            inRange.push_back(u);
          }
          // Nonnegative affine subscripts into buffers, such as pixels[i * 4 + 3].
          // One check per buffer covers the largest subscript with each stride.
          struct Limit { int len; int64_t stride, offset; };
          std::map<std::pair<int, int64_t>, Limit> affineLimits;
          std::set<int> affineIndices;
          if (testOp == O_LT) {
            for (int b : rpo) {
              if (!L.in[b] || !dominates(hs0, b)) continue;
              int u = f.blocks[b].code.back();
              const Ins& check = f.ins[u];
              if (check.op != ir::BRANCH || check.sub != ir::C_INBOUNDS || (check.flags & 1)) continue;
              int index = R(check.a), len = R(check.b);
              if (index == p || f.ins[len].op != ir::BUFLEN || !invariant(L, len, none)) continue;
              auto affine = affineIndex(index, p);
              if (!affine) continue;
              auto [it, fresh] = affineLimits.try_emplace({len, affine->stride}, Limit{len, affine->stride, affine->offset});
              if (!fresh) it->second.offset = std::max(it->second.offset, affine->offset);
              affineIndices.insert(index);
              inRange.push_back(u);
            }
          }
          if (!lens.empty() || !affineLimits.empty()) {
            if (!(whole(init) && num(init) >= 0))
              guard({.op = ir::BRANCH, .sub = ir::C_ICMP, .k = O_GE, .a = r0, .b = f.add({.op = ir::CONST, .ty = ir::ANY, .k = 0})});
            for (int lr : lens) guard({.op = ir::BRANCH, .sub = ir::C_ICMP, .k = testOp == O_LT ? O_LE : O_LT, .a = mr, .b = lr});
          }
          if (!affineLimits.empty()) {
            auto rawConst = [&](int64_t k) { return f.add({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = k}); };
            // A buffer has at most 2^31 elements. Capping the exclusive
            // limit here also keeps the entry guard's integer product in range.
            guard({.op = ir::BRANCH, .sub = ir::C_INBOUNDS, .flags = 1, .a = mr, .b = rawConst((1ll << 31) + 1)});
            int checkBlock = f.newBlock(true, true);
            f.blocks[checkBlock].cold = f.blocks[checkBlock].generic = false;
            f.cur = checkBlock, f.line = f.ins[p].line;
            int one = rawConst(1);
            int final = f.add({.op = ir::IADD, .flags = 1, .a = mr, .b = one});
            std::vector<std::pair<int, int>> checks;
            for (auto [key, range] : affineLimits) {
              int idx = final;
              if (range.stride != 1) idx = f.add({.op = ir::IBIN, .sub = O_MUL, .a = idx, .b = rawConst(range.stride)});
              if (range.offset) idx = f.add({.op = ir::IADD, .a = idx, .b = rawConst(range.offset)});
              int len = range.len;
              if (!rawLen.count(len)) {
                Ins l = f.ins[len];
                l.sub |= 4, l.ty = ir::ANY;
                rawLen[len] = put(l, l.block, len);
              }
              checks.emplace_back(idx, rawLen[len]);
            }
            f.add({.op = ir::JMP}), between(checkBlock);
            for (auto [idx, len] : checks)
              guard({.op = ir::BRANCH, .sub = ir::C_ICMP, .k = O_LT, .a = idx, .b = len});

            std::map<int, int> rawIndices{{p, rp}};
            auto lowerIndex = [&](auto&& self, int index) -> int {
              auto [it, fresh] = rawIndices.try_emplace(index, -1);
              if (!fresh) return it->second;
              const Ins& i = f.ins[index];
              int arg = R(i.a), literal = R(i.b), b = i.block;
              uint8_t op = i.sub;
              if (!isConst(literal)) std::swap(arg, literal);
              int rawIndex = self(self, arg);
              int k = put({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = (int64_t)num(literal)}, b, index);
              return it->second = put({.op = op == O_ADD ? ir::IADD : ir::IBIN, .sub = op, .a = rawIndex, .b = k}, b, k);
            };
            for (int index : affineIndices) lowerIndex(lowerIndex, index);
            for (int b : rpo) {
              if (!L.in[b] || !dominates(hs0, b)) continue;
              for (int u : f.blocks[b].code) {
                Ins& i = f.ins[u];
                if (f.fwd[u] >= 0 || (i.op != ir::ELEM && i.op != ir::SETELEM) || (i.flags & 1) || i.sub <= 1) continue;
                if (auto it = rawIndices.find(R(i.b)); it != rawIndices.end()) i.b = it->second, i.flags |= 1;
              }
            }
          }
        }
        if (drop) drops.push_back({p, rp, L.H, rawAdd});
        // (under a bound checked whole, or a length: below 2^53, so one more is exact)
        if (drop && !down && (testOp == O_LT || testOp == O_LE)) upCounters.insert(p);
      }
    }
    for (int u : inRange)
      if (int b = f.ins[u].block; f.fwd[u] < 0 && f.ins[u].op == ir::BRANCH && f.blocks[b].code.back() == u) fold(b, 0);
    // (after every loop is found: the edges this makes would hide an inner loop's entry)
    for (size_t jd = drops.size(); jd-- > 0;) {
      auto& [p, rp, H, rawAdd] = drops[jd];
      {  // the number made from the raw copy where it's used (on a cold edge, there); the counter goes
          std::map<int, int> src{{p, rp}};
          for (auto [a, ra] : rawAdd) src[a] = ra;
          std::map<int, int> hot;
          std::map<std::pair<int, int>, int> there, edge;  // (value, block) -> its number there; (from, to) -> edge block
          auto hotOf = [&](int v) {
            if (!hot.count(v)) hot[v] = v == p ? put({.op = ir::FOFI, .ty = ir::NUM, .a = rp}, H, -1)
                                               : put({.op = ir::FOFI, .ty = ir::NUM, .a = src[v]}, f.ins[src[v]].block, src[v]);
            return hot[v];
          };
          auto in = [&](int v, int b) {
            auto key = std::make_pair(v, b);
            if (!there.count(key)) there[key] = put({.op = ir::FOFI, .ty = ir::NUM, .a = src[v]}, b, -1);
            return there[key];
          };
          auto cold = [&](int b) { return f.blocks[b].cold || f.blocks[b].generic; };
          size_t nIns = f.ins.size(), nBlocks = f.blocks.size();
          for (size_t b = 0; b < nBlocks; b++) {
            std::vector<int> code = f.blocks[b].code;
            for (int u : code) {  // (f.ins and f.blocks grow here: no references held across)
              if ((size_t)u >= nIns || f.fwd[u] >= 0 || src.count(u)) continue;
              if (f.ins[u].op == ir::PHI) {
                for (size_t k = 0; k < f.ins[u].args.size(); k++) {
                  int a = R(f.ins[u].args[k]);
                  if (!src.count(a) || k >= f.blocks[b].preds.size()) continue;
                  int q = f.blocks[b].preds[k], r;
                  bool both = f.blocks[q].succ[0] == (int)b && f.blocks[q].succ[1] == (int)b;
                  if (!cold((int)b) || both) r = hotOf(a);
                  else if (cold(q)) r = in(a, q);
                  else {
                    auto key = std::make_pair(q, (int)b);
                    if (!edge.count(key)) {  // the edge gets a block of its own
                      int x = f.newBlock(true, true);
                      f.blocks[x].cold = true, f.blocks[x].generic = f.blocks[b].generic, f.cur = x, f.line = f.ins[u].line;
                      f.add({.op = ir::JMP});
                      f.blocks[x].preds = {q}, f.blocks[x].succ[0] = (int)b;
                      (f.blocks[q].succ[0] == (int)b ? f.blocks[q].succ[0] : f.blocks[q].succ[1]) = x;
                      edge[key] = x;
                    }
                    r = in(a, edge[key]);
                    f.blocks[b].preds[k] = edge[key];  // (the other phis' arguments on that edge come the new way too)
                  }
                  f.ins[u].args[k] = r;
                }
              } else {
                auto fix = [&](int o) { return o > 0 && src.count(R(o)) ? (cold((int)b) ? in(R(o), (int)b) : hotOf(R(o))) : o; };
                int na = fix(f.ins[u].a);
                f.ins[u].a = na;
                int nb = fix(f.ins[u].b);
                f.ins[u].b = nb;
                for (size_t k = 0; k < f.ins[u].args.size(); k++) {
                  int nk = fix(f.ins[u].args[k]);
                  f.ins[u].args[k] = nk;
                }
              }
            }
          }
          f.fwd[p] = 0;  // (nothing reads them now)
          for (auto [a, ra] : rawAdd) f.fwd[a] = 0;
        }
    }
    if (any) reach();
    return any;
  }
  bool vectorizeSum(Loop& loop, const std::vector<char>& none) {
    const auto& head = f.blocks[loop.H];
    const Ins& check = f.ins[head.code.back()];
    if (check.op != ir::BRANCH || check.sub != ir::C_ICMP || check.flags || check.k != O_LT) return false;
    if (head.preds.size() != 2 || head.succ[0] < 0 || head.succ[1] < 0 || loop.in[head.succ[1]]) return false;
    int counter = R(check.a), limit = R(check.b), sum = -1;
    int entry = head.preds[0] != loop.P, back = 1 - entry;
    const Ins& p = f.ins[counter];
    if (p.op != ir::PHI || p.block != loop.H || p.args.size() != 2 || !invariant(loop, limit, none)) return false;
    int step = R(p.args[back]);
    const Ins& increment = f.ins[step];
    if (increment.op != ir::IADD || increment.flags || R(increment.a) != counter ||
        !isConst(R(increment.b)) || f.ins[R(increment.b)].k != 1) return false;
    for (int v : head.code) {
      if (f.fwd[v] >= 0 || v == counter || v == head.code.back() || f.ins[v].op == ir::FOFI) continue;
      if (f.ins[v].op != ir::PHI || sum >= 0) return false;
      sum = v;
    }
    if (sum < 0 || f.ins[sum].args.size() != 2) return false;
    int result = R(f.ins[sum].args[back]);
    const Ins& narrow = f.ins[result];
    if (narrow.op != ir::IBIN || (narrow.sub != O_U32 && narrow.sub != O_I32)) return false;
    int add = R(narrow.a);
    const Ins& plus = f.ins[add];
    if (plus.op != ir::IBIN || plus.sub != O_ADD) return false;
    int raw = R(plus.a) == sum ? R(plus.b) : R(plus.b) == sum ? R(plus.a) : -1;
    if (raw < 0 || f.ins[raw].op != ir::INTOF) return false;
    int load = R(f.ins[raw].a);
    const Ins& elem = f.ins[load];
    if (elem.op != ir::ELEM || !(elem.flags & 1) || R(elem.b) != counter ||
        elem.sub != (narrow.sub == O_U32 ? 'u' : 'i') || !invariant(loop, elem.a, none)) return false;
    if (!everyIteration(loop, elem.block) || !everyIteration(loop, narrow.block)) return false;

    // Only the counter and sum can be carried across skipped iterations. In range
    // guards on the element are redundant because its buffer has the same type.
    int64_t low = elem.sub == 'u' ? 0 : INT32_MIN;
    int64_t high = elem.sub == 'u' ? (int64_t)UINT32_MAX : INT32_MAX;
    int shifted = -1;
    for (int b = head.succ[0], visited = 0; b != loop.H; b = f.blocks[b].succ[0]) {
      if (b < 0 || !loop.in[b] || ++visited > (int)loop.in.size()) return false;
      for (int v : f.blocks[b].code) {
        if (f.fwd[v] >= 0 || v == step || v == load || v == raw || v == add || v == result) continue;
        const Ins& i = f.ins[v];
        if (i.op == ir::CONST || i.op == ir::JMP || i.op == ir::REENTER) continue;
        if (i.op == ir::FOFI && (R(i.a) == step || R(i.a) == result)) continue;
        if (elem.sub == 'i' && i.op == ir::IBIN && i.sub == O_ADD && R(i.a) == raw &&
            isConst(R(i.b)) && f.ins[R(i.b)].k == 2147483648ll) {
          shifted = v;
          continue;
        }
        if (i.op != ir::BRANCH || (f.blocks[b].succ[1] >= 0 && loop.in[f.blocks[b].succ[1]])) return false;
        if (i.sub == ir::C_POLL) continue;
        if (i.sub == ir::C_WHOLE && R(i.a) == load) continue;
        if (shifted >= 0 && i.sub == ir::C_INBOUNDS && (i.flags & 1) && R(i.a) == shifted &&
            isConst(R(i.b)) && f.ins[R(i.b)].k >= 4294967296ll) continue;
        if (R(i.a) == raw && i.b >= 0 && isConst(R(i.b))) {
          int64_t bound = f.ins[R(i.b)].k;
          if (i.sub == ir::C_INBOUNDS && (i.flags & 1) && low >= 0 && high < bound) continue;
          if (i.sub == ir::C_ICMP && !(i.flags & 2) && ((i.k == O_GE && low >= bound) || (i.k == O_LT && high < bound))) continue;
        }
        return false;
      }
    }
    for (int b : rpo) {
      if (loop.in[b] || dominates(head.succ[0], b)) continue;
      for (int v : f.blocks[b].code) {
        if (f.fwd[v] >= 0) continue;
        auto escapes = [&](int a) {
          if (a < 0) return false;
          a = R(a);
          return a == load || a == raw || a == add || a == result || a == step || a == shifted ||
                 (f.ins[a].op == ir::FOFI && R(f.ins[a].a) == result);
        };
        const Ins& i = f.ins[v];
        if (escapes(i.a) || escapes(i.b)) return false;
        for (size_t k = 0; k < i.args.size(); ++k) {
          if (i.op == ir::PHI && k < f.blocks[b].preds.size() && dominates(head.succ[0], f.blocks[b].preds[k])) continue;
          if (escapes(i.args[k])) return false;
        }
      }
    }

    int start = R(p.args[entry]), initial = R(f.ins[sum].args[entry]);
    int address = R(elem.a), type = narrow.sub, line = check.line;
    auto emit = [&](Ins i) {
      i.line = line;
      int v = f.make(std::move(i), loop.P);
      auto& code = f.blocks[loop.P].code;
      std::swap(code[code.size() - 2], code.back());
      return v;
    };
    int packed = emit({.op = ir::HELPER, .sub = H_SUM32, .args = {address, start, limit, initial}});
    int shift = emit({.op = ir::CONST, .flags = 2, .k = 32});
    int done = emit({.op = ir::IBIN, .sub = O_SHR, .flags = 2, .a = packed, .b = shift});
    f.ins[counter].args[entry] = emit({.op = ir::IADD, .a = start, .b = done});
    f.ins[sum].args[entry] = emit({.op = ir::IBIN, .sub = (uint8_t)type, .a = packed, .b = packed});
    if (::verbose) fprintf(stderr, "[wika] opt: the sum at line %d vectorized (%s)\n", line & 0xffffff, type == O_U32 ? "u32" : "i32");
    return true;
  }
  // A loop whose one push (flags 1, bytes first, its value unused) is onto a list from before the loop, with
  // nothing else in it that could change the list (no call; only stores, pure operations, tests, safepoints): the
  // bytes' end is loaded before the loop (LISTEND) and carried in a phi, each push taking it and making the next.
  // Each push still stores the end, so the list is as it was at any way out; this only drops the reload, which
  // waits on the last iteration's store (sieve's fill).
  bool pushEnds() {
    reach();
    std::vector<int> uses(f.ins.size(), 0);
    for (size_t v = 1; v < f.ins.size(); v++) {
      if (f.fwd[v] >= 0) continue;
      Ins& i = f.ins[v];
      if (i.a > 0) uses[R(i.a)]++;
      if (i.b > 0) uses[R(i.b)]++;
      for (int a : i.args) if (a > 0) uses[R(a)]++;
    }
    bool any = false;
    for (int e : rpo) {
      Loop L;
      if (!loopAt(e, L)) continue;
      int push = -1;
      bool ok = true;
      for (size_t b = 0; b < L.in.size() && ok; b++) {
        if (!L.in[b]) continue;
        for (int v : f.blocks[b].code) {
          if (f.fwd[v] >= 0) continue;
          Ins& i = f.ins[v];
          if (i.op == ir::LISTPUSH) { ok = ok && push < 0, push = v; continue; }
          // (REENTER: wasm's way into OSR code goes on here untouched, or leaves the frame)
          bool fine = pure(i) || i.op == ir::SETELEM || i.op == ir::SETSLOT || i.op == ir::VECSET || i.op == ir::GSTORE || i.op == ir::JMP || i.op == ir::REENTER ||
                      (i.op == ir::BRANCH && (i.sub != ir::C_CMP || i.flags == 3));
          if (!fine) { ok = false; break; }
        }
      }
      if (!ok || push < 0) continue;
      Ins& p = f.ins[push];
      int l = R(p.a), pb = p.block;
      if (!(p.flags & 1) || !p.sub || !p.args.empty() || uses[push] || isConst(l) || !everyIteration(L, pb)) continue;
      int lb = f.ins[l].block;
      if (lb < 0 || lb >= (int)rpoAt.size() || L.in[lb] || !dominates(lb, L.H)) continue;
      auto& hp = f.blocks[L.H].preds;
      int q = -1, outside = 0;
      for (int pr : hp) if (std::find(L.latches.begin(), L.latches.end(), pr) == L.latches.end()) q = pr, outside++;
      if (outside != 1 || q < 0 || f.ins[f.blocks[q].code.back()].op != ir::JMP) continue;
      // the end before the loop, in q before its jump
      Ins le{.op = ir::LISTEND, .a = l};
      le.block = q, le.line = p.line;
      f.ins.push_back(le), f.fwd.push_back(-1);
      int e0 = (int)f.ins.size() - 1;
      auto& qc = f.blocks[q].code;
      qc.insert(qc.end() - 1, e0);
      Ins ph{.op = ir::PHI};
      ph.block = L.H, ph.line = p.line;
      for (int pr : hp) ph.args.push_back(pr == q ? e0 : push);
      f.ins.push_back(ph), f.fwd.push_back(-1);
      int phv = (int)f.ins.size() - 1;
      auto& hc = f.blocks[L.H].code;
      hc.insert(hc.begin(), phv);
      f.ins[push].args = {phv};
      any = true;
    }
    return any;
  }
  // A loop that only pushes one value onto a list (`for i in a..n { xs.push(v) }`: its counter raw, the list checked,
  // v from before it) pushes them all at once (H_FILL, as memset): the push becomes the helper's call, for n - i of
  // them, and the step makes the counter n, so the loop goes round once (a resume or REENTER in it sees i = n too).
  bool fillLoops() {
    reach();
    std::vector<int> uses(f.ins.size(), 0);
    for (size_t v = 1; v < f.ins.size(); v++) {
      if (f.fwd[v] >= 0) continue;
      Ins& i = f.ins[v];
      if (i.a > 0) uses[R(i.a)]++;
      if (i.b > 0) uses[R(i.b)]++;
      for (int a : i.args) if (a > 0) uses[R(a)]++;
    }
    bool any = false;
    std::vector<char> none(f.ins.size(), 0);
    for (int e : rpo) {
      Loop L;
      if (!loopAt(e, L) || L.latches.size() != 1) continue;
      int tv = f.blocks[L.H].code.back();
      Ins& t = f.ins[tv];
      int ph = -1, nphis = 0;
      for (int v : f.blocks[L.H].code) if (f.fwd[v] < 0 && f.ins[v].op == ir::PHI) ph = v, nphis++;
      if (nphis != 1 || t.op != ir::BRANCH || t.sub != ir::C_ICMP || (t.flags & 2) || t.k != O_LT || R(t.a) != ph || !invariant(L, t.b, none)) continue;
      int body = f.blocks[L.H].succ[0], out = f.blocks[L.H].succ[1];
      if (body < 0 || out < 0 || !L.in[body] || L.in[out]) continue;
      Ins& phi = f.ins[ph];
      auto& hp = f.blocks[L.H].preds;
      int latch = L.latches[0], step = -1;
      for (size_t j = 0; j < hp.size(); j++) if (hp[j] == latch) step = R(phi.args[j]);
      if (step <= 0 || f.ins[step].op != ir::IADD || R(f.ins[step].a) != ph || !isConst(R(f.ins[step].b)) || f.ins[R(f.ins[step].b)].k != 1) continue;
      int push = -1;
      bool ok = true;
      for (size_t b = 0; b < L.in.size() && ok; b++) {
        if (!L.in[b]) continue;
        for (int v : f.blocks[b].code) {
          if (f.fwd[v] >= 0 || v == tv) continue;
          Ins& i = f.ins[v];
          if (i.op == ir::LISTPUSH) { ok = ok && push < 0, push = v; continue; }
          bool fine = i.op == ir::REENTER || (i.op == ir::BRANCH ? i.sub == ir::C_POLL : pure(i));
          if (!fine) { ok = false; break; }
        }
      }
      if (!ok || push < 0) continue;
      Ins& p = f.ins[push];
      if (!(p.flags & 1) || !p.args.empty() || uses[push] || !everyIteration(L, p.block) || !invariant(L, p.a, none) || !invariant(L, p.b, none)) continue;
      int n = R(t.b);
      p = Ins{.op = ir::HELPER, .sub = H_FILL, .block = p.block, .line = p.line, .args = {R(p.a), R(p.b), ph, n}};
      f.fwd[step] = n;
      any = true;
    }
    return any;
  }
  // Loops over f64s, several iterations at once: a loop whose counter is a raw integer going up by 1 while below a
  // bound it doesn't change (intIndices), with its bounds checks gone to its entry, whose body is one way through of
  // element reads and writes at the counter, arithmetic (+ - * /, negation, sqrt) on them and on numbers from before
  // it, and its safepoint, gets a VLOOP before it: the iterations it can, a vector at a time (each lane's arithmetic
  // the scalar code's, so the same bits), from where the loop starts; the loop then starts where VLOOP stopped. VLOOP
  // stops at a safepoint's request (the loop's own then runs), and does nothing when a buffer written overlaps
  // another (lower_x64.h). Values made in the body may not be used past it (a sum: its adds' order is its bits).
  bool vectorize() {
    reach();
    // a jump alone into each loop's head, for VLOOP (intIndices' checks at a loop's entry go straight into its head)
    for (size_t e = 0, nb = f.blocks.size(); e < nb; e++) {
      if (!reachable[e] || f.blocks[e].code.empty()) continue;
      Ins& t = f.ins[f.blocks[e].code.back()];
      if (t.op != ir::BRANCH || t.sub != ir::C_ENTRY) continue;
      int prev = (int)e, cur = f.blocks[e].succ[0];
      for (int steps = 0; cur >= 0 && steps < 64; steps++) {
        bool back = false;
        for (int p : f.blocks[cur].preds) back |= p != prev && reachable[p] && dominates(cur, p);
        if (back) break;
        prev = cur, cur = f.blocks[cur].succ[0];
      }
      if (cur < 0 || prev == (int)e || f.ins[f.blocks[prev].code.back()].op == ir::JMP) continue;
      int n = f.newBlock(true, true);
      f.blocks[n].cold = f.blocks[n].generic = false;
      f.make({.op = ir::JMP}, n);
      f.blocks[n].succ[0] = cur, f.blocks[n].preds = {prev}, f.blocks[prev].succ[0] = n;
      for (int& p : f.blocks[cur].preds) if (p == prev) p = n;
    }
    reach(), prune();  // (phi arguments from edges folded away)
    types();
    bool any = false;
    size_t nb0 = f.blocks.size();
    std::vector<char> none(f.ins.size(), 0);
    for (size_t e = 0; e < nb0; e++) {
      Loop L;
      if (!loopAt((int)e, L) || L.latches.size() != 1) continue;
      if (vectorSums && vectorizeSum(L, none)) { any = true; continue; }
      if (!vectorLanes) continue;
      auto& hc = f.blocks[L.H].code;
      Ins& t = f.ins[hc.back()];
      if (t.op != ir::BRANCH || t.sub != ir::C_ICMP || (t.flags & 2)) continue;
      int body = f.blocks[L.H].succ[0], out = f.blocks[L.H].succ[1];
      if (body < 0 || out < 0 || !L.in[body] || L.in[out]) continue;
      int p = -1;
      bool simpleHead = true;
      for (int u : hc) {
        if (f.fwd[u] >= 0 || u == hc.back()) continue;
        const Ins& i = f.ins[u];
        if (i.op == ir::PHI && p < 0) p = u;
        else if (i.op != ir::FOFI || R(i.a) != p) simpleHead = false;
      }
      if (p < 0 || !simpleHead) continue;
      int bound = t.k == O_LT && R(t.a) == p ? R(t.b) : t.k == O_GT && R(t.b) == p ? R(t.a) : -1;
      if (bound < 0 || !invariant(L, bound, none)) continue;
      auto& preds = f.blocks[L.H].preds;
      int ip = int(std::find(preds.begin(), preds.end(), L.P) - preds.begin()), il = 1 - ip;
      Ins& ph = f.ins[p];
      if (preds.size() != 2 || ph.args.size() != 2) continue;
      int step = R(ph.args[il]);
      if (f.ins[step].op != ir::IADD || R(f.ins[step].a) != p || !isConst(R(f.ins[step].b)) || f.ins[R(f.ins[step].b)].k != 1) continue;
      auto wordType = [](const Ins& i) { return i.sub == 'i' || i.sub == 'u'; };
      auto rawConstant = [&](int v) -> const Ins* {
        if (v <= 0) return nullptr;
        const Ins& i = f.ins[R(v)];
        return i.op == ir::CONST && i.ty == ir::ANY ? &i : nullptr;
      };
      auto extension = [&](auto&& self, int v, int depth) -> int {
        if (v <= 0 || depth == 0) return 0;
        const Ins& i = f.ins[R(v)];
        if (i.op == ir::IBIN && (i.sub == O_I32 || i.sub == O_U32)) return i.sub;
        if (i.op == ir::F32BITS) return O_U32;
        if (i.op == ir::ELEM && wordType(i)) return i.sub == 'i' ? O_I32 : O_U32;
        if (i.op == ir::INTOF && i.sub) return i.sub;
        if (i.op == ir::INTOF || i.op == ir::FOFI) return self(self, i.a, depth - 1);
        if (i.op != ir::PHI || i.args.empty() || i.block == L.H) return 0;
        int sign = self(self, i.args[0], depth - 1);
        for (int a : i.args) if (self(self, a, depth - 1) != sign) return 0;
        return sign;
      };
      auto wordExtension = [&](int v) { return extension(extension, v, 6); };
      auto wordBounds = [&](const Ins& t) {
        const Ins* bound = rawConstant(t.b);
        return bufferOnlyVectors && (t.flags & 1) && bound && bound->k >= 4294967296ll && wordExtension(t.a) == O_U32;
      };
      // the body: the blocks from the head's true way to the latch, by the ways a vector of iterations may take: no
      // way round but the latch's, no way out but where a check fails (the safepoint's, an epoch's, a number's: the
      // loop's own iterations take those). Ways that part (a compare of numbers) and meet again: each lane goes both
      // ways, under the mask of the way it really takes (a store there keeps the other lanes' numbers), and a phi
      // where they meet takes each lane's from its way. A list's way when its numbers are not bytes (List::bits null:
      // VLOOP checks it first) is the only one taken.
      auto ways = [&](int b) -> std::vector<int> {
        const Ins& t = f.ins[f.blocks[b].code.back()];
        int s0 = f.blocks[b].succ[0], s1 = f.blocks[b].succ[1];
        if (t.op == ir::JMP) return {s0};
        if (t.op != ir::BRANCH) return {};
        switch (t.sub) {
          case ir::C_POLL: case ir::C_EPOCH: case ir::C_ISNUM: return {s0};
          case ir::C_INBOUNDS: return wordBounds(t) ? std::vector<int>{s0} : std::vector<int>{};
          case ir::C_CMP: return t.flags == 3 && t.k >= O_EQ && t.k <= O_GE ? std::vector<int>{s0, s1} : std::vector<int>{};
          case ir::C_TRUTHY: return {s0, s1};
          case ir::C_NONZERO: {
            int a = R(t.a);
            if (f.ins[a].op != ir::LISTBASE || f.ins[a].sub != 1 || !invariant(L, a, none)) return {};
            return {t.flags & 1 ? s0 : s1};  // (flags 1: true when zero)
          }
          default: return {};
        }
      };
      std::vector<char> inR(f.blocks.size(), 0);
      std::vector<int> order, stack{body};
      bool ok = true;
      inR[body] = 1;
      while (!stack.empty() && ok) {
        int b = stack.back();
        stack.pop_back();
        ok = order.size() + stack.size() < 256;
        order.push_back(b);
        auto w = ways(b);
        if (w.empty()) ok = false;
        for (int s : w)
          if (s < 0 || !L.in[s]) ok = false;
          else if (s != L.H && !inR[s]) inR[s] = 1, stack.push_back(s);
      }
      if (!ok) continue;
      // the ways taken into each block (from blocks of the body; others are never taken by a vector of iterations)
      std::vector<std::vector<int>> from(f.blocks.size());
      for (int b : order)
        for (int s : ways(b))
          if (s != L.H && std::find(from[s].begin(), from[s].end(), b) == from[s].end()) from[s].push_back(b);
      {  // each block after its predecessors
        std::vector<int> need(f.blocks.size(), 0), ready{body}, sorted;
        for (int b : order) need[b] = b == body ? 0 : (int)from[b].size();
        if (!from[body].empty()) continue;
        while (!ready.empty()) {
          int b = ready.back();
          ready.pop_back();
          sorted.push_back(b);
          for (int s : ways(b))
            if (s != L.H && --need[s] == 0) ready.push_back(s);
        }
        if (sorted.size() != order.size()) continue;
        order = sorted;
      }
      // run each iteration: every way from the body's start to the latch goes through it
      auto always = [&](int x) {
        if (x == body) return true;
        std::vector<char> seen(f.blocks.size(), 0);
        std::vector<int> st{body};
        seen[body] = 1;
        while (!st.empty()) {
          int b = st.back();
          st.pop_back();
          if (b == L.latches[0]) return false;
          for (int s : ways(b))
            if (s != L.H && s != x && !seen[s]) seen[s] = 1, st.push_back(s);
        }
        return true;
      };
      ir::VLoop vl;
      std::vector<std::pair<int, int>> bases;  // address and stride shift
      std::vector<int> invs;
      std::vector<char> inBody(f.ins.size(), 0), mask, numv;  // mask: the node is a mask (each lane all ones or all
                                                              // zeros); numv: a number's (not a list's value unchecked)
      std::vector<int> zeros, nums;  // lists' bits, which VLOOP checks are null; values from before the loop it checks
                                     // are numbers
      std::map<std::pair<int, int>, int> loaded;  // base and offset -> its element's node, since the last store
      std::map<int, AffineIndex> subscripts{{p, {1, 0}}};
      int boxedCounter = -1;
      for (int u : hc)
        if (f.ins[u].op == ir::FOFI && R(f.ins[u].a) == p) boxedCounter = u;
      std::map<int, int> node;  // value -> its node
      using VN = ir::VNode;
      auto add = [&](VN n, bool m = false, bool num = true) { vl.nodes.push_back(n), mask.push_back(m), numv.push_back(!m && num); return (int)vl.nodes.size() - 1; };
      auto baseOf = [&](int v, int shift = 0) {
        auto base = std::pair{R(v), shift};
        auto at = std::find(bases.begin(), bases.end(), base);
        if (at != bases.end()) return int(at - bases.begin());
        bases.push_back(base);
        return int(bases.size()) - 1;
      };
      auto trackSubscript = [&](int v, const Ins& i) {
        if (!bufferOnlyVectors) return false;
        // The scalar resume may still use the original boxed subscript.
        if (i.op == ir::FBIN && boxedCounter >= 0 && affineIndex(v, boxedCounter)) return true;
        if ((i.op != ir::IADD && !(i.op == ir::IBIN && i.sub == O_MUL)) ||
            (i.op == ir::IADD && (i.flags & 1))) return false;
        for (auto [a, b] : {std::pair{R(i.a), R(i.b)}, std::pair{R(i.b), R(i.a)}}) {
          auto at = subscripts.find(a);
          const Ins* c = rawConstant(b);
          if (at == subscripts.end() || !c || c->k < 0 || c->k > 4) continue;
          AffineIndex ix = at->second;
          if (i.op == ir::IADD) ix.offset += c->k;
          else ix.stride *= c->k, ix.offset *= c->k;
          if ((ix.stride == 1 || ix.stride == 2 || ix.stride == 4) && ix.offset < 4) {
            subscripts.emplace(v, ix);
            return true;
          }
        }
        return false;
      };
      auto capture = [&](int v) {
        int k = int(std::find(invs.begin(), invs.end(), v) - invs.begin());
        if (k == (int)invs.size()) invs.push_back(v);
        return k;
      };
      auto operand = [&](int v, bool m = false) -> int {
        v = R(v);
        if (auto it = node.find(v); it != node.end()) return mask[it->second] == m ? it->second : (ok = false, -1);
        if (inBody[v] || m) return ok = false, -1;
        VN n;
        if (isConst(v)) {
          if (ty[v] != ir::NUM && f.ins[v].ty != ir::NUM) return ok = false, -1;
          n = {.op = VN::CONST, .k = v ? f.ins[v].k : 0};
        } else {
          if (ty[v] != ir::NUM || !invariant(L, v, none)) return ok = false, -1;
          const Ins& cap = f.ins[v];
          n = {.op = VN::INV, .sub = uint8_t(cap.op == ir::FROUND || (cap.op == ir::ELEM && cap.sub == 'f')), .k = capture(v)};
        }
        return node[v] = add(n);
      };
      auto num = [&](int v) { int n = operand(v); return n >= 0 && !numv[n] ? (ok = false, -1) : n; };
      auto wordNode = [&](int n) {
        const VN& i = vl.nodes[n];
        return i.op == VN::WCONST || i.op == VN::WINV || i.op == VN::WBIN || i.op == VN::WSEL || i.op == VN::F32BITS ||
               (i.op == VN::LOAD && (i.sub == 'i' || i.sub == 'u'));
      };
      auto word = [&](int v) -> int {
        v = R(v);
        if (auto it = node.find(v); it != node.end()) return wordNode(it->second) ? it->second : (ok = false, -1);
        if (const Ins* c = rawConstant(v)) return node[v] = add({.op = VN::WCONST, .k = (uint32_t)c->k});
        if (!inBody[v] && ty[v] == ir::ANY && invariant(L, v, none) && wordExtension(v))
          return node[v] = add({.op = VN::WINV, .k = capture(v)});
        return ok = false, -1;
      };
      auto compare = [&](int op, int a, int b) {
        int sign = bufferOnlyVectors && (op == O_EQ || op == O_NE) ? wordExtension(a) : 0;
        if (sign && sign == wordExtension(b))
          return add({.op = VN::WCMP, .sub = (uint8_t)op, .a = word(a), .b = word(b)}, true);
        return add({.op = VN::CMP, .sub = (uint8_t)op, .a = num(a), .b = num(b)}, true);
      };
      auto shiftCount = [&](int v) -> int {
        const Ins& i = f.ins[R(v)];
        if (const Ins* c = rawConstant(v); c && (uint64_t)c->k < 32) return (int)c->k;
        if (i.op != ir::IBIN || i.sub != O_BAND) return -1;
        const Ins* a = rawConstant(i.a);
        const Ins* b = rawConstant(i.b);
        return a && b && (uint64_t)(a->k & b->k) < 32 ? (int)(a->k & b->k) : -1;
      };
      int ones = -1;  // all lanes (a mask's not: ~m & ones)
      auto both = [&](int op, int x, int y) {  // masks: -1 is every lane
        if (op == VN::AND && x < 0) return y;
        if (op == VN::AND && y < 0) return x;
        if (op == VN::OR && (x < 0 || y < 0)) return -1;
        if (op == VN::ANDN && y < 0) {
          if (ones < 0) ones = add({.op = VN::CONST, .k = -1});
          y = ones;
        }
        return add({.op = (VN::Op)op, .a = x, .b = y}, true);
      };
      std::vector<int> bmask(f.blocks.size(), -1);
      std::map<std::pair<int, int>, int> emask;  // (from, to) -> the lanes that go that way
      auto em = [&](int q, int b) { auto it = emask.find({q, b}); return it == emask.end() ? (ok = false, -1) : it->second; };
      int stores = 0;
      for (int b : order) {
        if (!always(b)) {
          int m = -2;
          for (int q : from[b]) m = m == -2 ? em(q, b) : both(VN::OR, m, em(q, b));
          if (m == -2) ok = false;
          bmask[b] = m;
        }
        int next[2] = {-1, -1}, cond = -1;
        for (int u : f.blocks[b].code) {
          if (f.fwd[u] >= 0) continue;
          Ins& i = f.ins[u];
          if (i.op == ir::CONST) continue;  // (made where used)
          inBody[u] = 1;
          if (i.op == ir::JMP) next[0] = f.blocks[b].succ[0];
          else if (i.op == ir::BRANCH && i.sub == ir::C_POLL) {
            next[0] = f.blocks[b].succ[0];
            if (f.blocks[b].succ[1] >= 0 && L.in[f.blocks[b].succ[1]]) ok = false;
          } else if (i.op == ir::BRANCH && i.sub == ir::C_EPOCH) {
            next[0] = f.blocks[b].succ[0];
            if ((bufferOnlyVectors || !(i.flags & 1)) &&
                std::find(vl.epochs.begin(), vl.epochs.end(), i.k) == vl.epochs.end()) vl.epochs.push_back(i.k);
          } else if (i.op == ir::BRANCH && i.sub == ir::C_INBOUNDS && wordBounds(i)) {
            next[0] = f.blocks[b].succ[0];
          } else if (i.op == ir::BRANCH && i.sub == ir::C_CMP && i.flags == 3 && i.k >= O_EQ && i.k <= O_GE) {
            cond = compare(i.k, i.a, i.b);
            next[0] = f.blocks[b].succ[0], next[1] = f.blocks[b].succ[1];
          } else if (i.op == ir::BRANCH && i.sub == ir::C_TRUTHY) {
            cond = operand(i.a, true);
            next[0] = f.blocks[b].succ[0], next[1] = f.blocks[b].succ[1];
          } else if (i.op == ir::BRANCH && i.sub == ir::C_ISNUM && !inBody[R(i.a)] && !node.count(R(i.a)) && invariant(L, R(i.a), none)) {
            if (std::find(nums.begin(), nums.end(), R(i.a)) == nums.end()) nums.push_back(R(i.a));  // (checked first)
            next[0] = f.blocks[b].succ[0];
          } else if (i.op == ir::BRANCH && i.sub == ir::C_ISNUM) {  // (before any store: VLOOP stops before the vector)
            int n = operand(i.a);
            if (stores || n < 0) ok = false;
            else add({.op = VN::CHECK, .a = n}, false, false), numv[n] = 1, next[0] = f.blocks[b].succ[0];
          } else if (i.op == ir::BRANCH && i.sub == ir::C_NONZERO) {
            next[0] = ways(b)[0];
            if (std::find(zeros.begin(), zeros.end(), R(i.a)) == zeros.end()) zeros.push_back(R(i.a));
          } else if (u == step || i.op == ir::REENTER || trackSubscript(u, i)) continue;
          // Wasm reentry takes the boxed counter. Leave its conversion to the scalar tail.
          else if (i.op == ir::FOFI && (R(i.a) == p || R(i.a) == step)) continue;
          else if (i.op == ir::NUMOF && std::find(nums.begin(), nums.end(), R(i.a)) != nums.end()) {
            int v = R(i.a), k = int(std::find(invs.begin(), invs.end(), v) - invs.begin());
            if (k == (int)invs.size()) invs.push_back(v);
            node[u] = node.count(v) ? node[v] : (node[v] = add({.op = VN::INV, .k = k}));
          } else if (i.op == ir::NUMOF) {
            auto it = node.find(R(i.a));
            if (it == node.end() || !numv[it->second]) ok = false;
            else node[u] = it->second;
          }
          else if (i.op == ir::BIN && i.flags == 3 && i.sub >= O_EQ && i.sub <= O_GE)
            node[u] = compare(i.sub, i.a, i.b);
          else if (i.op == ir::PHI) {
            auto& ps = f.blocks[b].preds;
            if (ps.size() != i.args.size()) { ok = false; break; }
            int v = -2;  // (a number if each way's is)
            for (size_t k = ps.size(); k-- > 0;) {
              if (std::find(from[b].begin(), from[b].end(), ps[k]) == from[b].end()) continue;
              auto found = node.find(R(i.args[k]));
              bool masked = found != node.end() && mask[found->second];
              int x = operand(i.args[k], masked), m = em(ps[k], b);
              if (!ok) break;
              if (v == -2 || m < 0) v = x;
              else {
                if (mask[v] != masked) { ok = false; break; }
                auto op = bufferOnlyVectors && wordNode(x) && wordNode(v) ? VN::WSEL : VN::SEL;
                v = add({.op = op, .a = m, .b = x, .c = v}, masked, numv[x] && numv[v]);
              }
            }
            if (v < 0) ok = false;
            else node[u] = v;
          } else if (i.op == ir::ELEM) {  // a buffer's numbers, or a list's values (numbers once a check says so)
            auto ix = subscripts.find(R(i.b));
            if (!strchr("dfiub", i.sub) || !(i.flags & 1) || ix == subscripts.end() || !invariant(L, i.a, none)) ok = false;
            else {
              auto [stride, offset] = ix->second;
              if ((stride != 1 || offset != 0) && (!wordType(i) || offset >= stride)) { ok = false; break; }
              uint8_t shift = std::countr_zero((uint64_t)stride);
              int k = baseOf(i.a, shift);
              auto [at, fresh] = loaded.try_emplace({k, (int)offset}, -1);
              if (fresh) at->second = add({.op = VN::LOAD, .sub = i.sub, .k = k, .strideShift = shift, .offset = (uint8_t)offset}, false, i.sub != 0);
              node[u] = at->second;
            }
          } else if (i.op == ir::SETELEM) {  // (a number in a list's values: no write barrier)
            bool intStore = bufferOnlyVectors && wordType(i) && bmask[b] < 0;
            if ((!strchr("df", i.sub) && !intStore) || (i.sub == 'f' && bmask[b] >= 0 && !bufferOnlyVectors) ||
                !(i.flags & 1) || R(i.b) != p || !invariant(L, i.a, none)) ok = false;
            else {
              int k = baseOf(i.a), m = bmask[b], old = -1;
              if (auto at = loaded.find({k, 0}); bufferOnlyVectors && m >= 0 && at != loaded.end() && vl.nodes[at->second].sub == i.sub) old = at->second;
              add({.op = VN::STORE, .sub = i.sub, .a = intStore ? word(i.args[0]) : num(i.args[0]), .b = old, .c = m, .k = k});
              vl.words |= intStore;
              stores++, loaded.clear();  // another base may refer to the same bytes
            }
          } else if (bufferOnlyVectors && i.op == ir::F32BITS) {
            node[u] = add({.op = VN::F32BITS, .a = num(i.a)});
          } else if (bufferOnlyVectors && i.op == ir::INTOF && wordExtension(u)) {
            node[u] = word(i.a);
          } else if (bufferOnlyVectors && i.op == ir::FOFI && wordExtension(i.a)) {
            node[u] = word(i.a);
          } else if (bufferOnlyVectors && i.op == ir::IBIN) {
            if (i.sub == O_U32 || i.sub == O_I32) node[u] = word(i.a);
            else if (i.sub == O_SHL || i.sub == O_SHR) {
              int count = shiftCount(i.b), extension = wordExtension(i.a);
              if (count < 0 || (i.sub == O_SHR && !extension)) ok = false;
              else {
                int a = word(i.a);
                int shift = count | (i.sub == O_SHR && extension == O_I32 ? 32 : 0);
                node[u] = count ? add({.op = VN::WBIN, .sub = i.sub, .a = a, .k = shift}) : a;
              }
            } else if (i.sub <= O_MUL || i.sub == O_BAND || i.sub == O_BOR || i.sub == O_BXOR)
              node[u] = add({.op = VN::WBIN, .sub = i.sub, .a = word(i.a), .b = word(i.b)});
            else ok = false;
          } else if (i.op == ir::FROUND) node[u] = add({.op = VN::ROUND, .a = num(i.a)});
          else if (i.op == ir::FBIN && i.sub <= O_DIV) node[u] = add({.op = VN::BIN, .sub = i.sub, .a = num(i.a), .b = num(i.b)});
          else if (i.op == ir::FNEG) node[u] = add({.op = VN::NEG, .a = num(i.a)});
          else if (i.op == ir::FSQRT) node[u] = add({.op = VN::SQRT, .a = num(i.a)});
          else if (bufferOnlyVectors && i.op == ir::FFLOOR) node[u] = add({.op = VN::FLOOR, .a = num(i.a)});
          else ok = false;
          if (!ok) break;
        }
        if (!ok) break;
        if (next[0] < 0 || (cond >= 0 && (next[1] < 0 || next[1] == next[0]))) { ok = false; break; }
        if (next[0] == L.H || next[1] == L.H) {
          if (!(ok = b == L.latches[0] && cond < 0)) break;
          continue;
        }
        for (int w = 0; w < 2 && next[w] >= 0; w++)
          if (!inR[next[w]]) ok = false;
          else emask[{b, next[w]}] = cond < 0 ? bmask[b] : w == 0 ? both(VN::AND, bmask[b], cond) : both(VN::ANDN, cond, bmask[b]);
        if (!ok) break;
      }
      if (!ok || !stores) continue;
      // nothing past the body uses what it makes (but the counter's step); a way out of it (a check failing) is the
      // loop's own iterations', after VLOOP
      for (size_t b = 0; b < f.blocks.size() && ok; b++)
        for (int u : f.blocks[b].code) {
          if (!reachable[b] || f.fwd[u] >= 0 || inBody[u] || dominates(body, (int)b)) continue;
          auto bad = [&](int a) { a = R(a); if (a >= 0 && inBody[a] && a != step) ok = false; };
          Ins& i = f.ins[u];
          if (i.a >= 0) bad(i.a);
          if (i.b >= 0) bad(i.b);
          for (size_t k = 0; k < i.args.size(); k++)  // (a phi's: at the end of that predecessor)
            if (i.op != ir::PHI || k >= f.blocks[b].preds.size() || !dominates(body, f.blocks[b].preds[k])) bad(i.args[k]);
        }
      if (!ok) continue;
      {  // only what the stores need
        size_t n = vl.nodes.size();
        std::vector<char> need(n, 0);
        for (size_t j = n; j-- > 0;) {
          const VN& d = vl.nodes[j];
          if (!need[j] && d.op != VN::STORE && d.op != VN::CHECK) continue;
          need[j] = 1;
          for (int o : {d.a, d.b, d.c}) if (o >= 0) need[o] = 1;
        }
        std::vector<int> to(n, -1);
        std::vector<VN> kept;
        for (size_t j = 0; j < n; j++)
          if (need[j]) {
            VN d = vl.nodes[j];
            for (int* o : {&d.a, &d.b, &d.c}) if (*o >= 0) *o = to[*o];
            to[j] = (int)kept.size(), kept.push_back(d);
          }
        vl.nodes = std::move(kept);
      }
      if (bases.size() > 4 || invs.size() > 8) continue;
      vl.nbase = (int)bases.size(), vl.nzero = (int)zeros.size(), vl.nnum = (int)nums.size();
      bool bitcast = std::any_of(vl.nodes.begin(), vl.nodes.end(), [](const VN& v) { return v.op == VN::F32BITS; });
      bool rounded = std::any_of(vl.nodes.begin(), vl.nodes.end(), [](const VN& v) { return v.op == VN::ROUND; });
      if ((!vl.words || bitcast) && singlePrecision(vl, bufferOnlyVectors)) vl.single = true;
      else if (bitcast || rounded) continue;
      if (vl.nodes.size() > 64) continue;
      if (staticBufferVectors && !vl.words && !vl.single &&
          std::any_of(vl.nodes.begin(), vl.nodes.end(), [](const VN& n) {
            return (n.op == VN::LOAD || n.op == VN::STORE) && n.sub != 'd';
          })) continue;
      if (bufferOnlyVectors) {
        if (!vl.bufferOnly() || invs.size() > 4) continue;
        const auto slots = vl.registerSlots();
        bool interleaved = std::any_of(vl.nodes.begin(), vl.nodes.end(), [](const VN& n) { return n.strideShift; });
        if (*std::max_element(slots.begin(), slots.end()) >= (interleaved ? 18 : 22)) continue;
      }
      // VLOOP at the end of P; the loop starts where it stops
      std::vector<int> args{R(ph.args[ip]), bound};
      for (auto [address, shift] : bases) args.push_back(address);
      for (int v : invs) args.push_back(v);
      for (int v : zeros) args.push_back(v);
      for (int v : nums) args.push_back(v);
      int line = t.line;
      int vlp = f.make({.op = ir::VLOOP, .ty = ir::ANY, .k = (int64_t)f.vloops.size(), .args = args}, L.P);
      auto& pc = f.blocks[L.P].code;
      std::swap(pc[pc.size() - 1], pc[pc.size() - 2]);  // (before P's jump)
      f.vloops.push_back(std::move(vl));
      f.ins[p].args[ip] = vlp;
      any = true;
      if (::verbose)
        fprintf(stderr, "[wika] opt: the loop at line %d vectorized (%s)\n", line & 0xffffff,
                f.vloops.back().words ? (f.vloops.back().single ? "f32/i32" : "i32") : f.vloops.back().single ? "f32" : "f64");
    }
    if (any) reach();
    return any;
  }
  // A single-precision operation may replace a double operation when its inputs already fit in f32
  // and every use of its result rounds it before another operation consumes it.
  static bool singlePrecision(ir::VLoop& loop, bool masks) {
    using VN = ir::VNode;
    if (loop.nzero || loop.nnum) return false;
    enum Lane { Mask, Word, Float, Single };
    std::vector<Lane> kind(loop.nodes.size(), Mask);
    auto number = [&](int lane) { return kind[lane] == Float || kind[lane] == Single; };
    for (size_t i = 0; i < loop.nodes.size(); ++i) {
      const VN& n = loop.nodes[i];
      switch (n.op) {
        case VN::LOAD:
          if (n.sub == 'f') kind[i] = Single;
          else if (loop.words && (n.sub == 'i' || n.sub == 'u')) kind[i] = Word;
          else return false;
          break;
        case VN::STORE:
          if (n.sub == 'f') {
            if (!number(n.a) || (n.c >= 0 && !masks)) return false;
          } else if (!loop.words || (n.sub != 'i' && n.sub != 'u') || kind[n.a] != Word || n.c >= 0) return false;
          break;
        case VN::INV: kind[i] = n.sub ? Single : Float; break;
        case VN::CONST: {
          if (n.k == -1) break;  // all-ones mask
          double value = std::bit_cast<double>((uint64_t)n.k);
          kind[i] = (double)(float)value == value ? Single : Float;
          break;
        }
        case VN::ROUND:
          if (!number(n.a)) return false;
          kind[i] = Single;
          break;
        case VN::NEG: case VN::FLOOR:
          if (kind[n.a] != Single) return false;
          kind[i] = Single;
          break;
        case VN::BIN:
          if (kind[n.a] != Single || kind[n.b] != Single) return false;
          kind[i] = Float;
          break;
        case VN::SQRT:
          if (kind[n.a] != Single) return false;
          kind[i] = Float;
          break;
        case VN::CMP:
          if (!masks || kind[n.a] != Single || kind[n.b] != Single) return false;
          break;
        case VN::AND: case VN::ANDN: case VN::OR:
          if (!masks) return false;
          break;
        case VN::SEL:
          if (!masks) return false;
          if (number(n.b) && number(n.c)) kind[i] = kind[n.b] == Single && kind[n.c] == Single ? Single : Float;
          else if (kind[n.b] != Mask || kind[n.c] != Mask) return false;
          break;
        case VN::WCONST: case VN::WINV: case VN::WBIN: case VN::WSEL:
          if (!loop.words) return false;
          kind[i] = Word;
          break;
        case VN::WCMP:
          if (!loop.words) return false;
          break;
        case VN::F32BITS:
          // A boxed f32 load or rounding step presents a canonical NaN on
          // Wasm. Leave other producers to scalar code when their NaN sign
          // or payload may be observable through the bitcast.
          if (!loop.words || kind[n.a] != Single ||
              (loop.nodes[n.a].op != VN::LOAD && loop.nodes[n.a].op != VN::ROUND)) return false;
          kind[i] = Word;
          break;
        default: return false;
      }
    }
    std::vector<int> index(loop.nodes.size());
    std::vector<VN> kept;
    for (size_t i = 0; i < loop.nodes.size(); ++i) {
      VN node = loop.nodes[i];
      if (node.op == VN::ROUND) {
        index[i] = index[node.a];
        continue;
      }
      if (node.a >= 0) node.a = index[node.a];
      if (node.b >= 0) node.b = index[node.b];
      if (node.c >= 0) node.c = index[node.c];
      index[i] = (int)kept.size();
      kept.push_back(node);
    }
    loop.nodes = std::move(kept);
    return true;
  }
  // A branch on a phi, alone in its block (an element read's two ways meeting, then a test of it): each way that
  // jumps there tests its own value instead, and goes straight on. A test of a byte read (true or false) for truth
  // is then a test of the byte (ELEM flags 2: the byte itself).
  bool threadBranches() {
    reach();
    std::vector<int> uses(f.ins.size(), 0);
    for (size_t v = 1; v < f.ins.size(); v++) {
      if (f.fwd[v] >= 0) continue;
      Ins& i = f.ins[v];
      if (i.a > 0) uses[R(i.a)]++;
      if (i.b > 0) uses[R(i.b)]++;
      for (int a : i.args) if (a > 0) uses[R(a)]++;
    }
    bool any = false;
    for (size_t b = 0; b < f.blocks.size(); b++) {
      if (!reachable[b] || f.blocks[b].landing) continue;
      auto& code = f.blocks[b].code;
      std::vector<int> live;
      for (int u : code) if (f.fwd[u] < 0) live.push_back(u);
      if (live.size() != 2) continue;
      int p = live[0], t = live[1];
      Ins& br = f.ins[t];
      if (f.ins[p].op != ir::PHI || br.op != ir::BRANCH || R(br.a) != p || br.b >= 0 || uses[p] != 1) continue;
      if (br.sub != ir::C_TRUTHY && br.sub != ir::C_NONNIL && br.sub != ir::C_NONZERO && br.sub != ir::C_NEBITS) continue;
      auto& B = f.blocks[b];
      int s0 = B.succ[0], s1 = B.succ[1];
      if (s0 < 0 || s1 < 0 || s0 == s1 || f.ins[p].args.size() != B.preds.size()) continue;
      bool ok = true;
      for (int q : B.preds)
        ok = ok && reachable[q] && f.blocks[q].succ[1] < 0 && f.blocks[q].succ[0] == (int)b && f.ins[f.blocks[q].code.back()].op == ir::JMP &&
             std::count(B.preds.begin(), B.preds.end(), q) == 1;
      if (!ok) continue;
      for (size_t k = 0; k < B.preds.size(); k++) {
        int q = B.preds[k], a = R(f.ins[p].args[k]);
        Ins& j = f.ins[f.blocks[q].code.back()];
        // (a constant's bits against k (for x in a list: the end past its length) decide it: a jump)
        if ((br.sub == ir::C_NEBITS || br.sub == ir::C_TRUTHY || br.sub == ir::C_NONNIL) && a >= 0 && isConst(a)) {
          V bits = a ? (V)f.ins[a].k : 0;  // (a raw constant: never a truth test's)
          bool yes = br.sub == ir::C_NEBITS ? bits != (V)br.k : br.sub == ir::C_TRUTHY ? truthy(bits) : bits != NIL;
          int to = yes ? s0 : s1;
          f.blocks[q].succ[0] = to, f.blocks[q].succ[1] = -1;
          auto& ps = f.blocks[to].preds;
          int at = int(std::find(ps.begin(), ps.end(), (int)b) - ps.begin());
          ps.push_back(q);
          for (int u : f.blocks[to].code)
            if (f.ins[u].op == ir::PHI && at < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[at]);
          continue;
        }
        j.op = ir::BRANCH, j.sub = br.sub, j.flags = br.flags, j.a = a, j.b = -1, j.k = br.k;
        f.blocks[q].succ[0] = s0, f.blocks[q].succ[1] = s1;
        for (int s : {s0, s1}) {
          auto& ps = f.blocks[s].preds;
          int at = int(std::find(ps.begin(), ps.end(), (int)b) - ps.begin());
          ps.push_back(q);
          for (int u : f.blocks[s].code)
            if (f.ins[u].op == ir::PHI && at < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[at]);
        }
      }
      for (int s : {s0, s1}) {  // b goes
        auto& ps = f.blocks[s].preds;
        int at = int(std::find(ps.begin(), ps.end(), (int)b) - ps.begin());
        ps.erase(ps.begin() + at);
        for (int u : f.blocks[s].code)
          if (f.ins[u].op == ir::PHI && at < (int)f.ins[u].args.size()) f.ins[u].args.erase(f.ins[u].args.begin() + at);
      }
      B.preds.clear(), B.succ[0] = B.succ[1] = -1;  // (unreachable now: layout leaves it out)
      any = true;
    }
    if (!any) return false;
    reach();
    for (int b : rpo) {  // a byte's truth
      Ins& t = f.ins[f.blocks[b].code.back()];
      if (t.op != ir::BRANCH || t.sub != ir::C_TRUTHY) continue;
      int e = R(t.a);
      Ins& el = f.ins[e];
      if (el.op != ir::ELEM || el.sub != 1 || uses[e] != 1) continue;  // (its one use was the phi's: now this)
      el.flags |= 2, t.sub = ir::C_NONZERO, t.flags = 0;
    }
    return true;
  }
  // An epoch check (pass 1's, before inlined code) whose way on does only arithmetic on values it has (no read, no
  // call, nothing inlined) until it returns: nothing there depends on what a reload may have changed, so it goes.
  bool quietEpochs() {
    reach();
    bool any = false;
    for (int b : rpo) {
      Ins& t = f.ins[f.blocks[b].code.back()];
      if (t.op != ir::BRANCH || t.sub != ir::C_EPOCH || (t.flags & 1) || f.blocks[b].succ[0] < 0) continue;  // (1: pass 2's, before inlined code)
      std::vector<int> work{f.blocks[b].succ[0]};
      std::set<int> seen{work[0]};
      bool ok = true;
      while (ok && !work.empty()) {
        int c = work.back();
        work.pop_back();
        if (f.blocks[c].landing) { ok = false; break; }
        for (int v : f.blocks[c].code) {
          if (f.fwd[v] >= 0) continue;
          Ins& i = f.ins[v];
          switch (i.op) {
            case ir::CONST: case ir::PHI: case ir::FBIN: case ir::FNEG: case ir::FSQRT: case ir::FFLOOR: case ir::FROUND: case ir::FWIDEN: case ir::FMOD: case ir::IBIN: case ir::IADD: case ir::INTOF: case ir::FTOI32: case ir::I32NUM: case ir::FOFI: case ir::NOT:
            case ir::F32R: case ir::F32BITS: case ir::FROMF32BITS: case ir::JMP: case ir::RET: break;
            case ir::NUMOF: ok = ok && (i.flags & 1); break;  // (proven: no check, no way out)
            case ir::BIN: ok = ok && i.flags == 3; break;
            case ir::BRANCH: ok = ok && ((i.sub == ir::C_CMP && i.flags == 3) || i.sub == ir::C_ICMP); break;
            default: ok = false;
          }
        }
        for (int s2 : f.blocks[c].succ) if (s2 >= 0 && seen.insert(s2).second) work.push_back(s2);
      }
      if (ok) fold(b, 0), any = true;
    }
    if (any) reach(), prune();
    // One that no code can have run since the last (each way from it, or from the function's entry): only a poll
    // bumps the epoch, in this thread inside a call, a helper, a poll or a generic operation (fib, inlined in itself:
    // the check before the first inlined fib; it keeps those after a call)
    auto runs = [&](const Ins& i) {
      switch (i.op) {
        case ir::UNDEF: case ir::CONST: case ir::PARAM: case ir::PHI: case ir::FBIN: case ir::FNEG: case ir::FSQRT: case ir::FFLOOR: case ir::FROUND: case ir::FWIDEN: case ir::FMOD: case ir::IBIN: case ir::NOT:
        case ir::ADDI: case ir::IADD: case ir::INTOF: case ir::FTOI32: case ir::I32NUM: case ir::FOFI: case ir::GLOAD: case ir::GSTORE: case ir::NUMOF: case ir::VMLOAD:
        case ir::SLOTS: case ir::GETSLOT: case ir::SETSLOT: case ir::LISTBASE: case ir::LISTLEN: case ir::LISTEND: case ir::ELEM:
        case ir::SETELEM: case ir::BUFBASE: case ir::BUFLEN: case ir::VECBASE: case ir::TSTORE: case ir::TLOAD: case ir::VECLANE: case ir::VECMAKE: case ir::VECSET: case ir::F32R: case ir::F32BITS: case ir::FROMF32BITS: case ir::JMP: case ir::RET: return false;
        case ir::BIN: return i.flags != 3;
        case ir::BRANCH: return i.sub == ir::C_CMP && i.flags != 3;
        default: return true;
      }
    };
    size_t nb = f.blocks.size();
    std::vector<char> ran(nb, 0), out(nb, 0);  // code may have run since the last check: on entering b, leaving it
    for (size_t b = 0; b < nb; b++) ran[b] = b != 0 && f.blocks[b].preds.empty();  // (OSR's entry, a landing)
    for (bool changed = true; changed;) {
      changed = false;
      for (int b : rpo) {
        ir::Block& B = f.blocks[b];
        char r = ran[b];
        for (int p : B.preds) {
          const ir::Block& P = f.blocks[p];
          const Ins& t = f.ins[P.code.back()];
          // (C_POLL's true edge isn't a check: it tests the epoch only if its own poll ran, not after a call's)
          bool checked = t.op == ir::BRANCH && t.sub == ir::C_EPOCH && P.succ[0] == b && P.succ[1] != b;
          r |= checked ? 0 : out[p];
        }
        char o = r;
        for (size_t k = 0; k + 1 < B.code.size() && !o; k++) if (f.fwd[B.code[k]] < 0 && runs(f.ins[B.code[k]])) o = 1;
        if (B.code.size() && runs(f.ins[B.code.back()])) o = 1;
        if (r != ran[b] || o != out[b]) ran[b] = r, out[b] = o, changed = true;
      }
    }
    bool more = false;
    for (int b : rpo) {
      Ins& t = f.ins[f.blocks[b].code.back()];
      if (t.op == ir::BRANCH && t.sub == ir::C_EPOCH && !(t.flags & 1) && f.blocks[b].succ[1] >= 0 && !out[b]) fold(b, 0), more = true;
    }
    if (more) reach(), prune();
    return any || more;
  }
  // Checks of slot reads made as numbers (types(): compared with themselves) in a stretch of code with no effects
  // and no other way out: one test of them all (C_ORDERED: no NaN among them), at the last; the false edge goes to
  // the checks themselves, one by one, out of line (a NaN may be a number), each failing to its own resume point.
  // Until then a value not yet checked meets only arithmetic, which a NaN goes through.
  bool batchChecks() {
    reach();
    auto dcheck = [&](int b) {
      if (b < 0 || !reachable[b] || f.blocks[b].cold || f.blocks[b].landing || f.blocks[b].succ[1] < 0) return false;
      Ins& t = f.ins[f.blocks[b].code.back()];
      if (t.op != ir::BRANCH || !(t.sub == ir::C_ISNUM || (t.sub == ir::C_NEBITS && !isNum((V)t.k)))) return false;
      int a = R(t.a);
      return !isConst(a) && f.ins[a].op == ir::GETSLOT && slotNum.count(a);
    };
    auto quiet = [&](int b) {  // b's code before its end has no effects
      auto& c = f.blocks[b].code;
      for (size_t j = 0; j + 1 < c.size(); j++) {
        Ins& i = f.ins[c[j]];
        if (f.fwd[c[j]] >= 0) continue;
        if (i.op == ir::PHI || !pure(i) || i.op == ir::BRANCH || i.op == ir::JMP) return false;
      }
      return true;
    };
    auto movePred = [&](int s, int from, int to) {  // s's edge from `from` comes from `to` (its phi arguments too)
      auto& ps = f.blocks[s].preds;
      int at = int(std::find(ps.begin(), ps.end(), from) - ps.begin());
      if (at == (int)ps.size()) return;
      ps.erase(ps.begin() + at), ps.push_back(to);
      for (int u : f.blocks[s].code)
        if (f.ins[u].op == ir::PHI && at < (int)f.ins[u].args.size()) {
          int a = f.ins[u].args[at];
          f.ins[u].args.erase(f.ins[u].args.begin() + at), f.ins[u].args.push_back(a);
        }
    };
    std::vector<char> done(f.blocks.size(), 0);
    bool any = false;
    for (int b : std::vector<int>(rpo)) {
      if (done[b] || !dcheck(b)) continue;
      std::vector<int> g{b};  // (through blocks that just go on: a check folded away leaves a jump)
      for (int n = f.blocks[b].succ[0], steps = 0; n >= 0 && n != b && steps < 256 && f.blocks[n].preds.size() == 1 && !done[n] && quiet(n); n = f.blocks[n].succ[0], steps++) {
        bool on = f.blocks[n].succ[1] < 0 && f.ins[f.blocks[n].code.back()].op == ir::JMP;
        if (!on && !dcheck(n)) break;
        if (!on) g.push_back(n);
      }
      for (int x : g) done[x] = 1;
      if (g.size() < 2) continue;
      int last = g.back(), T = f.blocks[last].succ[0];
      std::vector<Ins> checks;
      std::vector<int> fails;
      for (int x : g) {
        checks.push_back(f.ins[f.blocks[x].code.back()]), fails.push_back(f.blocks[x].succ[1]);
        if (x != last) {
          Ins& t = f.ins[f.blocks[x].code.back()];
          t.op = ir::JMP, t.a = t.b = -1, f.blocks[x].succ[1] = -1;
        }
      }
      // the checks one by one, cold
      std::vector<int> D;
      for (size_t j = 0; j < g.size(); j++) {
        int n = f.newBlock(true, true);
        f.blocks[n].cold = true, f.blocks[n].generic = false;
        D.push_back(n);
      }
      for (size_t j = 0; j < g.size(); j++) {
        f.cur = D[j], f.line = checks[j].line;
        Ins c = checks[j];
        f.add({.op = ir::BRANCH, .sub = c.sub, .flags = c.flags, .a = c.a, .k = c.k});
        int next = j + 1 < g.size() ? D[j + 1] : T;
        f.blocks[D[j]].succ[0] = next, f.blocks[D[j]].succ[1] = fails[j];
        if (j + 1 < g.size()) f.blocks[next].preds.push_back(D[j]);
        movePred(fails[j], g[j], D[j]);
      }
      {  // the last one's edge to T: one more (from the last check), with T's phi arguments for `last`
        auto& ps = f.blocks[T].preds;
        int at = int(std::find(ps.begin(), ps.end(), last) - ps.begin());
        ps.push_back(D.back());
        for (int u : f.blocks[T].code)
          if (f.ins[u].op == ir::PHI && at < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[at]);
      }
      Ins& t = f.ins[f.blocks[last].code.back()];
      t.sub = ir::C_ORDERED, t.flags = 0, t.a = -1, t.b = -1, t.k = 0, t.args.clear();
      for (auto& c : checks) t.args.push_back(R(c.a));
      f.blocks[last].succ[1] = D[0], f.blocks[D[0]].preds = {last};
      any = true;
    }
    if (any) reach();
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
  std::set<int> slotNum;  // (types())
  std::vector<Facts> factsOut;  // what available() found at each block's end (its last run)
  Key factOf(const Ins& i) {
    switch (i.sub) {
      case ir::C_HDR: return {i.sub, R(i.a), f.ins[R(i.b)].k};
      case ir::C_NEBITS: case ir::C_KIND: return {i.sub | (i.flags & 1) << 8, R(i.a), i.k};  // (flags 1 a fact of its own)
      case ir::C_BUFET: return {i.sub, R(i.a), i.k};
      case ir::C_NOTXN: return {i.sub, -1, 0};
      case ir::C_ISNUM: case ir::C_BOOL: return {i.sub, R(i.a), 0};
      case ir::C_INBOUNDS: return {i.sub, R(i.a), R(i.b)};
      default: return {-1, 0, 0};
    }
  }
  static bool lasting(int cond) { cond &= 255; return cond == ir::C_NEBITS || cond == ir::C_KIND || cond == ir::C_BUFET || cond == ir::C_INBOUNDS || cond == ir::C_ISNUM || cond == ir::C_BOOL; }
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
      int64_t k = i.op == ir::GETSLOT ? i.k : i.op == ir::ELEM ? R(i.b) : i.op == ir::LISTBASE || i.op == ir::LISTLEN || i.op == ir::BUFLEN ? i.sub : 0;
      switch (i.op) {
        case ir::SLOTS: case ir::GETSLOT: case ir::LISTBASE: case ir::LISTLEN: case ir::ELEM: case ir::BUFBASE: case ir::BUFLEN: case ir::VECBASE: {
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
          if (i.op == ir::SETELEM && i.sub > 1 && i.sub != 'd') continue;  // (an f32 reads back rounded)
          s.vals[{load, R(i.a), at}] = v, mention(R(i.a)), mention(v), mention(load == ir::ELEM ? (int)at : -1);
          continue;
        }
        case ir::VLOOP: std::erase_if(s.vals.v, [](auto& e) { return std::get<0>(e.first) == ir::ELEM; }); continue;  // (its stores)
        default: break;
      }
      if (i.op == ir::BRANCH && apply) {
        Key c = factOf(i);
        if (std::get<0>(c) >= 0 && s.conds.count(c)) { fold(b, 0), changed = true; continue; }
      }
      if (i.op == ir::LISTPUSH && (i.flags & 1))  // (a checked list's push runs no code: lists' lengths and bytes change)
        std::erase_if(s.vals.v, [](auto& e) { int op = std::get<0>(e.first); return op == ir::LISTBASE || op == ir::LISTLEN; });
      else if (killsFacts(i)) std::erase_if(s.conds.v, [](const Key& c) { return !lasting(std::get<0>(c)); }), s.vals.clear();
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
  // WIKA_DEOPT_STRESS=N (natively): each check that resumes the generic copy when it fails also fails one time in N, at
  // random (H_STRESS on the way it goes on), so the specs and the fuzzer reach every resume point.
  void stressGuards() {
    size_t nb0 = f.blocks.size();
    for (size_t b = 0; b < nb0; b++) {
      if (!reachable[b] || f.blocks[b].generic || f.blocks[b].code.empty()) continue;
      Ins& g = f.ins[f.blocks[b].code.back()];
      int t = f.blocks[b].succ[0], fl = f.blocks[b].succ[1];
      if (g.op != ir::BRANCH || fl < 0 || t < 0 || t == fl || !f.blocks[fl].generic || f.blocks[t].generic) continue;
      switch (g.sub) {
        case ir::C_ISNUM: case ir::C_NEBITS: case ir::C_HDR: case ir::C_NOTXN: case ir::C_KIND: case ir::C_INBOUNDS:
        case ir::C_ENTRY: case ir::C_POLL: case ir::C_EPOCH: case ir::C_BOOL: case ir::C_WHOLE: case ir::C_ICMP: case ir::C_VEC: break;
        default: continue;
      }
      int line = g.line;
      int n = f.newBlock(true, true);
      f.blocks[n].cold = f.blocks[n].generic = false, f.cur = n, f.line = line;
      int h = f.add({.op = ir::HELPER, .sub = H_STRESS});
      f.add({.op = ir::BRANCH, .sub = ir::C_NONZERO, .a = h});
      f.blocks[b].succ[0] = n, f.blocks[n].preds = {(int)b}, f.blocks[n].succ[0] = t, f.blocks[n].succ[1] = fl;
      for (int& p : f.blocks[t].preds) if (p == (int)b) { p = n; break; }
      auto& fp = f.blocks[fl].preds;
      int ie = int(std::find(fp.begin(), fp.end(), (int)b) - fp.begin());
      fp.push_back(n);
      for (int u : f.blocks[fl].code)
        if (f.ins[u].op == ir::PHI && ie < (int)f.ins[u].args.size()) f.ins[u].args.push_back(f.ins[u].args[ie]);
    }
    reach();
  }
  void split() {  // an edge from a branch into a block with phis gets a block of its own (the moves go there)
    for (int b = 0; b < (int)f.blocks.size(); b++) {
      if (f.blocks[b].succ[1] < 0) continue;
      for (int s = 0; s < 2; s++) {
        int t = f.blocks[b].succ[s];
        if (t < 0 || f.blocks[t].preds.size() < 2 || phis(t).empty()) continue;
        int n = f.newBlock(true, true);
        f.cur = n, f.add({.op = ir::JMP}), f.blocks[n].generic = f.blocks[t].generic;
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
  void types(bool last = false) {
    ty.assign(f.ins.size(), ir::ANY);
    // (last: the lowering's; strengthen()'s earlier ones must not take these to be checked already)
    if (numSlots && last) {  // a slot read a NUMOF says is a number: read as one (its check, if any, made on the d-register)
      for (size_t v = 0; v < f.ins.size(); v++)
        if (f.ins[v].op == ir::NUMOF && f.fwd[v] < 0 && f.ins[R(f.ins[v].a)].op == ir::GETSLOT) {
          int s = R(f.ins[v].a);
          f.fwd[v] = s, slotNum.insert(s);
        }
      resolve();
    }
    for (size_t v = 0; v < f.ins.size(); v++) {
      Ins& i = f.ins[v];
      if (i.op == ir::VECLANE || i.op == ir::F32R || i.op == ir::FBIN || i.op == ir::FNEG || i.op == ir::FSQRT || i.op == ir::FFLOOR || i.op == ir::FROUND || i.op == ir::FWIDEN || i.op == ir::FMOD || i.op == ir::PHI || i.op == ir::NUMOF || i.op == ir::FOFI || i.op == ir::I32NUM || (i.op == ir::LISTLEN && !(i.sub & 4)) ||
          i.op == ir::FROMF32BITS || (i.op == ir::BUFLEN && !(i.sub & 4)) || (i.op == ir::ELEM && i.sub > 1 && !(i.flags & ir::ELEM_RAW_WORD))) ty[v] = ir::NUM;
      else if (i.op == ir::CONST || i.op == ir::OSRLOAD || i.op == ir::FPACK || i.op == ir::FPACKOP || i.op == ir::FLANE) ty[v] = i.ty;
      else if (i.op == ir::GETSLOT && slotNum.count((int)v)) ty[v] = ir::NUM;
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

  void sameConsts() {  // one value per constant (they're made at each use, or hoisted to the entry: either dominates)
    std::map<std::pair<int64_t, int>, int> first;
    for (int v = 1; v < (int)f.ins.size(); v++)
      if (f.ins[v].op == ir::CONST && f.fwd[v] < 0)
        if (auto [it, fresh] = first.try_emplace({f.ins[v].k, f.ins[v].ty | (f.ins[v].flags & 2) << 4}, v); !fresh) f.fwd[v] = it->second;
  }
  void prune() {  // edges from blocks nothing reaches go, and their phi arguments (OSR: the code before the loop)
    for (size_t b = 0; b < f.blocks.size(); b++) {
      if (!reachable[b]) { f.blocks[b].succ[0] = f.blocks[b].succ[1] = -1; continue; }
      auto& ps = f.blocks[b].preds;
      std::map<int, int> edges;  // pred -> how many of its edges come here (an edge linked again elsewhere leaves a stale pred)
      for (int p : ps) if (!edges.count(p)) edges[p] = (f.blocks[p].succ[0] == (int)b) + (f.blocks[p].succ[1] == (int)b);
      for (int k = (int)ps.size(); k-- > 0;) {
        if (reachable[ps[k]] && edges[ps[k]]-- > 0) continue;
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
  // f32s in single registers (f32Regs: a64, x64, wasm's f32 locals): an f32's + - * / is rounded each step (FROUND(FBIN(a, b)), a and b
  // f32s), which in a double and then rounded is the same as computed in single (a double's 53 bits hold an f32's
  // + - * / exactly enough: no double rounding error), so such a chain is computed in singles, with no conversions
  // between steps. A value becomes F32 (its d-register's low 32 bits a single) when it is: an FROUND (of a number:
  // narrowed, fcvt; of an F32: that value), an FBIN of + - * / whose every use is an FROUND and whose sides are F32 or
  // constants that are f32s, an FNEG or FFLOOR of an F32 (exact), a bitcast or f32s load used by these operations, or a phi of
  // those. Whatever else uses one reads it through an
  // FWIDEN made just after it.
  bool f32Regs = false;
  void f32Kinds() {
    reach();
    types();
    int n = (int)f.ins.size();
    std::vector<std::vector<int>> users(n);
    auto operands = [&](const Ins& i, auto fn) {
      if (i.op != ir::PHI) { if (i.a > 0) fn(R(i.a)); if (i.b > 0) fn(R(i.b)); }
      for (int a : i.args) if (a > 0) fn(R(a));
    };
    std::vector<char> c(n, 0);  // a candidate
    bool anyRound = false;
    for (int b : rpo)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        operands(f.ins[u], [&](int o) { users[o].push_back(u); });
        Ins& i = f.ins[u];
        if (i.op == ir::FROUND) c[u] = 1, anyRound = true;
        else if (i.op == ir::PHI && ty[u] == ir::NUM) c[u] = 1;
        else if (i.op == ir::FBIN && i.sub <= O_DIV) c[u] = 1;
        else if (i.op == ir::FNEG || i.op == ir::FFLOOR) c[u] = 1;  // (exact: an F32's negation or floor is one, whatever uses it)
        else if (i.op == ir::FROMF32BITS || (i.op == ir::ELEM && i.sub == 'f')) c[u] = 1;
      }
    if (!anyRound) return;
    auto exactK = [&](int v) {  // a number constant that is an f32
      if (v <= 0 || f.ins[v].op != ir::CONST || f.ins[v].ty != ir::NUM) return false;
      double d = std::bit_cast<double>((uint64_t)f.ins[v].k);
      return d != d || (double)(float)d == d;
    };
    auto side = [&](int v) { v = R(v); return (v > 0 && c[v]) || exactK(v); };
    for (bool again = true; again;) {
      again = false;
      for (int v = 1; v < n; v++) {
        if (!c[v] || f.ins[v].op == ir::FROUND) continue;
        Ins& i = f.ins[v];
        bool ok = true;
        if (i.op == ir::FBIN) {
          ok = side(i.a) && side(i.b) && !users[v].empty();
          for (int u : users[v]) ok = ok && f.ins[u].op == ir::FROUND;
        } else if (i.op == ir::FNEG || i.op == ir::FFLOOR) {
          ok = R(i.a) > 0 && c[R(i.a)];
        } else if (i.op == ir::ELEM || i.op == ir::FROMF32BITS) {
          ok = std::any_of(users[v].begin(), users[v].end(), [&](int u) { return c[u]; });
        } else {  // (a phi every use of which rounds it may be one too: its other values narrowed as they come in)
          bool some = false, undef = false, rounded = !users[v].empty();
          for (int a : i.args) { if (!side(a)) ok = false; if (R(a) > 0 && c[R(a)]) some = true; if (R(a) <= 0) undef = true; }
          for (int u : users[v]) rounded = rounded && f.ins[u].op == ir::FROUND;
          ok = !undef && (ok || rounded) && (some || rounded);
        }
        if (!ok) c[v] = 0, again = true;
      }
    }
    auto after = [&](Ins in, int v) {  // a new value just after v (after the phis, for a phi)
      int b = f.ins[v].block;
      in.block = b, in.line = f.ins[v].line;
      f.ins.push_back(std::move(in)), f.fwd.push_back(-1);
      int w = (int)f.ins.size() - 1;
      auto& code = f.blocks[b].code;
      auto it = std::find(code.begin(), code.end(), v) + 1;
      while (f.ins[v].op == ir::PHI && it != code.end() && f.ins[*it].op == ir::PHI) ++it;
      code.insert(it, w);
      return w;
    };
    std::map<int, int> narrowed;  // a value a phi narrows as it comes in -> its single
    std::map<uint32_t, int> singles;  // a constant's single, in a d-register's low bits (made at the entry's end)
    auto single = [&](int v) {
      v = R(v);
      if (c[v]) return v;
      if (!exactK(v) && f.ins[v].op != ir::CONST) {  // (a phi's value that isn't one: every use rounds the phi)
        if (auto it = narrowed.find(v); it != narrowed.end()) return it->second;
        return narrowed[v] = after({.op = ir::FROUND, .ty = ir::F32, .a = v}, v);
      }
      float x = (float)std::bit_cast<double>((uint64_t)f.ins[v].k);
      uint32_t bits = std::bit_cast<uint32_t>(x);
      if (auto it = singles.find(bits); it != singles.end()) return it->second;
      f.ins.push_back({.op = ir::CONST, .ty = ir::NUM, .k = (int64_t)bits}), f.fwd.push_back(-1);
      int k = (int)f.ins.size() - 1;
      f.ins[k].block = 0, f.ins[k].line = f.line;
      auto& code = f.blocks[0].code;
      code.insert(code.end() - 1, k);
      return singles[bits] = k;
    };
    for (int v = 1; v < n; v++) {
      if (!c[v]) continue;
      Ins& i = f.ins[v];
      if (i.op == ir::FROUND) {
        int a = R(i.a);
        bool used = !(i.flags & 1);  // (a type's f32 is narrowed only for a single's use)
        for (int u : users[v]) used = used || (c[u] && f.ins[u].op != ir::FROUND);
        if (a > 0 && c[a]) f.fwd[v] = a;
        else if (used) i.ty = ir::F32;
        else f.fwd[v] = a, c[v] = 0;
      } else if (i.op == ir::FBIN) {
        i.ty = ir::F32;
        int left = i.a, right = i.b;
        int a = single(left), b = single(right);
        f.ins[v].a = a, f.ins[v].b = b;
      } else if (i.op == ir::FNEG || i.op == ir::FFLOOR) {
        i.ty = ir::F32, i.a = R(i.a);
      } else if (i.op == ir::ELEM || i.op == ir::FROMF32BITS) {
        i.ty = ir::F32;
      } else {
        i.ty = ir::F32;
        for (size_t k = 0; k < f.ins[v].args.size(); k++) { int a = single(f.ins[v].args[k]); f.ins[v].args[k] = a; }
      }
    }
    resolve();
    auto aware = [&](int u) { return (f.ins[u].op == ir::FBIN || f.ins[u].op == ir::PHI || f.ins[u].op == ir::FNEG || f.ins[u].op == ir::FFLOOR) && f.ins[u].ty == ir::F32; };
    for (int v = 1; v < n; v++) {
      if (!c[v] || f.fwd[v] >= 0) continue;
      std::vector<int> others;
      std::function<void(int)> collect = [&](int u) {  // (an aliased FROUND's users are v's)
        if (f.fwd[u] >= 0 && f.ins[u].op == ir::FROUND) { for (int w : users[u]) collect(w); return; }
        if (!aware(u) && std::find(others.begin(), others.end(), u) == others.end()) others.push_back(u);
      };
      for (int u : users[v]) collect(u);
      if (others.empty()) continue;
      int w = after({.op = ir::FWIDEN, .ty = ir::NUM, .a = v}, v);
      for (int u : others) {
        Ins& i = f.ins[u];
        if (i.op != ir::PHI) { if (i.a > 0 && R(i.a) == v) i.a = w; if (i.b > 0 && R(i.b) == v) i.b = w; }
        for (int& a : i.args) if (a > 0 && R(a) == v) a = w;
      }
    }
  }
  // u64s and i64s raw (after split(): an edge into phis from a branch has a block of its own). gen_ir.h's wideOp
  // computes on raw integers and boxes each result (H_WIDE); here a box's unboxing (WIDEV) is the raw value it boxed, a
  // check that it is a Wide true, and a phi of boxes (or of such phis) of one sign a raw phi: each other use of it is
  // given a box of its own made just before it (a phi's: at the end of the block it comes from). A box nothing uses goes.
  bool isBox(int v) { return v > 0 && f.ins[v].op == ir::HELPER && f.ins[v].sub == H_WIDE && f.ins[v].args.size() == 2; }
  void wideBoxes() {
    reach();
    int n = (int)f.ins.size();
    bool any = false;
    for (int v = 1; v < n && !any; v++) any = f.fwd[v] < 0 && isBox(v);
    if (!any) return;
    // a box: H_WIDE's; or a Wide constant; or a u64's or i64's type check (H_TYPECHK gives the Wide it stores)
    auto wideConst = [&](int v) { const Ins& i = f.ins[v]; return v > 0 && i.op == ir::CONST && i.ty == ir::ANY && !(i.flags & 2) && is((V)i.k, K::Wide); };
    auto checked = [&](int v) -> char {
      const Ins& i = f.ins[v];
      if (v <= 0 || i.op != ir::HELPER || i.sub != H_TYPECHK || i.args.size() < 2 || f.ins[R(i.args[1])].op != ir::CONST) return 0;
      char w = wholeType((uint64_t)f.ins[R(i.args[1])].k);
      return w == 'Q' || w == 'J' ? w : 0;
    };
    auto boxy = [&](int v) { return isBox(v) || wideConst(v) || checked(v); };
    auto signOf = [&](int box) -> int64_t {
      if (isBox(box)) return f.ins[R(f.ins[box].args[1])].k;
      if (wideConst(box)) return ((const Wide*)obj((V)f.ins[box].k))->sign();
      return checked(box) == 'J';
    };
    std::map<int, int> rawOf;  // a box -> the raw value it holds (made for constants and checks)
    auto put = [&](Ins in, int b, int before) {  // before: a value in b (-1: before its terminator)
      in.block = b, in.line = before >= 0 ? f.ins[before].line : f.line;
      f.ins.push_back(std::move(in)), f.fwd.push_back(-1);
      int v = (int)f.ins.size() - 1;
      auto& code = f.blocks[b].code;
      auto it = before >= 0 ? std::find(code.begin(), code.end(), before) : code.end() - 1;
      code.insert(it, v);
      return v;
    };
    std::vector<int64_t> c(n, -1);  // a phi of boxes: its sign (-2: not known yet)
    for (int b : rpo) for (int p : phis(b)) c[p] = -2;
    for (bool again = true; again;) {
      again = false;
      for (int b : rpo)
        for (int p : phis(b)) {
          if (c[p] == -1) continue;
          int64_t sg = c[p];
          bool ok = true;
          for (int a : f.ins[p].args) {
            a = R(a);
            int64_t s2 = boxy(a) ? signOf(a) : a > 0 && a < n && f.ins[a].op == ir::PHI ? c[a] : -1;
            if (s2 == -1) { ok = false; break; }
            if (s2 >= 0) { if (sg == -2) sg = s2; else if (sg != s2) { ok = false; break; } }
          }
          if (!ok) c[p] = -1, again = true;
          else if (sg != c[p]) c[p] = sg, again = true;
        }
    }
    std::map<int, int> rp;  // a phi of boxes -> its raw copy
    for (int b : rpo)
      for (int p : phis(b))
        if (c[p] >= 0) {
          f.ins.push_back({.op = ir::PHI, .ty = ir::ANY}), f.fwd.push_back(-1);
          int r = (int)f.ins.size() - 1;
          f.ins[r].block = b, f.ins[r].line = f.ins[p].line;
          auto& code = f.blocks[b].code;
          code.insert(std::find(code.begin(), code.end(), p) + 1, r);
          rp[p] = r;
        }
    auto rawBox = [&](int a) {  // the raw value box a holds
      if (isBox(a)) return R(f.ins[a].args[0]);
      if (auto it = rawOf.find(a); it != rawOf.end()) return it->second;
      if (wideConst(a))
        return rawOf[a] = put({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = (int64_t)((const Wide*)obj((V)f.ins[a].k))->v}, 0, -1);
      int b = f.ins[a].block;  // (a check's result: its bits, read just after it)
      auto& code = f.blocks[b].code;
      auto it = std::find(code.begin(), code.end(), a);
      int next = it + 1 != code.end() ? *(it + 1) : -1;
      return rawOf[a] = put({.op = ir::WIDEV, .a = a}, b, next);
    };
    for (auto [p, r] : rp) {
      std::vector<int> args = f.ins[p].args;  // (a copy: rawBox may move f.ins)
      for (int a : args) { a = R(a); int x = rp.count(a) ? rp.at(a) : rawBox(a); f.ins[r].args.push_back(x); }
    }
    std::map<int64_t, int> signK;
    auto signConst = [&](int64_t sg) {
      if (auto it = signK.find(sg); it != signK.end()) return it->second;
      return signK[sg] = put({.op = ir::CONST, .ty = ir::ANY, .flags = 2, .k = sg}, 0, -1);
    };
    auto operands = [&](Ins& i, auto fn) {
      if (i.op != ir::PHI) { if (i.a > 0) fn(i.a); if (i.b > 0) fn(i.b); }
      for (int& a : i.args) if (a > 0) fn(a);
    };
    // each use of a phi of boxes: the raw copy (an unboxing), true (a check it is a Wide), or a box of its own
    std::vector<int> foldAt;
    for (int b : rpo) {
      std::vector<int> code = f.blocks[b].code;
      for (int u : code) {
        if (f.fwd[u] >= 0 || rp.count(u)) continue;
        Ins& i = f.ins[u];
        if (i.op == ir::WIDEV && rp.count(R(i.a))) { f.fwd[u] = rp[R(i.a)]; continue; }
        if (i.op == ir::BRANCH && i.sub == ir::C_KIND && i.k == (int64_t)K::Wide && rp.count(R(i.a))) { foldAt.push_back(b); continue; }
        if (i.op == ir::PHI) {
          for (size_t k = 0; k < f.ins[u].args.size(); k++) {  // (not i: put() may move f.ins)
            int a = R(f.ins[u].args[k]);
            if (!rp.count(a)) continue;
            int pred = f.blocks[b].preds[k];
            int box = put({.op = ir::HELPER, .sub = (uint8_t)H_WIDE, .args = {rp[a], signConst(c[a])}}, pred, -1);
            f.ins[u].args[k] = box;
          }
          continue;
        }
        std::map<int, int> boxed;
        std::vector<int> need;
        operands(i, [&](int& a) { if (rp.count(R(a))) need.push_back(R(a)); });
        for (int p : need)
          if (!boxed.count(p)) boxed[p] = put({.op = ir::HELPER, .sub = (uint8_t)H_WIDE, .args = {rp[p], signConst(c[p])}}, b, u);
        if (!need.empty()) operands(f.ins[u], [&](int& a) { if (auto it = boxed.find(R(a)); it != boxed.end()) a = it->second; });
      }
    }
    for (auto [p, r] : rp) f.fwd[p] = r;  // (no use is left: the raw copy, only so R() of it is defined)
    resolve();
    // an unboxing of a box: what it boxed; a check that a box is a Wide: true
    for (int b : rpo)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        if (i.op == ir::WIDEV && isBox(R(i.a))) f.fwd[u] = R(f.ins[R(i.a)].args[0]);
        else if (i.op == ir::BRANCH && i.sub == ir::C_KIND && i.k == (int64_t)K::Wide && isBox(R(i.a))) foldAt.push_back(b);
      }
    for (int b : foldAt) fold(b, 0);
    resolve(), reach(), prune();
    // boxes nothing uses
    for (bool again = true; again;) {
      again = false;
      std::vector<int> uses(f.ins.size(), 0);
      for (int b : rpo)
        for (int u : f.blocks[b].code)
          if (f.fwd[u] < 0) operands(f.ins[u], [&](int& a) { uses[R(a)]++; });
      for (int b : rpo)
        for (int u : f.blocks[b].code)
          if (f.fwd[u] < 0 && isBox(u) && !uses[u]) f.fwd[u] = 0, again = true;
    }
  }
  // Vectors kept as their components (docs/typing.md, step 4): gen_ir.h computes a vector's arithmetic, swizzles and
  // v.x = e on its components (numbers, each an f32) and boxes each result (H_VEC2 .. H_VEC4), reading an operand's
  // components behind a check of its header (C_HDR) as ELEM 'f' of its VECBASE. Here a phi of boxes of one size (or of
  // such phis) becomes a phi of each component; a component's read of a box (or of such a phi) is the number it holds,
  // a header check of one true; each other use gets a box made just before it (a phi's: at the end of the edge it comes
  // by). Boxes nothing uses go. Before the checks are hoisted and f32Kinds, so a loop's vector is its numbers, singles.
  int vecBoxN(int v) { return v > 0 ? ir::vecBoxSize(f.ins[v]) : 0; }
  static int vecTypeN(int64_t t) { uint64_t r = typeResolve((uint64_t)t); return (r & 15) == TY_BUF && char(r >> 8) == 'f' ? int(r >> 16 & 255) : 0; }
  void vecBoxes() {
    reach();
    int n = (int)f.ins.size();
    bool any = false;
    for (int v = 1; v < n && !any; v++) any = f.fwd[v] < 0 && vecBoxN(v);
    if (!any) return;
    auto put = [&](Ins in, int b, int before) {  // before: a value in b (-1: before its terminator)
      in.block = b, in.line = before >= 0 ? f.ins[before].line : f.line;
      f.ins.push_back(std::move(in)), f.fwd.push_back(-1);
      int v = (int)f.ins.size() - 1;
      auto& code = f.blocks[b].code;
      auto it = before >= 0 ? std::find(code.begin(), code.end(), before) : code.end() - 1;
      code.insert(it, v);
      return v;
    };
    std::vector<int> c(n, -1);  // a phi of boxes: its size (-2: not known yet)
    for (int b : rpo) for (int p : phis(b)) c[p] = -2;
    for (bool again = true; again;) {
      again = false;
      for (int b : rpo)
        for (int p : phis(b)) {
          if (c[p] == -1) continue;
          int sz = c[p];
          bool ok = true;
          for (int a : f.ins[p].args) {
            a = R(a);
            int s2 = vecBoxN(a) ? vecBoxN(a) : a > 0 && a < n && f.ins[a].op == ir::PHI ? c[a] : -1;
            if (s2 == -1) { ok = false; break; }
            if (s2 >= 0) { if (sz == -2) sz = s2; else if (sz != s2) { ok = false; break; } }
          }
          if (!ok) c[p] = -1, again = true;
          else if (sz != c[p]) c[p] = sz, again = true;
        }
    }
    std::map<int, std::array<int, F32_LANES>> cp;  // a phi of boxes -> its components' phis
    for (int b : rpo)
      for (int p : phis(b))
        if (c[p] >= 2) {
          std::array<int, F32_LANES> r{};
          auto& code = f.blocks[b].code;
          for (int k = c[p] - 1; k >= 0; k--) {
            f.ins.push_back({.op = ir::PHI, .ty = ir::NUM}), f.fwd.push_back(-1);
            r[k] = (int)f.ins.size() - 1;
            f.ins[r[k]].block = b, f.ins[r[k]].line = f.ins[p].line;
            code.insert(std::find(code.begin(), code.end(), p) + 1, r[k]);
          }
          cp[p] = r;
        }
    if (cp.empty() && !any) return;
    for (auto& [p, r] : cp) {
      std::vector<int> args = f.ins[p].args;
      for (int a : args) {
        a = R(a);
        for (int k = 0; k < c[p]; k++) f.ins[r[k]].args.push_back(cp.count(a) ? cp.at(a)[k] : R(f.ins[a].args[k]));
      }
    }
    // A pack of inline vector components can use the SSA components directly.
    for (Ins& i : f.ins) {
      if (i.op != ir::FPACK || !i.sub || f.ins[R(i.a)].op != ir::VECBASE) continue;
      int source = R(f.ins[R(i.a)].a);
      if (auto phi = cp.find(source); phi != cp.end() && c[source] >= i.sub)
        i.args.assign(phi->second.begin(), phi->second.begin() + i.sub);
      else if (vecBoxN(source) >= i.sub)
        i.args.assign(f.ins[source].args.begin(), f.ins[source].args.begin() + i.sub);
      else continue;
      i.sub = 0;
      i.a = -1;
    }
    auto boxOf = [&](int p, int b, int before) {
      auto& parts = cp.at(p);
      return put(ir::vecBox({parts.begin(), parts.begin() + c[p]}), b, before);
    };
    auto edge = [&](int pred, int b) {  // the block on the edge pred -> b to put code in (split when pred branches)
      if (f.blocks[pred].succ[1] < 0) return pred;
      int e = f.newBlock(true, true);
      f.cur = e, f.add({.op = ir::JMP}), f.blocks[e].generic = f.blocks[b].generic;
      f.blocks[e].cold = f.blocks[b].cold;
      f.blocks[e].succ[0] = b, f.blocks[e].preds = {pred};
      f.blocks[pred].succ[f.blocks[pred].succ[0] == b ? 0 : 1] = e;
      for (int& q : f.blocks[b].preds) if (q == pred) { q = e; break; }
      return e;
    };
    auto operands = [&](Ins& i, auto fn) {
      if (i.op != ir::PHI) { if (i.a > 0) fn(i.a); if (i.b > 0) fn(i.b); }
      for (int& a : i.args) if (a > 0) fn(a);
    };
    auto hdrOf = [&](const Ins& i, int sz) { int h = R(i.b); return h > 0 && f.ins[h].op == ir::CONST && (uint64_t)f.ins[h].k == vecHeader(sz); };
    std::vector<int> foldAt;
    std::vector<int> order = rpo;
    for (int b : order) {
      std::vector<int> code = f.blocks[b].code;
      for (int u : code) {
        if (f.fwd[u] >= 0 || cp.count(u)) continue;
        Ins& i = f.ins[u];
        if (i.op == ir::BRANCH && i.sub == ir::C_HDR && cp.count(R(i.a)) && hdrOf(i, c[R(i.a)])) { foldAt.push_back(b); continue; }
        if (i.op == ir::TYPECHK && cp.count(R(i.a)) && vecTypeN(i.k) == c[R(i.a)]) { f.fwd[u] = 0; continue; }  // (a vector of that size)
        if (i.op == ir::PHI) {
          bool vecPhi = false;
          for (auto& [p, r] : cp) for (int k = 0; k < c[p]; k++) vecPhi |= r[k] == u;
          if (vecPhi) continue;
          for (size_t k = 0; k < f.ins[u].args.size(); k++) {
            int a = R(f.ins[u].args[k]);
            if (!cp.count(a)) continue;
            int pred = f.blocks[b].preds[k];
            int box = boxOf(a, edge(pred, b), -1);
            f.ins[u].args[k] = box;
          }
          continue;
        }
        std::map<int, int> boxed;
        std::vector<int> need;
        operands(i, [&](int& a) { if (cp.count(R(a))) need.push_back(R(a)); });
        for (int p : need)
          if (!boxed.count(p)) boxed[p] = boxOf(p, b, u);
        if (!need.empty()) operands(f.ins[u], [&](int& a) { if (auto it = boxed.find(R(a)); it != boxed.end()) a = it->second; });
      }
    }
    for (auto& [p, r] : cp) f.fwd[p] = r[0];  // (no use is left: only so R() of it is defined)
    resolve();
    // a component's read of a box: the number it holds; a header check of a box: true
    for (int b : rpo)
      for (int u : f.blocks[b].code) {
        if (f.fwd[u] >= 0) continue;
        Ins& i = f.ins[u];
        if (i.op == ir::ELEM && i.sub == 'f' && (i.flags & 1) && f.ins[R(i.a)].op == ir::VECBASE) {
          int bx = R(f.ins[R(i.a)].a), x = R(i.b), sz = vecBoxN(bx);
          if (sz && f.ins[x].op == ir::CONST && f.ins[x].k >= 0 && f.ins[x].k < sz) f.fwd[u] = R(f.ins[bx].args[(size_t)f.ins[x].k]);
        } else if (i.op == ir::BRANCH && i.sub == ir::C_HDR && vecBoxN(R(i.a)) && hdrOf(i, vecBoxN(R(i.a)))) foldAt.push_back(b);
        else if (i.op == ir::TYPECHK && vecBoxN(R(i.a)) && vecTypeN(i.k) == vecBoxN(R(i.a))) f.fwd[u] = 0;
      }
    for (int b : foldAt) fold(b, 0);
    resolve(), reach(), prune();
    // a box of hot code that cold code uses (pass 2's, where a check fails): a copy made there, so the hot code makes
    // none when nothing else needs it (its components are there: they dominate the use)
    auto coldB = [&](int b) { return f.blocks[b].cold || f.blocks[b].generic; };
    for (int b : std::vector<int>(rpo)) {
      if (coldB(b)) continue;
      for (int u : std::vector<int>(f.blocks[b].code)) {
        if (f.fwd[u] >= 0 || !vecBoxN(u)) continue;
        for (int c2 : std::vector<int>(rpo))
          for (int w : std::vector<int>(f.blocks[c2].code)) {
            if (f.fwd[w] >= 0 || w == u) continue;
            if (f.ins[w].op == ir::PHI) {
              for (size_t k = 0; k < f.ins[w].args.size(); k++) {
                int pred = f.blocks[c2].preds[k];
                if (R(f.ins[w].args[k]) != u || (!coldB(c2) && (!coldB(pred) || f.blocks[pred].succ[1] >= 0))) continue;
                Ins in = ir::vecBox(f.ins[u].args);
                f.ins[w].args[k] = put(std::move(in), edge(pred, c2), -1);
              }
            } else if (coldB(c2)) {
              bool uses = false;
              operands(f.ins[w], [&](int& a) { uses |= R(a) == u; });
              if (!uses) continue;
              Ins in = ir::vecBox(f.ins[u].args);
              int cp2 = put(std::move(in), c2, w);
              operands(f.ins[w], [&](int& a) { if (R(a) == u) a = cp2; });
            }
          }
      }
    }
    // boxes (and their components' addresses) nothing uses
    for (bool again = true; again;) {
      again = false;
      std::vector<int> uses(f.ins.size(), 0);
      for (int b : rpo)
        for (int u : f.blocks[b].code)
          if (f.fwd[u] < 0) operands(f.ins[u], [&](int& a) { uses[R(a)]++; });
      for (int b : rpo)
        for (int u : f.blocks[b].code)
          if (f.fwd[u] < 0 && (vecBoxN(u) || f.ins[u].op == ir::VECBASE) && !uses[u]) f.fwd[u] = 0, again = true;
    }
  }
  void prepare() {  // everything up to the lowering's own steps
    if (!f.inlined)  // the checks before inlined code have nothing to guard (but pass 2's into pass 1's loop: gen_ir.h reenter)
      for (size_t b = 0; b < f.blocks.size(); b++)
        if (!f.blocks[b].code.empty()) {
          Ins& t = f.ins[f.blocks[b].code.back()];
          if (t.op == ir::BRANCH && t.sub == ir::C_EPOCH && !(t.flags & 1)) fold((int)b, 0);
        }
    if (!f32Regs || ::optSwitch("WIKA_OPT_NOF32"))  // (an FROUND of a type's f32: nothing to do without f32Kinds)
      for (size_t v = 1; v < f.ins.size(); v++) if (f.ins[v].op == ir::FROUND && (f.ins[v].flags & 1) && f.fwd[v] < 0) f.fwd[v] = f.ins[v].a;
    sameConsts(), resolve(), reach(), prune();
    if (!::optSwitch("WIKA_OPT_NOVECBOX")) vecBoxes();
    if (!::optSwitch("WIKA_OPT_NOSCALARIZE")) scalarize(), resolve();
    vecPhis(), resolve(), sinkVecs(), speculated();
    for (int round = 0; round < 4 && !::optSwitch("WIKA_OPT_NOHOIST"); round++) {
      bool g = hoistGuards();
      if (g) speculated();
      bool l = hoistLoads();
      if (l) speculated();
      if (!g && !l) break;
    }
    reach(), prune();  // (edges from code speculation left unreachable, and the phis they kept)
    if (quietPolls && !::optSwitch("WIKA_OPT_NOPOLLSOUT")) pollsOut();
    if (!::optSwitch("WIKA_OPT_NOINTS")) intIndices();
    if (!::optSwitch("WIKA_OPT_NORAWFOLD")) rawFolds();
    if (!::optSwitch("WIKA_OPT_NORANGE") && rangeFolds() && !::optSwitch("WIKA_OPT_NORAWFOLD")) rawFolds();
    if ((vectorLanes || vectorSums) && !::optSwitch("WIKA_OPT_NOVEC")) vectorize();
    if (!::optSwitch("WIKA_OPT_NORAWFOLD")) rawBufferWords();
    if (!::optSwitch("WIKA_OPT_NOTHREAD")) threadBranches();
    if (!::optSwitch("WIKA_OPT_NOFILL")) fillLoops();
    if (!::optSwitch("WIKA_OPT_NOQUIET")) quietEpochs();
    if (carryEnds && !::optSwitch("WIKA_OPT_NOPUSHEND")) pushEnds();
    if (numSlots && !::optSwitch("WIKA_OPT_NOBATCH")) types(true), batchChecks();
    if (f32Regs && !::optSwitch("WIKA_OPT_NOF32")) f32Kinds();
    if (::optSwitch("WIKA_DEOPT_STRESS")) reach(), stressGuards();
    split();
    if (!::optSwitch("WIKA_OPT_NOWIDE")) wideBoxes();
    layout(), types(true);
  }
};
}  // namespace lower
