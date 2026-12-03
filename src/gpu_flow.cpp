// Uniformity: which of a gpu fn's values are the same for every invocation of a dispatch or draw (uniform), and which
// vary from one invocation to the next. A value varies when it comes from a stage's built-ins (ComputeIn's x, y, z and
// local, SubgroupIn's id, a vertex's or fragment's inputs), from what invocations set (a read_write storage buffer,
// workgroup memory, an atomic's result) or from a subgroup's operation or a derivative; and where it is set under control
// flow that varies (an if, a loop or a match on a varying value, or after a return only some invocations take). The
// rest is uniform: literals, gpu vars, consts, immediates, uniforms and read-only storage read at uniform places, and what
// is worked out from those alone. A root parameter of a plain gpu fn (g.map's element, a helper on its own) isn't
// known: what depends on it neither errs nor warns until an entry point's call says.
//
// The analysis follows the calls (none recursive): a fn is looked at once for each way its arguments and its caller's
// control flow are uniform or not. It gives
//   - errors (gpu-uniformity), sooner and plainer than WGSL's: a barrier or a subgroup's operation where the control flow
//     varies (WGSL runs them only where every invocation of the workgroup or subgroup gets there together), a fragment's
//     derivative or implicit-level sample there (a quad's 4 together), and a uniform<T> given a varying value;
//   - notes (wika check, the language server): gathers and scatters through a varying index of a table or a local list,
//     loops and branches whose varying condition diverges, workgroups the CPU runs an invocation at a time, subgroups
//     std/gpu may make of workgroup memory, a u64's / % and *, and atomics every invocation sets at one place;
//   - Unit::uniform: the uniform values whose working-out changes nothing, which gpuDispatch's and gpuDraw's gangs work out
//     once for all their lanes (gpu_eval.cpp).
#include "compile.h"
#include <map>

namespace gpu {
namespace {
enum Level { UNI, UNKNOWN, VARY };  // uniform; depends on a root parameter of a plain gpu fn; varies
// src: the node it comes from (a built-in's field, a read of what invocations set, an atomic's or a subgroup op's result,
// a derivative), or ROOT - i for a plain gpu fn's parameter i, or INPUT - slot for an entry point's input not yet read;
// site: the call it came in by, in the outermost caller where it varied; by (control flow's): the if, loop, match or
// return that made it vary
constexpr int ROOT = -2, INPUT = -100000;
struct Lv { int v = UNI, src = -1, site = -1, by = -1; };
Lv join(const Lv& a, const Lv& b) { return b.v > a.v ? b : a; }
Lv vary(int src) { return {VARY, src, -1, -1}; }

struct Flow {
  Unit& u;
  GpuInfo& info;
  int stage;
  const std::function<void(const std::string&, int, int, const std::string&)>& fail;
  std::vector<int> owner;           // each node's fn
  std::vector<uint8_t> impure, fnImpure, seen, varied;
  std::map<std::vector<int>, Lv> memo;  // fn, its caller's control flow, its arguments (levels): its result
  bool emulatedNoted = false;
  int heavy = 32;  // a branch's nodes, past which running both sides costs

  struct Frame { int fn; std::vector<Lv> slots; Lv ctl, exitRet, result; std::vector<Lv> loops; bool elected = false; };
  Frame* f = nullptr;

  Flow(Unit& u, GpuInfo& info, int stage, const std::function<void(const std::string&, int, int, const std::string&)>& fail)
      : u(u), info(info), stage(stage), fail(fail) {}
  const Node& at(int x) { return u.nodes[x]; }
  int kid(const Node& n, int i) { return u.kid(n, i); }
  const Fn& fnOf(int x) { return u.fns[owner[x] < 0 ? u.fns.size() - 1 : owner[x]]; }

  // ---- what each node is, before the analysis ----
  void own(int x, int fn) {
    if (x < 0 || owner[x] >= 0) return;
    owner[x] = fn;
    const Node& n = at(x);
    for (int i = 0; i < n.nk; i++) own(kid(n, i), fn);
  }
  bool syncLike(const Node& n) {  // a meeting, a derivative, an atomic, an implicit-level sample: never worked out once
    return n.op == BUILTIN && (n.a == B_ATOMIC || n.a == B_BARRIER || n.a == B_SUBGROUP || isDerivative(n.a) || implicitLod(n.a));
  }
  bool markImpure(int x) {
    const Node& n = at(x);
    bool m = syncLike(n) || n.op == DISCARD || (n.op == CALL && fnImpure[n.a]);
    if (n.op == ASSIGN) {  // setting a storage resource (a local's is the frame's own)
      int t = kid(n, 0);
      while (at(t).op != LOCAL && at(t).nk > 0 && !(at(t).op == FIELD && isGroup(at(kid(at(t), 0)).ty))) t = kid(at(t), 0);
      if (at(t).op == FIELD) m = true;
    }
    for (int i = 0; i < n.nk; i++) m = markImpure(kid(n, i)) || m;
    impure[x] = m;
    return m;
  }
  std::vector<int> fnCost;  // each fn's body's count (-1: not yet)
  int count(int x) {  // a subtree's nodes, and its calls' bodies'
    const Node& n = at(x);
    int c = 1;
    for (int i = 0; i < n.nk; i++) c += count(kid(n, i));
    if (n.op == CALL) {
      if (fnCost[n.a] < 0) fnCost[n.a] = count(u.fns[n.a].body);
      c += fnCost[n.a];
    }
    return c;
  }
  bool hasElect(int x) {
    const Node& n = at(x);
    if (n.op == BUILTIN && n.a == B_SUBGROUP && n.b == S_ELECT) return true;
    for (int i = 0; i < n.nk; i++) if (hasElect(kid(n, i))) return true;
    return false;
  }

  // ---- words ----
  std::string slotName(int fn, int s) {
    const std::string& w = u.fns[fn].slots[s].name;
    return w.rfind("l_", 0) == 0 ? w.substr(2) : w;
  }
  std::string describe(int x) {  // a value's node as wika writes it, near enough
    if (x <= ROOT && x > INPUT) return "parameter " + u.fns.back().params[ROOT - x];
    if (x < 0) return "this value";
    const Node& n = at(x);
    switch (n.op) {
      case LOCAL: return slotName(owner[x] < 0 ? (int)u.fns.size() - 1 : owner[x], n.a);
      case FIELD: return describe(kid(n, 0)) + "." + n.s;
      case INDEX: return describe(kid(n, 0)) + "[" + describe(kid(n, 1)) + "]";
      case SWIZZLE: return describe(kid(n, 0)) + "." + n.s;
      case GVAR: return u.tables[n.a].name;
      case LIT: { char b[32]; snprintf(b, sizeof b, "%g", n.n); return b; }
      case CALL: return u.fns[n.a].name + "(...)";
      case BIN: return describe(kid(n, 0)) + " " + n.s + " " + describe(kid(n, 1));
      case CONV: case NEG: return (n.op == NEG ? "-" : "") + describe(kid(n, 0));
      case BUILTIN:
        if (n.a == B_ATOMIC) return describe(kid(n, 0)) + "." + method(n.s) + "()";
        return n.s + "(...)";
    }
    return "this value";
  }
  static std::string method(const std::string& wgsl) {  // atomicAdd: add
    std::string m = wgsl.rfind("atomic", 0) == 0 ? wgsl.substr(6) : wgsl;
    if (!m.empty()) m[0] = (char)tolower(m[0]);
    return m;
  }
  std::string lineOf(int x) { return x >= 0 ? std::to_string(at(x).line) : "?"; }
  std::string why(const Lv& v) {  // what a varying value comes from
    if (v.src < 0 && v.src > INPUT && v.src <= ROOT) return "it comes from " + describe(v.src);
    if (v.src < 0) return "it varies";
    const Node& n = at(v.src);
    std::string w = describe(v.src);
    if (n.op == BUILTIN && n.a == B_ATOMIC) return "it is " + w + "'s result, which each invocation gets its own of";
    if (n.op == BUILTIN && n.a == B_SUBGROUP) return "it is " + w + ", which differs from subgroup to subgroup";
    if (n.op == BUILTIN && isDerivative(n.a)) return "it is a derivative, " + w;
    if ((n.op == FIELD || n.op == INDEX) && isGroup(at(kid(n, 0)).ty)) return "it reads " + w + ", which invocations set";
    if (n.op == INDEX) return "it reads " + w + ", which invocations set";
    return "it comes from " + w;
  }
  std::string kind(int by) {
    if (by < 0) return "control flow";
    switch (at(by).op) {
      case IF: return "the if at line " + lineOf(by);
      case WHILE: return "the while at line " + lineOf(by);
      case FOR: return "the for at line " + lineOf(by);
      case SWITCH: return "the match at line " + lineOf(by);
    }
    return "the control flow at line " + lineOf(by);
  }
  std::string under(const Lv& c) {  // where control flow varies, and why
    return "it's under " + kind(c.by) + ", whose condition varies across invocations (" + why(c) + ")";
  }
  // an error at x (or, if the cause came in by a call, at that call), which doesn't return
  [[noreturn]] void error(int x, int site, const std::string& m) {
    int w = site >= 0 ? site : x;
    std::string msg = m;
    if (site >= 0) msg = "this call of " + u.fns[at(site).a].name + "() reaches " + m;
    const Fn& fn = fnOf(w);
    fail(fn.file, at(w).at, at(w).line, "@gpu-uniformity " + msg);
    abort();
  }
  void note(int x, int site, const std::string& code, const std::string& m, int severity = 2) {
    GpuInfo::Note n;
    const Fn& fn = fnOf(x);
    n.file = fn.file, n.at = at(x).at, n.line = at(x).line, n.code = code, n.message = m, n.severity = severity;
    if (site >= 0) {
      const Fn& sf = fnOf(site);
      n.siteFile = sf.file, n.siteAt = at(site).at, n.siteLine = at(site).line, n.through = u.fns[at(site).a].name;
    }
    for (auto& o : info.notes) if (o.file == n.file && o.at == n.at && o.line == n.line && o.code == n.code) return;
    info.notes.push_back(std::move(n));
  }

  // ---- values ----
  Lv eval(int x) {
    Lv r = value(x);
    seen[x] = 1;
    if (r.v != UNI) varied[x] = 1;
    return r;
  }
  Lv kids(const Node& n, int from = 0) {
    Lv r;
    for (int i = from; i < n.nk; i++) r = join(r, eval(kid(n, i)));
    return r;
  }
  // the level of where a storage or workgroup place is: its indices'
  Lv place(int x) {
    const Node& n = at(x);
    if (n.op == INDEX) return join(place(kid(n, 0)), eval(kid(n, 1)));
    if (n.op == FIELD && !isGroup(at(kid(n, 0)).ty)) return place(kid(n, 0));
    if (n.op == SWIZZLE) return place(kid(n, 0));
    return {};
  }
  bool local(int t) {  // a table, or a local list (not a group's): indexing it with a varying index gathers
    const Node& b = at(t);
    if (b.ty == TABLE) return true;
    if (!isArray(b.ty)) return false;
    int r = t;
    while (at(r).op == INDEX || at(r).op == FIELD || at(r).op == SWIZZLE) {
      if (at(r).op == FIELD && isGroup(at(kid(at(r), 0)).ty)) return false;
      r = kid(at(r), 0);
    }
    return at(r).op == LOCAL || at(r).op == GVAR;
  }
  size_t elements(int t) {  // a table's or local list's numbers (its root's, all of it)
    while (at(t).op == INDEX || at(t).op == SWIZZLE || (at(t).op == FIELD && !isGroup(at(kid(at(t), 0)).ty))) t = kid(at(t), 0);
    if (at(t).op == GVAR) return u.tables[at(t).a].vals.size();
    return isArray(at(t).ty) ? u.arrays[at(t).ty - ARRAY].n : 0;
  }
  void gather(int x, const Lv& i, bool scatter) {
    if (i.v != VARY) return;
    const Node& n = at(x);
    if (elements(kid(n, 0)) <= 16) return;  // a few values (a quad's corners): kept in registers, cheap to pick from
    std::string base = describe(kid(n, 0));
    note(x, i.site, "gpu-gather",
         std::string(scatter ? "setting " : "reading ") + describe(x) + " is a " + (scatter ? "scatter" : "gather") + ": the index varies across invocations (" + why(i) +
             "), so a GPU keeps " + base + " in memory rather than registers and the CPU's gangs reach it a lane at a time; keep the index uniform where you can, or lay " +
             base + " out so each invocation's part is its own");
  }
  Lv value(int x) {
    const Node& n = at(x);
    switch (n.op) {
      case LIT: case GVAR: return {};
      case LOCAL: {
        Lv v = f->slots[n.a];
        if (v.src <= INPUT) v.src = x;
        return v;
      }
      case FIELD: {
        const Node& b = at(kid(n, 0));
        if (isGroup(b.ty)) {
          eval(kid(n, 0));
          const Binding& r = u.groups[b.ty - GROUP].bindings[n.a];
          if (r.space == WORKGROUP || (r.space == STORAGE && r.written)) return isArray(n.ty) ? Lv{} : vary(x);  // (a list: its element's read, INDEX)
          return {};
        }
        Lv v = eval(kid(n, 0));
        if (isStruct(b.ty) && u.structs[b.ty - STRUCT].name == "SubgroupIn" && n.s == "size") return {};
        if (b.op == LOCAL && v.src == kid(n, 0)) v.src = x;
        return v;
      }
      case INDEX: {
        int bx = kid(n, 0);
        const Node& b = at(bx);
        if (b.op == FIELD && isGroup(at(kid(b, 0)).ty) && isArray(b.ty)) {  // a group's list's element
          eval(bx);
          Lv i = eval(kid(n, 1));
          const Binding& r = u.groups[at(kid(b, 0)).ty - GROUP].bindings[b.a];
          if (r.space == WORKGROUP || (r.space == STORAGE && r.written)) return vary(x);
          return i;
        }
        Lv base = eval(bx), i = eval(kid(n, 1));
        if (local(bx)) gather(x, i, false);
        return join(base, i);
      }
      case SWIZZLE: case NEG: case NOT: case CONV: case METHOD: case ARRAY_: case STRUCT_: case SELECT: return kids(n);
      case BIN: {
        Lv v = kids(n);
        if (isWide(n.ty) && (n.s == "/" || n.s == "%"))
          note(x, -1, "gpu-wide", "a " + std::string(tyName(u, n.ty)) + " " + n.s + " is a loop of 64 steps of u32 arithmetic on the GPU (WGSL has no 64-bit numbers): shift by a power of 2 (>>, &) where you can, or keep it u32");
        else if (isWide(n.ty) && n.s == "*")
          note(x, -1, "gpu-wide", "a " + std::string(tyName(u, n.ty)) + " * is four u32 multiplies and their carries on the GPU (WGSL has no 64-bit numbers)", 3);
        return v;
      }
      case CALL: return call(x);
      case BUILTIN: return builtin(x);
    }
    return kids(n);
  }
  Lv builtin(int x) {
    const Node& n = at(x);
    switch (n.a) {
      case B_ATOMIC: {
        kids(n, 1);
        Lv where = place(kid(n, 0));
        int t = kid(n, 0);
        while (at(t).nk > 0 && !(at(t).op == FIELD && isGroup(at(kid(at(t), 0)).ty))) t = kid(at(t), 0);
        bool storage = at(t).op == FIELD && u.groups[at(kid(at(t), 0)).ty - GROUP].bindings[at(t).a].space == STORAGE;
        bool changes = n.b == A_ADD || n.b == A_SUB || n.b == A_MIN || n.b == A_MAX || n.b == A_AND || n.b == A_OR || n.b == A_XOR;
        if (stage == GPU_COMPUTE && storage && changes && where.v == UNI && !f->elected)
          note(x, -1, "gpu-contention",
               "every invocation sets " + describe(kid(n, 0)) + ", one place, one after another: do it once a subgroup instead (subgroupAdd or subgroupExclusiveAdd of the values, then one invocation's " + describe(kid(n, 0)) + "." + method(n.s) +
                   "() under subgroupElect(), its result shared by subgroupBroadcastFirst, as std/mesh's keep does)");
        return vary(x);
      }
      case B_BARRIER: case B_SUBGROUP: {
        kids(n);
        if (f->ctl.v == VARY)
          error(x, f->ctl.site, n.s + "(), which runs only in uniform control flow (every invocation of its " + (n.a == B_BARRIER ? "workgroup" : "subgroup") +
                                    " getting there together), but " + under(f->ctl) +
                                    (n.a == B_BARRIER ? "" : "; or take the value first, before the branch, where all of them run"));
        if (n.a == B_SUBGROUP && stage == GPU_COMPUTE && !emulatedNoted) {
          emulatedNoted = true;
          note(x, -1, "gpu-emulated", "where the device has no subgroups (g.subgroups nil, as on many phones and in some browsers), std/gpu makes " + n.s +
                                          "() and this fn's other subgroup operations of workgroup memory and barriers: correct, but a few barriers each", 3);
        }
        return n.a == B_BARRIER ? Lv{} : vary(x);
      }
      default: break;
    }
    Lv v = kids(n);
    if ((isDerivative(n.a) || implicitLod(n.a)) && stage == GPU_FRAGMENT && f->ctl.v == VARY)
      error(x, f->ctl.site, n.s + "(), which takes derivatives from a quad of 4 invocations and so runs only in uniform control flow, but " + under(f->ctl) +
                                (implicitLod(n.a) ? "; take the derivatives before the branch and sample with sampleGrad, or sampleLevel" : "; take it before the branch"));
    if (isDerivative(n.a)) return vary(x);
    return v;
  }
  Lv call(int x) {
    const Node& n = at(x);
    const Fn& c = u.fns[n.a];
    std::vector<Lv> args;
    for (int i = 0; i < n.nk; i++) {
      Lv a = eval(kid(n, i));
      if (i < (int)c.uniforms.size() && c.uniforms[i] && a.v == VARY)
        error(kid(n, i), a.site, c.name + "'s " + c.params[i] + " is uniform<" + tyName(u, c.types[i]) + ">, the same for every invocation, but " + describe(kid(n, i)) +
                                     " varies across invocations: " + why(a));
      if (a.v != UNI && a.site < 0) a.site = x;
      if (i < (int)c.uniforms.size() && c.uniforms[i]) a = {};
      args.push_back(a);
    }
    Lv ctl = f->ctl;
    if (ctl.v != UNI && ctl.site < 0) ctl.site = x;
    return run(n.a, args, ctl);
  }

  // ---- statements ----
  Lv run(int fn, const std::vector<Lv>& args, const Lv& ctl) {
    std::vector<int> key{fn, ctl.v};
    for (auto& a : args) key.push_back(a.v);
    if (auto it = memo.find(key); it != memo.end()) return it->second;
    const Fn& c = u.fns[fn];
    Frame fr{fn, std::vector<Lv>(c.slots.size()), ctl, {}, {}, {}, f ? f->elected : false};
    for (size_t i = 0; i < args.size() && i < fr.slots.size(); i++) fr.slots[i] = args[i];
    Frame* outer = f;
    f = &fr;
    exec(c.body);
    f = outer;
    memo[key] = fr.result;
    return fr.result;
  }
  void settle() {  // control flow after a statement: past returns (and the loop's breaks) only some took
    f->ctl = join(f->ctl, f->exitRet);
    if (!f->loops.empty()) f->ctl = join(f->ctl, f->loops.back());
  }
  static void merge(std::vector<Lv>& into, const std::vector<Lv>& from) {
    for (size_t i = 0; i < into.size(); i++) into[i] = join(into[i], from[i]);
  }
  static bool same(const std::vector<Lv>& a, const std::vector<Lv>& b) {
    for (size_t i = 0; i < a.size(); i++) if (a[i].v != b[i].v) return false;
    return true;
  }
  Lv cond(int c, int by) {
    Lv v = eval(c);
    if (v.v != UNI) v.by = by;
    return v;
  }
  void set(int target, Lv v) {  // an assignment's target: a local's slot gets v (and what an index varies by)
    int t = target;
    bool whole = true;
    Lv idx;
    while (at(t).op != LOCAL) {
      const Node& n = at(t);
      if (n.op == FIELD && isGroup(at(kid(n, 0)).ty)) {  // a resource: what it indexes by is evaluated, nothing else changes
        eval(t);
        place(target);
        return;
      }
      if (n.nk == 0) return;
      if (n.op == INDEX) {
        Lv i = eval(kid(n, 1));
        if (local(kid(n, 0))) gather(t, i, true);
        idx = join(idx, i);
      }
      whole = false, t = kid(n, 0);
    }
    seen[t] = 1;
    int s = at(t).a;
    Lv nv = join(join(v, f->ctl), idx);
    if (!whole) nv = join(nv, f->slots[s]);
    if (u.fns[f->fn].slots[s].uniform && nv.v == VARY)
      error(target, v.v == VARY ? v.site : nv.site, slotName(f->fn, s) + " is uniform<" + tyName(u, u.fns[f->fn].slots[s].ty) + ">, the same for every invocation, but " +
                                                        (v.v == VARY ? "this value varies: " + why(v) : idx.v == VARY ? "the index varies: " + why(idx) : under(f->ctl)));
    f->slots[s] = nv;
  }
  // a condition that varies only as the control flow it's under does (its source the same) splits nothing more: the
  // invocations that disagree there are off already
  bool splits(const Lv& c, const Lv& under) { return c.v == VARY && !(under.v == VARY && c.src == under.src); }
  void diverges(int x, const Lv& c, const Lv& outer, std::vector<int> arms, const char* what) {
    if (!splits(c, outer)) return;
    int big = 0;
    for (int a : arms) if (count(a) >= heavy) big++;
    if (big >= 2)
      note(x, c.site, "gpu-divergence", std::string("the ") + what + "'s condition varies across invocations (" + why(c) +
                                            "): where the invocations of a gang (and a GPU's subgroup) disagree, each of its sides runs, one after the other, for them all");
  }
  void loop(int x, int condNode, int body, int slot, const Lv& from, const Lv& to, int noteAt) {
    Lv saved = f->ctl;
    f->loops.push_back({});
    bool warned = false;
    for (int round = 0; round < 64; round++) {
      std::vector<Lv> before = f->slots;
      Lv c;
      if (slot >= 0) {
        f->slots[slot] = join(join(f->slots[slot], join(from, to)), saved);
        c = join(f->slots[slot], to);
        if (c.v != UNI) c.by = x;
      } else c = cond(condNode, x);
      if (splits(c, saved) && !warned) {
        warned = true;
        note(noteAt, c.site, "gpu-divergence",
             std::string("this loop runs a different number of times in each invocation (") + why(c) +
                 "): a gang (and a GPU's subgroup) runs it until its last invocation is done, the others waiting");
      }
      f->ctl = join(join(saved, c), f->loops.back());
      exec(body);
      merge(f->slots, before);
      if (same(f->slots, before) && round > 0) break;
    }
    f->loops.pop_back();
    f->ctl = join(saved, f->exitRet);
    if (!f->loops.empty()) f->ctl = join(f->ctl, f->loops.back());
  }
  void exec(int x) {
    const Node& n = at(x);
    seen[x] = 1;
    switch (n.op) {
      case BLOCK:
        for (int i = 0; i < n.nk; i++) exec(kid(n, i)), settle();
        return;
      case VAR: {
        Lv v = join(eval(kid(n, 0)), f->ctl);
        if (u.fns[f->fn].slots[n.a].uniform && v.v == VARY) {
          Lv own = value(kid(n, 0));
          error(kid(n, 0), own.v == VARY ? own.site : f->ctl.site, slotName(f->fn, n.a) + " is uniform<" + tyName(u, n.ty) + ">, the same for every invocation, but " +
                                                                    (own.v == VARY ? describe(kid(n, 0)) + " varies across invocations: " + why(own) : under(f->ctl)));
        }
        f->slots[n.a] = v;
        return;
      }
      case ASSIGN: {
        Lv v = eval(kid(n, 1));
        set(kid(n, 0), v);
        return;
      }
      case IF: {
        Lv saved = f->ctl, acc = f->ctl;
        bool elected = f->elected;
        std::vector<Lv> before = f->slots, after = f->slots;
        std::vector<int> arms;
        Lv cv;
        int i = 0;
        for (; i + 1 < n.nk; i += 2) {
          f->ctl = acc;
          Lv c = cond(kid(n, i), x);
          cv = join(cv, c);
          acc = join(acc, c);
          f->slots = before;
          f->ctl = acc;
          f->elected = elected || hasElect(kid(n, i));
          exec(kid(n, i + 1));
          f->elected = elected;
          merge(after, f->slots);
          arms.push_back(kid(n, i + 1));
        }
        if (n.b) {
          f->slots = before;
          f->ctl = acc;
          exec(kid(n, i));
          merge(after, f->slots);
          arms.push_back(kid(n, i));
        }
        f->slots = after;
        diverges(kid(n, 0), cv, saved, arms, "if");
        f->ctl = saved;
        return;
      }
      case WHILE: return loop(x, kid(n, 0), kid(n, 1), -1, {}, {}, kid(n, 0));
      case FOR: {
        Lv a = eval(kid(n, 0)), b = eval(kid(n, 1));
        return loop(x, -1, kid(n, 2), n.a, a, b, kid(n, 1));
      }
      case SWITCH: {
        Lv c = cond(kid(n, 0), x);
        Lv saved = f->ctl;
        std::vector<Lv> before = f->slots, after = f->slots;
        std::vector<int> arms;
        for (int i = 1; i < n.nk; i++) {
          f->slots = before;
          f->ctl = join(saved, c);
          exec(kid(at(kid(n, i)), 0));
          merge(after, f->slots);
          arms.push_back(kid(at(kid(n, i)), 0));
        }
        if (!n.b) merge(after, before);
        f->slots = after;
        diverges(kid(n, 0), c, saved, arms, "match");
        f->ctl = saved;
        return;
      }
      case RETURN: {
        Lv v = f->ctl;
        if (n.nk) v = join(eval(kid(n, 0)), v);
        f->result = join(f->result, v);
        if (f->ctl.v != UNI) f->exitRet = join(f->exitRet, f->ctl);
        return;
      }
      case BREAK: case CONTINUE:
        if (f->ctl.v != UNI && !f->loops.empty()) f->loops.back() = join(f->loops.back(), f->ctl);
        return;
      case DISCARD: return;  // (WGSL's demote: the quad keeps going, its derivatives whole)
    }
    eval(x);  // a call, a barrier, an atomic: a statement
  }

  void analyze() {
    size_t nn = u.nodes.size();
    fnCost.assign(u.fns.size(), -1), owner.assign(nn, -1), impure.assign(nn, 0), seen.assign(nn, 0), varied.assign(nn, 0), fnImpure.assign(u.fns.size(), 0);
    for (size_t i = 0; i < u.fns.size(); i++) {
      own(u.fns[i].body, (int)i);
      fnImpure[i] = markImpure(u.fns[i].body);
    }
    const Fn& root = u.fns.back();
    int last = (int)u.fns.size() - 1;
    std::vector<Lv> args;
    for (size_t i = 0; i < root.types.size(); i++) {
      int t = root.types[i];
      Lv a;
      if (!root.stage) a = root.uniforms.size() > i && root.uniforms[i] ? Lv{} : Lv{UNKNOWN, ROOT - (int)i, -1, -1};
      else if (isGroup(t) || (int)i == root.immediate || root.consts[i]) a = {};
      else a = {VARY, INPUT - (int)i, -1, -1};  // its stage's inputs: built-ins, a vertex's attributes, a fragment's varyings
      args.push_back(a);
    }
    if (root.stage == GPU_COMPUTE && root.size[0] * root.size[1] * root.size[2] > 64 &&
        std::any_of(u.nodes.begin(), u.nodes.end(), [](const Node& n) { return isSync(n); })) {
      GpuInfo::Note s;
      s.file = root.file, s.at = root.at, s.line = root.line, s.code = "gpu-serial", s.severity = 3;
      s.message = "gpuDispatch runs this fn's workgroups (" + std::to_string(root.size[0] * root.size[1] * root.size[2]) +
                  " invocations each) an invocation at a time on the CPU: they meet at barriers or subgroup operations, all of a workgroup together, and a gang holds at most 64; with workgroups of 64 or fewer the CPU runs them in gangs, several times faster";
      info.notes.push_back(std::move(s));
    }
    run(last, args, {});
    u.uniform.assign(nn, 0);
    for (size_t x = 0; x < nn; x++)
      u.uniform[x] = seen[x] && !varied[x] && !impure[x] && u.nodes[x].op < BLOCK && u.nodes[x].ty != VOID && !isGroup(u.nodes[x].ty) &&
                     !isResource(u.nodes[x].ty) && u.nodes[x].ty != TABLE && !isArray(u.nodes[x].ty);
  }
};
}  // namespace

void flow(Unit& u, GpuInfo& info, int stage, const std::function<void(const std::string&, int, int, const std::string&)>& fail) {
  Flow fl(u, info, stage, fail);
  fl.analyze();
}
}  // namespace gpu
