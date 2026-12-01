// A gpu compute fn compiled for a gang of 64 invocations at once (gpuDispatch), included by gpu_eval.cpp after Gang.
// Gang walks the fn's nodes for each set of lanes, its values in scratch, each lane's slots after the last's; this
// walks them once, when the dispatch starts, into a program over registers of 64 words (a word of each lane: lane l
// of register r at mem[r * 64 + l]): each slot's words are registers of their own, so a variable's read is a register,
// and each operation is a loop over the 64 lanes, which the compiler makes vector code of. An operation that can't
// fail (arithmetic, compares, conversions) runs on every lane, live or not; one that can (an index out of range) and
// a store run for the live lanes only, and an && || or ?: whose other side can fail runs that side under a mask.
// Statements run as Gang's do (each with its lanes, a loop until none goes on), so each lane computes what Run would:
// arithmetic the fast way (+ - * / of f32s, the integers' wrapping ops, compares) as Run::binaryOn does it, else
// binaryOn and mathOn themselves, a lane at a time. Not compiled (Gang runs it): calls of other gpu fns, f16s, u64s,
// matrices' and vectors' methods, tables, local lists, textures, atomics, barriers and subgroups, and a resource read
// as a value that the unit also sets.
struct Vec {
  using M = uint64_t;
  static constexpr int L = 64;
  const Unit& u;
  Run& r;
  int fi;  // the entry fn
  const Fn& fn;
  bool ok = true;
  int why = 0;  // (the line that found it can't be compiled)
  bool nope(int line) { if (ok) why = line; ok = false; return false; }
  std::vector<W> mem;  // the registers
  int frameWords = 0, nregs = 0, temps = 0;
  std::vector<int> base;          // each fn's slots' first register (WGSL calls no fn from within itself)
  std::vector<uint8_t> compiled;  // each fn's statements (1: compiled, 2: being compiled)
  int cur = 0;                    // the fn whose statements are being compiled, or run
  int retReg = -1;                // where its result goes, when it runs
  std::vector<int> callArgs;      // a CALLF's arguments' registers (-1: a group)
  struct Link { int f, slot, fromF, fromSlot; };  // fn f's group parameter (slot) is fromF's (in the order found)
  std::vector<Link> links;
  int slot(int s) { return base[cur] + u.fns[cur].frame[s]; }

  enum Code : uint8_t {
    COPY,   // d = a (k words)
    MOVM,   // d = a in the live lanes (k words)
    FARITH, // d = a op b (sub: + - * /), f32 words (k), a or b one word (sa, sb) used for each
    FCMP, ICMP, UCMP,  // d = a op b (sub: T_EQ ... '>='), a bool
    UARITH, IARITH,    // d = a op b, wrapping (sub: + - * & | ^ << >>)
    FNEG, INEG, NOT_, NEZ,
    LAND, LOR,  // d = a && b, a || b (bools; both made)
    SEL,        // d = c ? a : b (k words)
    GBIN,       // binaryOn(node x), a lane at a time: a, b its operands' first registers
    GMATH,      // mathOn(node x): a, b, c
    CONVF,      // node x's conversion, a lane at a time
    POPCNT, CLZ,
    LOAD,       // d = storage list (res a) [b], the live lanes (node x)
    LENGTH,     // d = storage list (res a)'s length
    RUN1,       // node x by Run, once (lane 0's frame), d each lane's
    VGET,       // d = vector register a's component b (s components; node x for the error)
    CALLF,      // d = node x's call (its arguments' registers: callArgs[a ..])
    JMP,        // on at op a
    SUBM,       // ops [a, b) for the lanes of m whose bool c is (sub 1) or isn't (sub 0) set; then on after b
  };
  struct Op { uint8_t code, sub = 0, k = 1, sa = 0, sb = 0; int d = -1, a = -1, b = -1, c = -1, x = -1; };
  std::vector<Op> ops;
  std::vector<W> lits;
  std::vector<int> litRegs;  // the registers that hold each of lits (in each lane)
  struct Ex { int from, to, reg; };  // an expression's ops, and its value's first register
  std::vector<Ex> exAt;              // each node compiled as an expression (from < 0: none)
  // a storage list read or set: its bytes (p), or a fut list (l) whose elements are fut values, read and set as Run does
  struct Res { int field, f; uint8_t* p = nullptr; List* l = nullptr; W len = 0; int st = 0, ty = 0; bool plain = false; };
  std::vector<Res> res;
  std::vector<int> resOf;  // node (a FIELD of a group) -> its res

  Vec(const Unit& u, Run& r) : u(u), r(r), fi((int)u.fns.size() - 1), fn(u.fns[fi]) {
    exAt.assign(u.nodes.size(), {-1, -1, -1});
    resOf.assign(u.nodes.size(), -1);
    if (fn.result != VOID || fn.frame.empty()) { nope(__LINE__); return; }
    base.assign(u.fns.size(), 0);
    compiled.assign(u.fns.size(), 0);
    frameWords = fn.frame.back();  // (the entry's first: its arguments in registers 0 ..)
    for (size_t f = 0; f < u.fns.size(); f++)
      if ((int)f != fi) base[f] = frameWords, frameWords += u.fns[f].frame.empty() ? 0 : u.fns[f].frame.back();
    nregs = frameWords, cur = fi, compiled[fi] = 1;
    stmt(fn.body);
    if (!ok) return;
    mem.assign((size_t)nregs * L, 0);
    for (size_t i = 0; i < lits.size(); i++) std::fill_n(R(litRegs[i]), L, lits[i]);
  }
  const Node& at(int x) { return u.nodes[x]; }
  int kid(const Node& n, int i) { return u.kid(n, i); }
  int words(int t) { return r.words(t); }
  W* R(int reg) { return mem.data() + (size_t)reg * L; }
  int temp(int k) { int t = temps; temps += std::max(1, k); nregs = std::max(nregs, frameWords + temps); return frameWords + t; }
  bool plainTy(int t) {
    return t == F32 || t == U32 || t == I32 || t == BOOL || t == WHOLE || (t >= V2 && t <= V4) || isMat(t);
  }
  int op(Op o) { ops.push_back(o); return (int)ops.size() - 1; }

  // ---- expressions: x's ops, appended; its value's first register ----
  bool canFail(int x) {  // (a read out of range: then only its lanes may run it)
    const Node& n = at(x);
    if (n.op == INDEX || (n.op == FIELD && isGroup(at(kid(n, 0)).ty))) return true;
    for (int i = 0; i < n.nk; i++) if (canFail(kid(n, i))) return true;
    return false;
  }
  int bcast(const W* w, int k) {
    int d = temp(k);
    for (int i = 0; i < k; i++) lits.push_back(w[i]), litRegs.push_back(d + i);  // (set once: nothing else sets d)
    return d;
  }
  int ex(int x) {
    if (!ok) return 0;
    const Node& n = at(x);
    if (!plainTy(n.ty) && !isStruct(n.ty) && !isGroup(n.ty) && !(n.op == CALL && n.ty == VOID)) return nope(__LINE__), 0;
    int k = n.ty == VOID ? 0 : words(n.ty);
    if (n.op != LIT && u.folds[x]) {
      W w = n.ty == BOOL ? (W)(r.fold(x) != 0) : B((float)r.fold(x));
      return bcast(&w, 1);
    }
    switch (n.op) {
      case LIT: {
        W w = n.ty == BOOL || isInt(n.ty) ? (W)(int64_t)n.n : B(lit(n.n));
        return bcast(&w, 1);
      }
      case GVAR: {
        if (n.ty == TABLE) return nope(__LINE__), 0;
        const Table& t = u.tables[n.a];
        W w = isInt(t.elem) ? (W)(int64_t)t.vals[0] : B(lit(t.vals[0]));
        return bcast(&w, 1);
      }
      case LOCAL: return slot(n.a);
      case CALL: {
        const Fn& g = u.fns[n.a];
        if (compiled[n.a] == 2 || (g.result != VOID && !plainTy(g.result) && !isStruct(g.result))) return nope(__LINE__), 0;
        std::vector<int> regs;
        for (int i = 0; i < n.nk; i++) {
          if (isGroup(g.types[i])) {  // (the same group in every lane: the caller's, linked to the callee's lane-0 frame)
            const Node& a = at(kid(n, i));
            if (a.op != LOCAL) return nope(__LINE__), 0;
            for (const Link& k : links)
              if (k.f == n.a && k.slot == i && (k.fromF != cur || k.fromSlot != a.a)) return nope(__LINE__), 0;
            links.push_back({n.a, i, cur, a.a});
            regs.push_back(-1);
            continue;
          }
          if (!plainTy(g.types[i]) && !isStruct(g.types[i])) return nope(__LINE__), 0;
          regs.push_back(ex(kid(n, i)));
        }
        if (!compiled[n.a]) {  // (its statements' ops here, which this expression's jump over)
          int outer = cur, j = op({.code = JMP});
          compiled[n.a] = 2, cur = n.a;
          stmt(g.body);
          compiled[n.a] = 1, cur = outer, ops[j].a = (int)ops.size();
        }
        int d = temp(std::max(1, k));
        op({.code = CALLF, .d = d, .a = (int)callArgs.size(), .x = x});
        callArgs.insert(callArgs.end(), regs.begin(), regs.end());
        return d;
      }  // (its registers: nothing in an expression sets one)
      case FIELD: {
        const Node& b = at(kid(n, 0));
        if (isGroup(b.ty)) {  // a resource as a value: read once (Run), if nothing in the unit sets it
          if (b.op != LOCAL || isArray(n.ty) || written(b.ty, n.s)) return nope(__LINE__), 0;
          int d = temp(k);
          op({.code = RUN1, .k = (uint8_t)k, .d = d, .c = cur, .x = x});
          return d;
        }
        if (!isStruct(b.ty)) return nope(__LINE__), 0;
        return ex(kid(n, 0)) + r.fieldAt(b.ty - STRUCT, n.a);
      }
      case SWIZZLE: {
        int v = ex(kid(n, 0)), d = temp(k);
        for (size_t i = 0; i < n.s.size(); i++) {
          const char* c = strchr("xyzw", n.s[i]);
          int from = c ? int(c - "xyzw") : int(strchr("rgba", n.s[i]) - "rgba");
          op({.code = COPY, .d = d + (int)i, .a = v + from});
        }
        return d;
      }
      case NEG: {
        int a = ex(kid(n, 0)), d = temp(k);
        op({.code = n.ty == I32 ? INEG : FNEG, .k = (uint8_t)k, .d = d, .a = a});
        return d;
      }
      case NOT: {
        int a = ex(kid(n, 0)), d = temp(1);
        op({.code = NOT_, .d = d, .a = a});
        return d;
      }
      case BIN: return bin(x);
      case SELECT: {
        int c = ex(kid(n, 0)), d = temp(k);
        if (!canFail(kid(n, 1)) && !canFail(kid(n, 2))) {
          int a = ex(kid(n, 1)), b = ex(kid(n, 2));
          op({.code = SEL, .k = (uint8_t)k, .d = d, .a = a, .b = b, .c = c});
          return d;
        }
        for (int side : {1, 0}) {
          int s = op({.code = SUBM, .sub = (uint8_t)side, .c = c});
          ops[s].a = (int)ops.size();
          int v = ex(kid(n, side ? 1 : 2));
          op({.code = MOVM, .k = (uint8_t)k, .d = d, .a = v});
          ops[s].b = (int)ops.size();
        }
        return d;
      }
      case CONV: {
        int from = at(kid(n, 0)).ty;
        if (!plainTy(from) || isWide(n.ty)) return nope(__LINE__), 0;
        int a = ex(kid(n, 0)), d = temp(1);
        op({.code = CONVF, .d = d, .a = a, .x = x});
        return d;
      }
      case INDEX: {
        const Node& b = at(kid(n, 0));
        if (r.groupList(b)) {
          if (b.op != FIELD || at(kid(b, 0)).op != LOCAL || !plainTy(n.ty)) return nope(__LINE__), 0;
          int i = ex(kid(n, 1)), d = temp(k);
          op({.code = LOAD, .k = (uint8_t)k, .d = d, .a = resFor(kid(n, 0)), .b = i, .x = x});
          return d;
        }
        if (isVec(b.ty) || isMat(b.ty)) {
          int v = ex(kid(n, 0)), i = ex(kid(n, 1)), d = temp(k);
          op({.code = VGET, .k = (uint8_t)k, .d = d, .a = v, .b = i, .x = x});
          return d;
        }
        return nope(__LINE__), 0;
      }
      case BUILTIN: return builtin(x);
      case STRUCT_: {
        int d = temp(k), o = 0;
        for (int i = 0; i < n.nk; i++) {
          int fk = words(u.structs[n.a].fields[i].second), v = ex(kid(n, i));
          op({.code = COPY, .k = (uint8_t)fk, .d = d + o, .a = v}), o += fk;
        }
        return d;
      }
    }
    return nope(__LINE__), 0;
  }
  bool written(int groupTy, const std::string& name) {
    for (const Binding& b : u.groups[groupTy - GROUP].bindings) if (b.name == name) return b.written;
    return true;
  }
  int resFor(int field) {
    if (resOf[field] < 0) resOf[field] = (int)res.size(), res.push_back({field, cur});
    return resOf[field];
  }
  int bin(int x) {
    const Node& n = at(x);
    const Node &l = at(kid(n, 0)), &rt = at(kid(n, 1));
    int op_ = n.a, k = words(n.ty);
    if (op_ == T_AND || op_ == T_OR) {
      int a = ex(kid(n, 0)), d = temp(1);
      if (!canFail(kid(n, 1))) {
        int b = ex(kid(n, 1));
        op({.code = op_ == T_AND ? LAND : LOR, .d = d, .a = a, .b = b});
        return d;
      }
      op({.code = NEZ, .d = d, .a = a});
      int s = op({.code = SUBM, .sub = (uint8_t)(op_ == T_AND), .c = a});  // (&&: where a is true; ||: where it isn't)
      ops[s].a = (int)ops.size();
      int b = ex(kid(n, 1)), t = temp(1);
      op({.code = NEZ, .d = t, .a = b});
      op({.code = MOVM, .d = d, .a = t});
      ops[s].b = (int)ops.size();
      return d;
    }
    if (isWide(l.ty) || isWide(rt.ty) || isHalf(l.ty) || isHalf(rt.ty)) return nope(__LINE__), 0;
    int a = ex(kid(n, 0)), b = ex(kid(n, 1)), d = temp(k);
    bool cmp = n.ty == BOOL && op_ != T_AND && op_ != T_OR;
    auto fast = [&](uint8_t code) { op({.code = code, .sub = 0, .k = (uint8_t)k, .d = d, .a = a, .b = b}); ops.back().c = op_; };
    if (cmp && l.ty == F32) return fast(FCMP), d;
    if (cmp && l.ty == I32) return fast(ICMP), d;
    if (cmp && (l.ty == U32 || l.ty == BOOL)) return fast(UCMP), d;
    if (n.ty == U32 && strchr("+-*&|^", op_) && op_ < 128) return fast(UARITH), d;
    if (n.ty == U32 && (op_ == T_SHL || op_ == T_SHR)) return fast(UARITH), d;
    if (n.ty == I32 && strchr("+-*&|^", op_) && op_ < 128) return fast(IARITH), d;
    if (n.ty == I32 && op_ == T_SHL) return fast(IARITH), d;
    if ((n.ty == F32 || (n.ty >= V2 && n.ty <= V4)) && !isMat(l.ty) && !isMat(rt.ty) && op_ < 128 && strchr("+-*/", op_)) {
      op({.code = FARITH, .sub = (uint8_t)op_, .k = (uint8_t)k, .sa = (uint8_t)(words(l.ty) == 1), .sb = (uint8_t)(words(rt.ty) == 1), .d = d, .a = a, .b = b});
      return d;
    }
    op({.code = GBIN, .k = (uint8_t)k, .d = d, .a = a, .b = b, .x = x});
    return d;
  }
  int builtin(int x) {
    const Node& n = at(x);
    int k = words(n.ty);
    if (n.a == B_VEC) {
      int d = temp(k), o = 0;
      for (int i = 0; i < n.nk; i++) {
        int ck = words(at(kid(n, i)).ty), v = ex(kid(n, i));
        op({.code = COPY, .k = (uint8_t)ck, .d = d + o, .a = v}), o += ck;
      }
      for (; o < k; o++) op({.code = COPY, .d = d + o, .a = d});
      return d;
    }
    if (n.a == B_FROM_BITS || n.a == B_BITS) return ex(kid(n, 0));
    if (n.a == B_COUNT_ONES || n.a == B_LEADING_ZEROS) {
      int a = ex(kid(n, 0)), d = temp(1);
      op({.code = n.a == B_COUNT_ONES ? POPCNT : CLZ, .d = d, .a = a});
      return d;
    }
    if (n.a == B_LENGTH) {
      const Node& l = at(kid(n, 0));
      if (!r.groupList(l) || at(kid(l, 0)).op != LOCAL) return nope(__LINE__), 0;
      int d = temp(1);
      op({.code = LENGTH, .d = d, .a = resFor(kid(n, 0))});
      return d;
    }
    if (!Run::isMath(n.a) || isHalf(n.ty) || n.nk > 3) return nope(__LINE__), 0;
    int a[3] = {-1, -1, -1};
    for (int i = 0; i < n.nk; i++) {
      if (!plainTy(at(kid(n, i)).ty) || words(at(kid(n, i)).ty) > 4) return nope(__LINE__), 0;
      a[i] = ex(kid(n, i));
    }
    int d = temp(k);
    op({.code = GMATH, .k = (uint8_t)k, .d = d, .a = a[0], .b = a[1], .c = a[2], .x = x});
    return d;
  }
  // x compiled as an expression of its own (a statement's), its temporaries free after
  void expr(int x) {
    int t0 = temps, from = (int)ops.size(), reg = ex(x);
    exAt[x] = {from, (int)ops.size(), reg};
    temps = t0;
    (void)t0;
  }

  // ---- statements: which can be compiled, their expressions compiled ----
  void stmt(int x) {
    if (!ok) return;
    const Node& n = at(x);
    switch (n.op) {
      case BLOCK: for (int i = 0; i < n.nk; i++) stmt(kid(n, i)); return;
      case VAR: if (!plainTy(n.ty) && !isStruct(n.ty)) nope(__LINE__); else hold(kid(n, 0)); return;
      case ASSIGN: {
        const Node& t = at(kid(n, 0));
        hold(kid(n, 1));
        if (t.op == LOCAL) return;
        const Node& b = at(kid(t, 0));
        if (t.op == SWIZZLE && b.op == LOCAL && t.s.size() == 1) return;
        if (t.op == INDEX && b.op == LOCAL && isVec(b.ty)) return hold(kid(t, 1));
        if (t.op == INDEX && r.groupList(b) && at(kid(b, 0)).op == LOCAL && plainTy(t.ty)) { resFor(kid(t, 0)); return hold(kid(t, 1)); }
        nope(__LINE__);
        return;
      }
      case IF: {
        int conds = (n.nk - n.b) / 2;
        for (int i = 0; i < conds; i++) hold(kid(n, 2 * i)), stmt(kid(n, 2 * i + 1));
        if (n.b) stmt(kid(n, n.nk - 1));
        return;
      }
      case WHILE: hold(kid(n, 0)), stmt(kid(n, 1)); return;
      case FOR: {  // (its end kept: a register of its own)
        hold(kid(n, 0)), hold(kid(n, 1));
        Ex& e = exAt[kid(n, 1)];
        if (ok && e.reg < frameWords) {
          int d = temp(1);
          op({.code = COPY, .d = d, .a = e.reg});
          e.to = (int)ops.size(), e.reg = d;
        }
        stmt(kid(n, 2));
        return;
      }
      case RETURN: if (n.nk) { if (cur == fi) nope(__LINE__); else hold(kid(n, 0)); } return;
      case CALL: hold(x); return;
      case BREAK: case CONTINUE: return;
      case SWITCH: {
        hold(kid(n, 0));
        for (int i = 1; i < n.nk; i++) stmt(kid(at(kid(n, i)), 0));
        return;
      }
    }
    nope(__LINE__);  // (a call's, a builtin's statement, a discard)
  }
  // an expression whose value a statement holds while others run (a loop's end): its registers its own
  void hold(int x) {
    if (!ok) return;
    int from = (int)ops.size(), reg = ex(x);
    exAt[x] = {from, (int)ops.size(), reg};
  }

  // ---- running ----
  std::vector<Run::Frame> frames;     // each fn's frame for Run (what it reads: resources), lane 0's
  std::vector<std::vector<W>> fw;     // their words: the entry's arguments, the others' groups
  M returned = 0, brk = 0, cont = 0;
  static M bit(int l) { return M(1) << l; }

  // the gang's lanes (n, their arguments' words, word after word, lane after lane within: args[i * n + l]); false:
  // a resource isn't bytes (Gang runs them)
  bool run(const W* args, int n) {
    int aw = fn.argWords;
    for (int i = 0; i < aw; i++) {
      W* s = R(i);
      for (int l = 0; l < n; l++) s[l] = args[(size_t)i * n + l];
    }
    if (frames.empty()) {
      frames.resize(u.fns.size()), fw.resize(u.fns.size());
      for (size_t f = 0; f < u.fns.size(); f++) {
        const Fn& g = u.fns[f];
        fw[f].assign(std::max(1, g.frame.empty() ? 0 : g.frame.back()), 0);
        frames[f] = {&g, fw[f].data(), &g.frame, nullptr};
      }
    }
    for (int i = 0; i < aw; i++) fw[fi][i] = args[(size_t)i * n];
    for (const Link& k : links) fw[k.f][u.fns[k.f].frame[k.slot]] = fw[k.fromF][u.fns[k.fromF].frame[k.fromSlot]];
    Run::Frame* outer = r.fr;
    r.fr = &frames[fi];
    struct Back { Run& r; Run::Frame* f; ~Back() { r.fr = f; } } back{r, outer};
    for (Res& e : res) {  // each storage list, found once (the lanes' groups are the call's)
      const Node& b = at(e.field);
      r.fr = &frames[e.f];
      V v = r.resource(b);
      size_t bytes;
      e.ty = u.arrays[b.ty - ARRAY].elem, e.st = r.strideB(e.ty), e.p = nullptr, e.l = nullptr;
      if (r.packed(b, v, e.p, bytes)) e.len = (W)(bytes / e.st);
      else if (is(v, K::List)) e.l = as<List>(v), e.len = (W)e.l->size();
      else return false;  // (Gang says what's wrong)
      e.plain = !isHalf(e.ty) && r.sizeB(e.ty) == 4 * words(e.ty) && !isStruct(e.ty) && !isMat(e.ty);
    }
    returned = brk = cont = 0, cur = fi, r.fr = &frames[fi];
    M all = n == 64 ? ~M(0) : bit(n) - 1;
    block(fn.body, all);
    return true;
  }
  void exec(int from, int to, M m) {
    if (!m) return;
    int lo = std::countr_zero(m), hi = L - std::countl_zero(m);  // (each op runs for lanes lo .. hi)
    for (int i = from; i < to; i++) {
      const Op& o = ops[i];
      W* d = R(o.d >= 0 ? o.d : 0);
      const W* a = o.a >= 0 ? R(o.a) : nullptr;
      const W* b = o.b >= 0 ? R(o.b) : nullptr;
      if (simple(o, d, a, b, lo, hi, m)) continue;
      switch (o.code) {
        case GBIN: {
          const Node& n = at(o.x);
          int ka = words(at(kid(n, 0)).ty), kb = words(at(kid(n, 1)).ty);
          Gang::each(m, [&](int l) {
            W la[16], lb[16], lo[16];
            for (int i = 0; i < ka; i++) la[i] = a[i * L + l];
            for (int i = 0; i < kb; i++) lb[i] = b[i * L + l];
            r.binaryOn(n, la, lb, lo);
            for (int i = 0; i < o.k; i++) d[i * L + l] = lo[i];
          });
          break;
        }
        case GMATH: {
          const Node& n = at(o.x);
          const W* c = o.c >= 0 ? R(o.c) : nullptr;
          int ka = words(at(kid(n, 0)).ty), kb = n.nk > 1 ? words(at(kid(n, 1)).ty) : 0, kc = n.nk > 2 ? words(at(kid(n, 2)).ty) : 0;
          Gang::each(m, [&](int l) {
            W la[4] = {}, lb[4] = {}, lc[4] = {}, lo[4];
            for (int i = 0; i < ka; i++) la[i] = a[i * L + l];
            for (int i = 0; i < kb; i++) lb[i] = b[i * L + l];
            for (int i = 0; i < kc; i++) lc[i] = c[i * L + l];
            r.mathOn(n, la, lb, lc, lo);
            for (int i = 0; i < o.k; i++) d[i * L + l] = lo[i];
          });
          break;
        }
        case CONVF: {  // as Run::calc's CONV
          const Node& n = at(o.x);
          int from = at(kid(n, 0)).ty;
          bool fromFloat = from == F32 || from == F16;
          if (n.ty == F32 || n.ty == F16) {
            if (fromFloat) memmove(d + lo, a + lo, sizeof(W) * (hi - lo));
            else if (from == I32) for (int l = lo; l < hi; l++) d[l] = B((float)(int32_t)a[l]);
            else for (int l = lo; l < hi; l++) d[l] = B((float)a[l]);
          } else if (!fromFloat) memmove(d + lo, a + lo, sizeof(W) * (hi - lo));
          else if (n.ty == U32) for (int l = lo; l < hi; l++) d[l] = toU32(F(a[l]));
          else for (int l = lo; l < hi; l++) d[l] = toI32(F(a[l]));
          break;
        }
        case POPCNT: for (int l = lo; l < hi; l++) d[l] = (W)std::popcount(a[l]); break;
        case CLZ: for (int l = lo; l < hi; l++) d[l] = (W)std::countl_zero(a[l]); break;
        case LOAD: {
          const Res& e = res[o.a];
          const Node& n = at(o.x);
          Gang::each(m, [&](int l) {
            W i = b[l];
            if (i >= e.len) r.fail(n, "index %ld of a storage list of %ld", (long)i, (long)e.len);
            W lo[64];
            if (e.l) wordsOf(u, r, e.l->v()[i], e.ty, lo, [&] { return r.what(at(e.field)) + "[i]"; });
            else {
              uint8_t* p = e.p + (size_t)i * e.st;
              if (e.plain) { for (int w = 0; w < o.k; w++) memcpy(&d[w * L + l], p + 4 * w, 4); return; }
              r.bytes(e.ty, p, lo, true);
            }
            for (int w = 0; w < o.k; w++) d[w * L + l] = lo[w];
          });
          break;
        }
        case LENGTH: for (int l = lo; l < hi; l++) d[l] = res[o.a].len; break;
        case RUN1: {
          W w[64];
          r.eval(o.x, w);
          for (int i = 0; i < o.k; i++) for (int l = lo; l < hi; l++) d[i * L + l] = w[i];
          break;
        }
        case VGET: {
          const Node& n = at(o.x);
          int bt = at(kid(n, 0)).ty, sz = size(bt);
          Gang::each(m, [&](int l) {
            W c = b[l];
            if (c >= (W)sz) r.fail(n, isMat(bt) ? "index %ld of a matrix of %ld columns" : "index %ld of a vector of %ld", (long)c, (long)sz);
            int from = isMat(bt) ? (int)c * sz : (int)c;
            for (int w = 0; w < o.k; w++) d[w * L + l] = a[(from + w) * L + l];
          });
          break;
        }
        case CALLF: {
          const Node& n = at(o.x);
          const Fn& g = u.fns[n.a];
          for (int j = 0; j < n.nk; j++) if (callArgs[o.a + j] >= 0) put(base[n.a] + g.frame[j], R(callArgs[o.a + j]), words(g.types[j]), m);
          int outer = cur, outerRet = retReg;
          M outerReturned = returned, outerBrk = brk, outerCont = cont;
          cur = n.a, retReg = o.d, returned = brk = cont = 0, r.fr = &frames[n.a];
          block(g.body, m);
          r.fr = &frames[outer];
          cur = outer, retReg = outerRet, returned = outerReturned, brk = outerBrk, cont = outerCont;
          break;
        }
        case JMP: i = o.a - 1; break;
        case SUBM: {
          const W* c = R(o.c);
          M s = 0;
          Gang::each(m, [&](int l) { if ((c[l] != 0) == (o.sub != 0)) s |= bit(l); });
          if (s) exec(o.a, o.b, s);
          i = o.b - 1;
          break;
        }
      }
    }
  }
  // the ops of a loop over the lanes alone (no call, nothing that fails): false for the others. (On x86_64 Linux, built
  // for x86-64-v2 (SSE), it is also made for AVX2 and AVX-512, the CPU's picked when it first runs; nothing in it is
  // a lambda, which clang 18's clones leave undefined.)
#if defined(__x86_64__) && defined(__linux__)
  __attribute__((target_clones("arch=x86-64-v4", "arch=x86-64-v3", "default")))
#endif
  bool simple(const Op& o, W* d, const W* a, const W* b, int lo, int hi, M m) {
    switch (o.code) {
      case COPY: for (int w = 0; w < o.k; w++) memmove(d + w * L + lo, a + w * L + lo, sizeof(W) * (hi - lo)); break;
      case MOVM:
        for (int w = 0; w < o.k; w++) for (int l = lo; l < hi; l++) d[w * L + l] = (m >> l & 1) ? a[w * L + l] : d[w * L + l];
        break;
      case FARITH:
        for (int w = 0; w < o.k; w++) {
        const W* x = a + (o.sa ? 0 : w * L);
        const W* y = b + (o.sb ? 0 : w * L);
        W* z = d + w * L;
        switch (o.sub) {
          case '+': for (int l = lo; l < hi; l++) z[l] = B(F(x[l]) + F(y[l])); break;
          case '-': for (int l = lo; l < hi; l++) z[l] = B(F(x[l]) - F(y[l])); break;
          case '*': for (int l = lo; l < hi; l++) z[l] = B(F(x[l]) * F(y[l])); break;
          default: for (int l = lo; l < hi; l++) z[l] = B(F(x[l]) / F(y[l])); break;
        }
        }
        break;
      case FCMP: cmp<float>(o.c, d, a, b, lo, hi); break;
      case ICMP: cmp<int32_t>(o.c, d, a, b, lo, hi); break;
      case UCMP: cmp<W>(o.c, d, a, b, lo, hi); break;
      case UARITH: case IARITH:
        switch (o.c) {
        case '+': for (int l = lo; l < hi; l++) d[l] = a[l] + b[l]; break;
        case '-': for (int l = lo; l < hi; l++) d[l] = a[l] - b[l]; break;
        case '*': for (int l = lo; l < hi; l++) d[l] = a[l] * b[l]; break;
        case '&': for (int l = lo; l < hi; l++) d[l] = a[l] & b[l]; break;
        case '|': for (int l = lo; l < hi; l++) d[l] = a[l] | b[l]; break;
        case '^': for (int l = lo; l < hi; l++) d[l] = a[l] ^ b[l]; break;
        case T_SHL: for (int l = lo; l < hi; l++) d[l] = a[l] << (b[l] & 31); break;
        default: for (int l = lo; l < hi; l++) d[l] = a[l] >> (b[l] & 31); break;  // (u32's T_SHR)
        }
        break;
      case FNEG: for (int w = 0; w < o.k; w++) for (int l = lo; l < hi; l++) d[w * L + l] = B(-F(a[w * L + l])); break;
      case INEG: for (int w = 0; w < o.k; w++) for (int l = lo; l < hi; l++) d[w * L + l] = 0u - a[w * L + l]; break;
      case NOT_: for (int l = lo; l < hi; l++) d[l] = !a[l]; break;
      case NEZ: for (int l = lo; l < hi; l++) d[l] = a[l] != 0; break;
      case LAND: for (int l = lo; l < hi; l++) d[l] = a[l] && b[l]; break;
      case LOR: for (int l = lo; l < hi; l++) d[l] = a[l] || b[l]; break;
      case SEL: {
        const W* c = R(o.c);
        for (int w = 0; w < o.k; w++) for (int l = lo; l < hi; l++) d[w * L + l] = c[l] ? a[w * L + l] : b[w * L + l];
        break;
      }
      default: return false;
    }
    return true;
  }
  template <class T> static T lane(W w) { if constexpr (std::is_same_v<T, float>) return F(w); else return (T)w; }
  template <class T> static void cmp(int op_, W* d, const W* a, const W* b, int lo, int hi) {
    switch (op_) {
      case T_EQ: for (int l = lo; l < hi; l++) d[l] = lane<T>(a[l]) == lane<T>(b[l]); break;
      case T_NE: for (int l = lo; l < hi; l++) d[l] = !(lane<T>(a[l]) == lane<T>(b[l])); break;
      case '<': for (int l = lo; l < hi; l++) d[l] = lane<T>(a[l]) < lane<T>(b[l]); break;
      case T_LE: for (int l = lo; l < hi; l++) d[l] = lane<T>(a[l]) <= lane<T>(b[l]); break;
      case '>': for (int l = lo; l < hi; l++) d[l] = lane<T>(a[l]) > lane<T>(b[l]); break;
      default: for (int l = lo; l < hi; l++) d[l] = lane<T>(a[l]) >= lane<T>(b[l]); break;
    }
  }
  W* value(int x, M m) {  // x's value (compiled as a statement's expression)
    const Ex& e = exAt[x];
    exec(e.from, e.to, m);
    return R(e.reg);
  }
  static M set(const W* c, M m) {  // the lanes of m whose c isn't 0
    M yes = 0;
    for (int l = 0; l < L; l++) yes |= M(c[l] != 0) << l;
    return yes & m;
  }
  M truth(int x, M m) {
    return set(value(x, m), m);
  }
  void put(int reg, const W* v, int k, M m) {  // registers reg.. = v in the lanes of m
    W* d = R(reg);
    if (d == v) return;
    if (m == ~M(0)) { memmove(d, v, sizeof(W) * L * k); return; }
    if (!m) return;
    int lo = std::countr_zero(m), hi = L - std::countl_zero(m);
    for (int w = 0; w < k; w++) for (int l = lo; l < hi; l++) d[w * L + l] = (m >> l & 1) ? v[w * L + l] : d[w * L + l];
  }
  M live(M m) { return m & ~returned & ~brk & ~cont; }
  void block(int x, M m) {
    const Node& b = at(x);
    for (int i = 0; i < b.nk; i++) {
      M now = live(m);
      if (!now) return;
      stat(kid(b, i), now);
    }
  }
  void stat(int x, M m) {
    const Node& n = at(x);
    switch (n.op) {
      case VAR: return put(slot(n.a), value(kid(n, 0), m), words(n.ty), m);
      case ASSIGN: return assign(n, m);
      case IF: {
        int conds = (n.nk - n.b) / 2;
        M rest = m;
        for (int i = 0; i < conds && rest; i++) {
          M yes = truth(kid(n, 2 * i), rest);
          if (yes) block(kid(n, 2 * i + 1), yes);
          rest &= ~yes;
        }
        if (n.b && rest) block(kid(n, n.nk - 1), rest);
        return;
      }
      case WHILE: case FOR: return loop(n, m);
      case RETURN:
        if (n.nk) put(retReg, value(kid(n, 0), m), words(at(kid(n, 0)).ty), m);
        returned |= m;
        return;
      case CALL: value(x, m); return;
      case BREAK: brk |= m; return;
      case CONTINUE: cont |= m; return;
      case SWITCH: {
        const W* v = value(kid(n, 0), m);
        M rest = m;
        int otherwise = -1;
        for (int i = 1; i < n.nk; i++) {
          const Node& arm = at(kid(n, i));
          if (arm.b < 0) { otherwise = kid(arm, 0); continue; }
          M hit = 0;
          Gang::each(rest, [&](int l) {
            for (int j = 0; j < arm.b; j++)
              if ((W)(int64_t)u.vals[arm.a + j] == v[l]) { hit |= bit(l); break; }
          });
          if (hit) block(kid(arm, 0), hit);
          rest &= ~hit;
        }
        if (otherwise >= 0 && rest) block(otherwise, rest);
        return;
      }
    }
  }
  void loop(const Node& n, M m) {
    M outerBrk = brk, outerCont = cont;
    brk = cont = 0;
    bool isFor = n.op == FOR;
    W* i = isFor ? R(slot(n.a)) : nullptr;
    const W* end = nullptr;
    if (isFor) {
      end = value(kid(n, 1), m);  // (its registers its own: hold())
      put(slot(n.a), value(kid(n, 0), m), 1, m);
    }
    for (;;) {
      M on = m & ~returned & ~brk;
      if (!on) break;
      M go = 0;
      if (isFor) {
        for (int l = 0; l < L; l++) go |= M(forBefore(n.ty, i[l], end[l])) << l;
        go &= on;
      }
      else go = truth(kid(n, 0), on);
      m = go;
      if (!go) break;
      block(kid(n, isFor ? 2 : 1), go);
      cont = 0;
      if (isFor) Gang::each(go & ~brk & ~returned, [&](int l) { i[l] = forNext(n.ty, i[l]); });
    }
    brk = outerBrk, cont = outerCont;
  }
  void assign(const Node& n, M m) {
    const Node& t = at(kid(n, 0));
    int k = words(t.ty);
    const W* v = value(kid(n, 1), m);
    if (t.op == LOCAL) return put(slot(t.a), v, k, m);
    const Node& b = at(kid(t, 0));
    if (t.op == SWIZZLE) {
      int c = int(strchr("xyzw", t.s[0]) ? strchr("xyzw", t.s[0]) - "xyzw" : strchr("rgba", t.s[0]) - "rgba");
      return put(slot(b.a) + c, v, 1, m);
    }
    const W* i = value(kid(t, 1), m);
    if (b.op == LOCAL) {  // a local vector's component
      int sz = size(b.ty);
      W* s = R(slot(b.a));
      Gang::each(m, [&](int l) {
        if (i[l] >= (W)sz) r.fail(t, "index %ld of a vector of %ld", (long)i[l], (long)sz);
        s[i[l] * L + l] = v[l];
      });
      return;
    }
    const Res& e = res[resOf[kid(t, 0)]];  // a storage list's element
    Gang::each(m, [&](int l) {
      if (i[l] >= e.len) r.fail(t, "index %ld of a storage list of %ld", (long)i[l], (long)e.len);
      W lo[64];
      for (int w = 0; w < k; w++) lo[w] = v[w * L + l];
      if (e.l) { V nv = r.update(e.l->v()[i[l]], e.ty, lo); e.l->v()[i[l]] = nv; return; }
      uint8_t* p = e.p + (size_t)i[l] * e.st;
      if (e.plain) memcpy(p, lo, 4 * k);
      else r.bytes(e.ty, p, lo, false);
    });
  }
};
