// A gpu fn on the CPU: its unit (gpu_ir.h) run as the GPU runs its WGSL, in f32, u32 and i32. Each + - * / rounds to f32
// as the GPU's does, u32 and i32 arithmetic wraps, and u32() or i32() of an f32 drops its fraction and stays in range,
// so a gpu fn computes the same bits on both wherever WGSL fixes them. WGSL leaves some results to the GPU: / and
// sqrt within a few ulps, and sin, exp, pow and the rest (computed here as std/math's, rounded to f32) within its own
// bounds; there the two agree that closely rather than exactly.
//
// A gpu fn's compiled body calls gpu@call(its symbol, [its arguments]) (compile.cpp), which runs it here. Values are
// 32-bit words: a number, a u32, an i32 or a bool one, a vector one per component, a matrix its columns, a struct its
// fields, a list its elements. A group is one: which of the call's groups (fut maps of its resources) it is; a resource
// is read from its fut value (a storage list an element at a time) and set in place, so the caller sees what the gpu fn
// set, as it would read back a storage buffer. A resource's value is its fut value (a map, a list of them, ...) or the
// bytes the GPU reads (an f32s, u32s, i32s or u8s), laid out as WGSL lays it out (gpuPack makes them).
#pragma clang fp contract(off)
#include "compile.h"
#include <cmath>
#include <array>
#include <cstring>

namespace fmath {
double sin(double), cos(double), tan(double), asin(double), acos(double), atan(double), atan2(double, double);
double exp(double), log(double), log2(double), pow(double, double);
}  // namespace fmath

namespace gpu {
namespace {
using W = uint32_t;
float F(W w) { float f; memcpy(&f, &w, 4); return f; }
W B(float f) { W w; memcpy(&w, &f, 4); return w; }
double litD(double n) {  // a literal as its WGSL reads it: written to 9 digits (wgsl.cpp)
  char b[40];
  snprintf(b, sizeof b, "%.9g", n);
  return strtod(b, nullptr);
}
float lit(double n) { return (float)litD(n); }  // and as an f32
// WGSL's pow(x, y) is exp2(y * log2(x)): with x < 0 (or 0 and y <= 0) there is no result, and GPUs give NaN
double pow(double x, double y) { return x < 0 || (x == 0 && y <= 0) ? NAN : fmath::pow(x, y); }
W toI32(float f) {  // WGSL's i32(f): toward zero, within -2^31 .. the largest f32 below 2^31
  if (f != f) return 0;
  if (f <= -2147483648.0f) return 0x80000000u;
  if (f >= 2147483520.0f) return 2147483520u;
  return (W)(int32_t)f;
}
W toU32(float f) {  // WGSL's u32(f): toward zero, within 0 .. the largest f32 below 2^32
  if (!(f > 0)) return 0;
  if (f >= 4294967040.0f) return 4294967040u;
  return (W)f;
}

// ---- textures on the CPU: an image (gpu.image's map: width, height, format, levels, each level's bytes) and a sampler
// (a map of WebGPU's sampler fields), read and filtered as WebGPU says (textures.md) ----
enum Fmt { RGBA8, RGBA8_SRGB, BGRA8, BGRA8_SRGB, R8, RG8, RGBA16F, R16F, RG16F, R32F, RG32F, RGBA32F, DEPTH32F };
struct FmtInfo { const char* name; int bytes; };
const FmtInfo FORMATS[] = {{"rgba8unorm", 4}, {"rgba8unorm-srgb", 4}, {"bgra8unorm", 4}, {"bgra8unorm-srgb", 4}, {"r8unorm", 1},
                           {"rg8unorm", 2}, {"rgba16float", 8}, {"r16float", 2}, {"rg16float", 4}, {"r32float", 4}, {"rg32float", 8}, {"rgba32float", 16}, {"depth32float", 4}};
struct Image {
  int w = 0, h = 0, fmt = RGBA8, texel = 4;
  std::vector<const uint8_t*> levels;
  int width(int l) const { return std::max(1, w >> l); }
  int height(int l) const { return std::max(1, h >> l); }
};
float half(uint16_t x) {  // a float16, widened exactly
  int e = (x >> 10) & 31, m = x & 1023;
  float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? (m ? NAN : INFINITY) : std::ldexp((float)(m | 1024), e - 25);
  return x & 0x8000 ? -v : v;
}
float srgb(int c) {  // an sRGB byte, decoded to linear
  static float table[256];
  static bool made = false;
  if (!made) {
    for (int i = 0; i < 256; i++) {
      double v = i / 255.0;
      table[i] = (float)(v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4));
    }
    made = true;
  }
  return table[c];
}
struct Sampler {
  bool magLinear = false, minLinear = false, mipLinear = false;
  int address[2] = {0, 0};  // 0 clamp-to-edge, 1 repeat, 2 mirror-repeat
  float lodMin = 0, lodMax = 32;
};

struct Run;
void wordsOf(const Unit& u, Run& r, V v, int t, W* out, const std::string& what);
V valueOf(const Unit& u, Run& r, int t, const W* w);

struct Run {
  const Unit& u;
  std::vector<V> groups;  // the groups the call was given (each a map), which a group's word indexes
  std::vector<std::vector<int>> offsets;  // each fn's slots' words in its frame (and the frame's size last)
  enum Flow { NEXT, RET, BRK, CONT };
  struct Frame { const Fn* fn; std::vector<W> w; const std::vector<int>* at; W* ret; };
  Frame* fr = nullptr;
  int depth = 0;
  bool discarded = false;  // a fragment's discard ran: nothing after it matters (a gpu fn changes nothing outside it)
  // A quad's lane (gpuQuad): one of the 4 pixels a fragment runs beside, (x, y) (x+1, y) (x, y+1) (x+1, y+1). Its
  // derivatives' arguments go in trace (with each one's node), and the first known.size() have their results there; at
  // one not known yet, the run stops. A discard makes the lane a helper, which runs on (its neighbours' derivatives read it)
  // and sets nothing; quiet: a run whose stores don't count either. lane < 0: a pixel alone, whose derivatives are 0.
  struct Trace { std::vector<int> nodes; std::vector<std::vector<W>> args; };
  int lane = -1;
  Trace* trace = nullptr;
  const std::vector<std::array<std::vector<W>, 4>>* known = nullptr;
  bool helper = false, quiet = false;

  int words(int t) {
    if (isArray(t)) return words(u.arrays[t - ARRAY].elem) * (int)u.arrays[t - ARRAY].n;
    if (isGroup(t)) return 1;
    if (t >= STRUCT) {
      int n = 0;
      for (auto& [_, ft] : u.structs[t - STRUCT].fields) n += words(ft);
      return n;
    }
    if (isVec(t)) return size(t);
    if (isMat(t)) return size(t) * size(t);
    return t == VOID ? 0 : 1;
  }
  // WGSL's layout of a type in a buffer (uniform and storage alike for the types a resource can hold): its alignment,
  // its size, and its words to and from its bytes (padding left as it is)
  static int roundUp(int a, int n) { return (n + a - 1) / a * a; }
  int alignB(int t) {
    if (isArray(t)) return alignB(u.arrays[t - ARRAY].elem);
    if (isStruct(t)) {
      int a = 4;
      for (auto& [_, ft] : u.structs[t - STRUCT].fields) a = std::max(a, alignB(ft));
      return a;
    }
    if (isVec(t)) return size(t) == 2 ? 8 : 16;
    if (isMat(t)) return alignB(V2 + size(t) - 2);
    return 4;
  }
  int strideB(int t) { return roundUp(alignB(t), sizeB(t)); }  // an array's element's
  int sizeB(int t) {
    if (isArray(t)) return strideB(u.arrays[t - ARRAY].elem) * (int)u.arrays[t - ARRAY].n;
    if (isStruct(t)) {
      int o = 0;
      for (auto& [_, ft] : u.structs[t - STRUCT].fields) o = roundUp(alignB(ft), o) + sizeB(ft);
      return roundUp(alignB(t), o);
    }
    if (isVec(t)) return 4 * size(t);
    if (isMat(t)) return size(t) * roundUp(alignB(V2 + size(t) - 2), 4 * size(t));
    return 4;
  }
  void bytes(int t, uint8_t* p, W* w, bool load) {  // load: p's bytes into w; else w into p
    auto move = [&](uint8_t* b, W* x, int n) { load ? memcpy(x, b, 4 * n) : memcpy(b, x, 4 * n); };
    if (isArray(t)) {
      int e = u.arrays[t - ARRAY].elem, st = strideB(e), k = words(e);
      for (uint32_t i = 0; i < u.arrays[t - ARRAY].n; i++) bytes(e, p + i * st, w + i * k, load);
    } else if (isStruct(t)) {
      int o = 0, at = 0;
      for (auto& [_, ft] : u.structs[t - STRUCT].fields) {
        o = roundUp(alignB(ft), o);
        bytes(ft, p + o, w + at, load);
        o += sizeB(ft), at += words(ft);
      }
    } else if (isMat(t)) {
      int k = size(t), st = roundUp(alignB(V2 + k - 2), 4 * k);
      for (int c = 0; c < k; c++) move(p + c * st, w + c * k, k);
    } else move(p, w, words(t));
  }
  int fieldAt(int st, int i) {
    int n = 0;
    for (int k = 0; k < i; k++) n += words(u.structs[st].fields[k].second);
    return n;
  }
  const Node& at(int x) { return u.nodes[x]; }
  int kid(const Node& n, int i) { return u.kid(n, i); }
  [[noreturn]] void fail(const Node& n, const char* fmt, long a = 0, long b = 0) {
    char m[256];
    snprintf(m, sizeof m, fmt, a, b);
    ERR("@index %s (%s:%d, in gpu fn %s)", m, fr->fn->file.c_str(), n.line, fr->fn->name.c_str());
  }

  // ---- expressions: x's value into out ----
  W evalU(int x) { W w; eval(x, &w); return w; }
  float evalF(int x) { W w; eval(x, &w); return F(w); }
  void eval(int x, W* out) {
    const Node& n = at(x);
    if (discarded) { memset(out, 0, 4 * words(n.ty)); return; }
    if (n.op != LIT && u.folds[x]) { *out = n.ty == BOOL ? (W)(fold(x) != 0) : B((float)fold(x)); return; }
    switch (n.op) {
      case LIT: *out = n.ty == BOOL || isInt(n.ty) ? (W)(int64_t)n.n : B(lit(n.n)); return;
      case LOCAL: memcpy(out, fr->w.data() + (*fr->at)[n.a], 4 * words(n.ty)); return;
      case GVAR: {  // a gpu var that is a number (a table is read by INDEX)
        const Table& t = u.tables[n.a];
        *out = isInt(t.elem) ? (W)(int64_t)t.vals[0] : B(lit(t.vals[0]));
        return;
      }
      case INDEX: return index(n, out);
      case FIELD: {
        const Node& b = at(kid(n, 0));
        if (isGroup(b.ty)) {
          V v = resource(n);
          if (uint8_t* p = whole(n, v)) return bytes(n.ty, p, out, true);
          return wordsOf(u, *this, v, n.ty, out, what(n));
        }
        std::vector<W> s(words(b.ty));
        eval(kid(n, 0), s.data());
        memcpy(out, s.data() + fieldAt(b.ty - STRUCT, n.a), 4 * words(n.ty));
        return;
      }
      case SWIZZLE: {
        W v[4];
        eval(kid(n, 0), v);
        for (size_t i = 0; i < n.s.size(); i++) {
          const char* c = strchr("xyzw", n.s[i]);
          out[i] = v[c ? c - "xyzw" : strchr("rgba", n.s[i]) - "rgba"];
        }
        return;
      }
      case METHOD: return method(n, out);
      case NEG: {
        int k = words(n.ty);
        eval(kid(n, 0), out);
        for (int i = 0; i < k; i++) out[i] = n.ty == I32 ? 0u - out[i] : B(-F(out[i]));  // (an i32 wraps)
        return;
      }
      case NOT: *out = !evalU(kid(n, 0)); return;
      case BIN: return binary(n, out);
      case SELECT: return eval(kid(n, evalU(kid(n, 0)) ? 1 : 2), out);
      case CONV: {  // between f32 and u32 or i32 as WGSL converts; between u32 and i32, the same bits
        W w = evalU(kid(n, 0));
        int from = at(kid(n, 0)).ty;
        if (n.ty == F32) *out = B(from == I32 ? (float)(int32_t)w : (float)w);
        else if (from != F32) *out = w;
        else *out = n.ty == U32 ? toU32(F(w)) : toI32(F(w));
        return;
      }
      case CALL: {
        const Fn& f = u.fns[n.a];
        std::vector<W> args;
        for (int i = 0; i < n.nk; i++) {
          size_t at = args.size();
          args.resize(at + words(f.types[i]));
          eval(kid(n, i), args.data() + at);
        }
        return call(n.a, args.data(), out);
      }
      case BUILTIN: return builtin(n, out);
      case ARRAY_: {
        if (!n.nk) { memset(out, 0, 4 * words(n.ty)); return; }
        int k = words(u.arrays[n.ty - ARRAY].elem);
        for (int i = 0; i < n.nk; i++) eval(kid(n, i), out + i * k);
        return;
      }
      case STRUCT_: {
        int o = 0;
        for (int i = 0; i < n.nk; i++) eval(kid(n, i), out + o), o += words(u.structs[n.a].fields[i].second);
        return;
      }
    }
  }
  // An expression of f32 literals alone (u.folds) is, in WGSL, of abstract floats: computed in double when the shader is
  // made, and rounded to f32 once, where it is used.
  double fold(int x) {
    const Node& n = at(x);
    auto k = [&](int i) { return fold(kid(n, i)); };
    switch (n.op) {
      case LIT: return n.ty == BOOL ? n.n : litD(n.n);
      case NEG: return -k(0);
      case SELECT: return k(0) ? k(1) : k(2);
      case BIN: {
        double a = k(0), b = k(1);
        switch (n.a) {
          case '+': return a + b;
          case '-': return a - b;
          case '*': return a * b;
          case '/': return a / b;
          case '%': return n.b ? a - b * std::floor(a / b) : std::fmod(a, b);
          case T_EQ: return a == b;
          case T_NE: return a != b;
          case '<': return a < b;
          case T_LE: return a <= b;
          case '>': return a > b;
          case T_GE: return a >= b;
        }
        break;
      }
      case BUILTIN: {
        double a = k(0), b = n.nk > 1 ? k(1) : 0, c = n.nk > 2 ? k(2) : 0;
        switch (n.a) {
          case B_SQRT: return std::sqrt(a);
          case B_FLOOR: return std::floor(a);
          case B_TRUNC: return std::trunc(a);
          case B_CEIL: return std::ceil(a);
          case B_ABS: return std::fabs(a);
          case B_SIGN: return a > 0 ? 1 : a < 0 ? -1 : 0;
          case B_FRACT: return a - std::floor(a);
          case B_ACOS: return fmath::acos(a);
          case B_ASIN: return fmath::asin(a);
          case B_ATAN: return fmath::atan(a);
          case B_COS: return fmath::cos(a);
          case B_SIN: return fmath::sin(a);
          case B_TAN: return fmath::tan(a);
          case B_EXP: return fmath::exp(a);
          case B_LOG: return fmath::log(a);
          case B_LOG2: return fmath::log2(a);
          case B_ATAN2: return fmath::atan2(a, b);
          case B_POW: return pow(a, b);
          case B_MIN: return std::fmin(a, b);
          case B_MAX: return std::fmax(a, b);
          case B_CLAMP: return std::fmin(std::fmax(a, b), c);
          case B_MIX: return a * (1 - c) + b * c;
          case B_SMOOTHSTEP: {
            double t = std::fmin(std::fmax((c - a) / (b - a), 0.0), 1.0);
            return t * t * (3 - 2 * t);
          }
        }
        break;
      }
    }
    return 0;  // (wgsl.cpp folds nothing else)
  }
  // ---- resources: n a group's FIELD ----
  bool storageList(int t) { return isArray(t) && u.arrays[t - ARRAY].n == 0; }
  std::string what(const Node& n) { return u.groups[at(kid(n, 0)).ty - GROUP].name + "." + n.s; }
  V resource(const Node& n) {
    W g = evalU(kid(n, 0));
    V v;
    bool method = false;
    if (!fieldOf(groups[g], intern(n.s), &v, &method) || method)
      ERR("@argument %s: the group has no %s (in gpu fn %s)", what(n).c_str(), n.s.c_str(), fr->fn->name.c_str());
    return v;
  }
  // a resource's bytes, if its value is a buffer of them: (p, n) set
  bool packed(const Node& n, V v, uint8_t*& p, size_t& bytes) {
    if (!is(v, K::Buf)) return false;
    Buf* b = bufLive(v);
    if (b->et == 'd') ERR("@argument %s is the bytes a GPU reads: an f32s, u32s, i32s or u8s, not an f64s", what(n).c_str());
    p = b->p, bytes = b->n * bufElem(b->et);
    return true;
  }
  // a storage list's element: its fut value (a list's element), or where its bytes are (p, null fut value)
  struct Elem { List* l = nullptr; W i = 0; uint8_t* p = nullptr; };
  W count(const Node& n, V v) {  // a storage list's length
    uint8_t* p;
    size_t bytes;
    if (packed(n, v, p, bytes)) return (W)(bytes / strideB(u.arrays[n.ty - ARRAY].elem));
    if (!is(v, K::List)) ERR("@argument %s is a list (a storage list<%s>) or its bytes, got %s", what(n).c_str(), tyName(u, u.arrays[n.ty - ARRAY].elem), typeName(v));
    return (W)as<List>(v)->size();
  }
  Elem storageAt(const Node& n) {  // n indexes a storage list
    const Node& b = at(kid(n, 0));
    V v = resource(b);
    W len = count(b, v);
    W i = evalU(kid(n, 1));
    if (i >= len) fail(n, "index %ld of a storage list of %ld", (long)i, (long)len);
    Elem e;
    e.i = i;
    uint8_t* p;
    size_t bytes;
    if (packed(b, v, p, bytes)) e.p = p + (size_t)i * strideB(n.ty);
    else e.l = as<List>(v);
    return e;
  }
  uint8_t* whole(const Node& n, V v) {  // a resource's bytes, if they are its value (and hold it)
    uint8_t* p;
    size_t bytes;
    if (!packed(n, v, p, bytes)) return nullptr;
    if (bytes < (size_t)sizeB(n.ty)) ERR("@argument %s is %ld bytes: a %s is %d", what(n).c_str(), (long)bytes, tyName(u, n.ty), sizeB(n.ty));
    return p;
  }
  // old, a fut value of type t, set to w where it is (a struct's fields, a vector's or matrix's numbers), so whatever else
  // holds it sees it set, as it would see a storage buffer; what can't be (a number) is a new value, which the caller puts
  V update(V old, int t, const W* w) {
    if (isStruct(t) && is(old, K::Map)) {
      int o = 0;
      for (auto& [name, ft] : u.structs[t - STRUCT].fields) {
        V f;
        bool method = false;
        if (!fieldOf(old, intern(name), &f, &method) || method) f = NIL;
        volatile V nf = update(f, ft, w + o);
        if ((V)nf != f) mapPut(as<Map>(old), name, (V)nf);
        o += words(ft);
      }
      return old;
    }
    if (isVec(t) && is(old, K::Buf) && as<Buf>(old)->et == 'f' && as<Buf>(old)->n == (size_t)size(t)) {
      memcpy(as<Buf>(old)->p, w, 4 * size(t));
      return old;
    }
    if (isMat(t) && is(old, K::List) && as<List>(old)->v().size() == (size_t)size(t)) {
      int k = size(t);
      for (int c = 0; c < k; c++) {
        V col = as<List>(old)->v()[c];
        volatile V nc = update(col, V2 + k - 2, w + c * k);
        as<List>(old)->v()[c] = nc;
      }
      return old;
    }
    return valueOf(u, *this, t, w);
  }
  // x (a part of a storage resource) = w: what holds it read, changed and set, down to the resource
  void store(int x, const W* w) {
    const Node& n = at(x);
    const Node& b = at(kid(n, 0));
    if (n.op == FIELD && isGroup(b.ty)) {
      V g = groups[evalU(kid(n, 0))];
      if (!is(g, K::Map)) ERR("@argument %s is set: the group is a map, got %s", what(n).c_str(), typeName(g));
      V old = resource(n);
      if (uint8_t* p = whole(n, old)) return bytes(n.ty, p, const_cast<W*>(w), false);
      volatile V v = update(old, n.ty, w);
      if ((V)v != old) mapPut(as<Map>(g), n.s, (V)v);
      return;
    }
    if (n.op == INDEX && b.op == FIELD && storageList(b.ty)) {
      Elem e = storageAt(n);
      if (e.p) return bytes(n.ty, e.p, const_cast<W*>(w), false);
      V nv = update(e.l->v()[e.i], n.ty, w);
      e.l->v()[e.i] = nv;
      return;
    }
    std::vector<W> whole(words(b.ty));
    eval(kid(n, 0), whole.data());
    int o;
    if (n.op == FIELD) o = fieldAt(b.ty - STRUCT, n.a);
    else if (n.op == SWIZZLE) o = int((strchr("xyzw", n.s[0]) ? strchr("xyzw", n.s[0]) - "xyzw" : strchr("rgba", n.s[0]) - "rgba"));
    else {
      W i = evalU(kid(n, 1));
      int k = size(b.ty);
      if (i >= (W)k) fail(n, isMat(b.ty) ? "index %ld of a matrix of %ld columns" : "index %ld of a vector of %ld", (long)i, (long)k);
      o = isMat(b.ty) ? (int)i * k : (int)i;
    }
    memcpy(whole.data() + o, w, 4 * words(n.ty));
    store(kid(n, 0), whole.data());
  }
  bool stored(int x) {  // does assigning x set a resource?
    for (;;) {
      const Node& n = at(x);
      if (n.op == FIELD && isGroup(at(kid(n, 0)).ty)) return true;
      if (n.op == LOCAL) return false;
      x = kid(n, 0);
    }
  }

  // a table's element, a vector's component or a matrix's column
  void index(const Node& n, W* out) {
    if (at(kid(n, 0)).ty == TABLE) {
      size_t flat = 0;
      const Table& t = u.tables[tableAt(n, flat)];
      *out = isInt(t.elem) ? (W)(int64_t)t.vals[flat] : B(lit(t.vals[flat]));
      return;
    }
    const Node& b = at(kid(n, 0));
    if (storageList(b.ty)) {  // a storage list's element, from its fut value or its bytes
      Elem e = storageAt(n);
      if (e.p) return bytes(n.ty, e.p, out, true);
      return wordsOf(u, *this, e.l->v()[e.i], n.ty, out, what(b) + "[i]");
    }
    if (isArray(b.ty)) {  // a local list's element, read where it is
      W* e = element(n);
      memcpy(out, e, 4 * words(n.ty));
      return;
    }
    W v[16];
    eval(kid(n, 0), v);
    W i = evalU(kid(n, 1));
    int k = size(b.ty);
    if (i >= (W)k) fail(n, isMat(b.ty) ? "index %ld of a matrix of %ld columns" : "index %ld of a vector of %ld", (long)i, (long)k);
    if (isMat(b.ty)) memcpy(out, v + i * k, 4 * k);
    else *out = v[i];
  }
  W* element(const Node& n) {  // n: a local list (a LOCAL) indexed
    const Node& b = at(kid(n, 0));
    const Array& a = u.arrays[b.ty - ARRAY];
    W i = evalU(kid(n, 1));
    if (i >= a.n) fail(n, "index %ld of a list of %ld", (long)i, (long)a.n);
    return slot(b.a) + i * words(a.elem);
  }
  int tableAt(const Node& n, size_t& flat) {  // n indexes a table, or a table's list: which table, and where in its numbers
    const Node& b = at(kid(n, 0));
    int t;
    size_t depth;
    if (b.op == GVAR) t = b.a, depth = 0, flat = 0;
    else {
      t = tableAt(b, flat);
      depth = 0;
      for (const Node* x = &b; x->op == INDEX; x = &at(kid(*x, 0))) depth++;
    }
    const Table& g = u.tables[t];
    W i = evalU(kid(n, 1));
    if (i >= g.dims[depth]) fail(n, "index %ld of a list of %ld (a gpu var's)", (long)i, (long)g.dims[depth]);
    flat = flat * g.dims[depth] + i;
    return t;
  }
  void method(const Node& n, W* out) {
    W a[4], b[4];
    int vt = at(kid(n, 0)).ty, k = size(vt);
    eval(kid(n, 0), a);
    if (n.nk > 1) eval(kid(n, 1), b);
    auto dot = [&](const W* x, const W* y) {
      float d = F(x[0]) * F(y[0]);
      for (int i = 1; i < k; i++) d = d + F(x[i]) * F(y[i]);
      return d;
    };
    if (n.s == "dot") { *out = B(dot(a, b)); return; }
    if (n.s == "length") { *out = B(std::sqrt(dot(a, a))); return; }
    if (n.s == "distance") {
      W d[4];
      for (int i = 0; i < k; i++) d[i] = B(F(a[i]) - F(b[i]));
      *out = B(std::sqrt(dot(d, d)));
      return;
    }
    if (n.s == "normalize") {
      float l = std::sqrt(dot(a, a));
      for (int i = 0; i < k; i++) out[i] = B(F(a[i]) / l);
      return;
    }
    // cross
    float x0 = F(a[0]), x1 = F(a[1]), x2 = F(a[2]), y0 = F(b[0]), y1 = F(b[1]), y2 = F(b[2]);
    out[0] = B(x1 * y2 - x2 * y1), out[1] = B(x2 * y0 - x0 * y2), out[2] = B(x0 * y1 - x1 * y0);
  }
  static float arith(int op, bool floored, float a, float b) {
    switch (op) {
      case '+': return a + b;
      case '-': return a - b;
      case '*': return a * b;
      case '/': return a / b;
      default: return floored ? a - b * std::floor(a / b) : std::fmod(a, b);
    }
  }
  void binary(const Node& n, W* out) {
    int op = n.a;
    const Node &l = at(kid(n, 0)), &r = at(kid(n, 1));
    if (op == T_AND) { *out = evalU(kid(n, 0)) && evalU(kid(n, 1)); return; }
    if (op == T_OR) { *out = evalU(kid(n, 0)) || evalU(kid(n, 1)); return; }
    W a[16], b[16];
    eval(kid(n, 0), a), eval(kid(n, 1), b);
    if (n.ty == BOOL) {  // a comparison
      bool lt, eq;
      bool ge, gt, le;
      if (l.ty == F32) {
        float x = F(a[0]), y = F(b[0]);
        lt = x < y, eq = x == y, ge = x >= y, gt = x > y, le = x <= y;
      } else if (l.ty == I32) {
        int32_t x = (int32_t)a[0], y = (int32_t)b[0];
        lt = x < y, eq = x == y, ge = x >= y, gt = x > y, le = x <= y;
      } else {
        W x = a[0], y = b[0];
        lt = x < y, eq = x == y, ge = x >= y, gt = x > y, le = x <= y;
      }
      *out = op == T_EQ ? eq : op == T_NE ? !eq : op == '<' ? lt : op == T_LE ? le : op == '>' ? gt : ge;
      return;
    }
    if (n.ty == U32) {
      W x = a[0], y = b[0];
      switch (op) {
        case '+': *out = x + y; return;
        case '*': *out = x * y; return;
        case '%': *out = y ? x % y : 0; return;
        case '/': *out = y ? x / y : x; return;  // (a whole division: WGSL's x / 0 is x)
        case '&': *out = x & y; return;
        case '|': *out = x | y; return;
        case '^': *out = x ^ y; return;
        case T_SHL: *out = x << (y & 31); return;
        case T_SHR: *out = x >> (y & 31); return;
      }
    }
    if (n.ty == I32) {  // two's complement, wrapping; % floored (fut's), and 0 by 0 (WGSL's)
      W x = a[0], y = b[0];
      int32_t sx = (int32_t)x, sy = (int32_t)y;
      switch (op) {
        case '+': *out = x + y; return;
        case '-': *out = x - y; return;
        case '*': *out = x * y; return;
        case '/': *out = sy == 0 || (sy == -1 && sx == INT32_MIN) ? x : (W)(sx / sy); return;  // toward zero, as WGSL's
        case '%': {
          int32_t r = sy == 0 || sy == -1 ? 0 : sx % sy;
          *out = (W)(r != 0 && (r < 0) != (sy < 0) ? r + sy : r);
          return;
        }
        case '&': *out = x & y; return;
        case '|': *out = x | y; return;
        case '^': *out = x ^ y; return;
        case T_SHL: *out = x << (y & 31); return;
        case T_SHR: *out = (W)(sx >> (y & 31)); return;
      }
    }
    if (isMat(l.ty) || isMat(r.ty)) return matrix(l.ty, r.ty, a, b, out);
    int k = words(n.ty);
    bool sa = words(l.ty) == 1, sb = words(r.ty) == 1;
    for (int i = 0; i < k; i++) out[i] = B(arith(op, n.b, F(a[sa ? 0 : i]), F(b[sb ? 0 : i])));
  }
  void matrix(int lt, int rt, const W* a, const W* b, W* out) {  // m * v, v * m, m * m, m * k (columns)
    if (isMat(lt) && isMat(rt)) {
      int k = size(lt);
      for (int c = 0; c < k; c++) mulMV(k, a, b + c * k, out + c * k);
      return;
    }
    if (isMat(lt) && isVec(rt)) return mulMV(size(lt), a, b, out);
    if (isVec(lt) && isMat(rt)) {
      int k = size(rt);
      for (int c = 0; c < k; c++) {
        float s = F(a[0]) * F(b[c * k]);
        for (int i = 1; i < k; i++) s = s + F(a[i]) * F(b[c * k + i]);
        out[c] = B(s);
      }
      return;
    }
    const W* m = isMat(lt) ? a : b;
    float s = F(isMat(lt) ? b[0] : a[0]);
    int k = size(isMat(lt) ? lt : rt);
    for (int i = 0; i < k * k; i++) out[i] = B(F(m[i]) * s);
  }
  static void mulMV(int k, const W* m, const W* v, W* out) {
    for (int row = 0; row < k; row++) {
      float s = F(m[row]) * F(v[0]);
      for (int c = 1; c < k; c++) s = s + F(m[c * k + row]) * F(v[c]);
      out[row] = B(s);
    }
  }
  static float math1(int b, float x) {
    switch (b) {
      case B_SQRT: return std::sqrt(x);
      case B_FLOOR: return std::floor(x);
      case B_TRUNC: return std::trunc(x);
      case B_CEIL: return std::ceil(x);
      case B_ABS: return std::fabs(x);
      case B_SIGN: return x > 0 ? 1.0f : x < 0 ? -1.0f : 0.0f;
      case B_FRACT: return x - std::floor(x);
      case B_ACOS: return (float)fmath::acos(x);
      case B_ASIN: return (float)fmath::asin(x);
      case B_ATAN: return (float)fmath::atan(x);
      case B_COS: return (float)fmath::cos(x);
      case B_SIN: return (float)fmath::sin(x);
      case B_TAN: return (float)fmath::tan(x);
      case B_EXP: return (float)fmath::exp(x);
      case B_LOG: return (float)fmath::log(x);
      case B_LOG2: return (float)fmath::log2(x);
    }
    return x;
  }
  static float math2(int b, float x, float y) {
    switch (b) {
      case B_ATAN2: return (float)fmath::atan2(x, y);
      case B_POW: return (float)pow(x, y);
      case B_MIN: return std::fmin(x, y);
      case B_MAX: return std::fmax(x, y);
    }
    return x;
  }
  void builtin(const Node& n, W* out) {
    int k = words(n.ty);
    if (n.a == B_VEC || n.a == B_MAT) {  // components (or columns) one after another; vecN(x): x in each
      int o = 0;
      for (int i = 0; i < n.nk; i++) eval(kid(n, i), out + o), o += words(at(kid(n, i)).ty);
      for (; o < k; o++) out[o] = out[0];
      return;
    }
    if (n.a == B_LENGTH) {
      const Node& l = at(kid(n, 0));
      *out = count(l, resource(l));
      return;
    }
    if (isDerivative(n.a)) {
      W a[4];
      eval(kid(n, 0), a);
      derivative(n, a, k, out, k);
      return;
    }
    if (isTextureOp(n.a)) return texture(n, out);
    if (n.a == B_UNPACK) {
      W x = evalU(kid(n, 0));
      for (int i = 0; i < 4; i++) out[i] = B((float)((x >> (8 * i)) & 255) / 255.0f);
      return;
    }
    W a[4], b[4], c[4];
    eval(kid(n, 0), a);
    if (n.nk > 1) eval(kid(n, 1), b);
    if (n.nk > 2) eval(kid(n, 2), c);
    if (n.ty == I32) {  // abs min max clamp sign of i32s
      int32_t x = (int32_t)a[0], y = (int32_t)b[0], z = (int32_t)c[0];
      switch (n.a) {
        case B_ABS: *out = x < 0 ? 0u - a[0] : a[0]; return;
        case B_MIN: *out = (W)std::min(x, y); return;
        case B_MAX: *out = (W)std::max(x, y); return;
        case B_CLAMP: *out = (W)std::min(std::max(x, y), z); return;
        case B_SIGN: *out = (W)(x > 0 ? 1 : x < 0 ? -1 : 0); return;
      }
    }
    auto arg = [&](const W* w, int i, int which) { return F(words(at(kid(n, which)).ty) == 1 ? w[0] : w[i]); };
    for (int i = 0; i < k; i++) {
      float x = arg(a, i, 0);
      switch (n.a) {
        case B_MIX: { float y = arg(b, i, 1), t = arg(c, i, 2); out[i] = B(x * (1.0f - t) + y * t); break; }
        case B_SMOOTHSTEP: {
          float lo = x, hi = arg(b, i, 1), v = arg(c, i, 2);
          float t = std::fmin(std::fmax((v - lo) / (hi - lo), 0.0f), 1.0f);
          out[i] = B(t * t * (3.0f - 2.0f * t));
          break;
        }
        case B_CLAMP: out[i] = B(std::fmin(std::fmax(x, arg(b, i, 1)), arg(c, i, 2))); break;
        case B_ATAN2: case B_POW: case B_MIN: case B_MAX: out[i] = B(math2(n.a, x, arg(b, i, 1))); break;
        default: out[i] = B(math1(n.a, x));
      }
    }
  }

  // ---- textures ----
  V field(V m, const char* name) {
    V f;
    bool method = false;
    return fieldOf(m, intern(name), &f, &method) && !method ? f : NIL;
  }
  Image image(const Node& t) {  // t: a group's texture
    V v = resource(t);
    std::string w = what(t);
    if (!is(v, K::Map)) ERR("@argument %s is a texture: on the CPU an image (gpu.image({width, height, format, data})), got %s", w.c_str(), typeName(v));
    Image im;
    V wv = field(v, "width"), hv = field(v, "height"), fv = field(v, "format"), lv = field(v, "levels");
    if (!isNum(wv) || !isNum(hv) || num(wv) < 1 || num(hv) < 1) ERR("@argument %s: an image has a width and a height (whole numbers from 1)", w.c_str());
    im.w = (int)num(wv), im.h = (int)num(hv);
    std::string f = is(fv, K::Str) ? toStr(fv) : "";
    im.fmt = -1;
    for (int i = 0; i < (int)(sizeof FORMATS / sizeof *FORMATS); i++) if (f == FORMATS[i].name) im.fmt = i, im.texel = FORMATS[i].bytes;
    if (im.fmt < 0) ERR("@argument %s: an image's format is rgba8unorm, rgba8unorm-srgb, bgra8unorm, r8unorm, rg8unorm, rgba16float, r32float, rgba32float, depth32float, ..., got %s", w.c_str(), toStr(fv, true).c_str());
    if (!is(lv, K::List) || !as<List>(lv)->size()) ERR("@argument %s: an image has levels, a list of each mip level's bytes", w.c_str());
    for (size_t l = 0; l < as<List>(lv)->size(); l++) {
      V b = as<List>(lv)->v()[l];
      size_t want = (size_t)im.width((int)l) * im.height((int)l) * im.texel;
      if (!is(b, K::Buf) || bufLive(b)->n * bufElem(bufLive(b)->et) < want)
        ERR("@argument %s: level %ld of a %dx%d %s image is %ld bytes", w.c_str(), (long)l, im.w, im.h, FORMATS[im.fmt].name, (long)want);
      im.levels.push_back(bufLive(b)->p);
    }
    return im;
  }
  Sampler sampler(const Node& s) {
    V v = resource(s);
    std::string w = what(s);
    if (!is(v, K::Map)) ERR("@argument %s is a sampler: on the CPU a map of its fields ({filter: \"linear\", address: \"repeat\", ...}), got %s", w.c_str(), typeName(v));
    Sampler sm;
    auto str = [&](const char* k, const char* d) {
      V x = field(v, k);
      if (x == NIL) return std::string(d);
      if (!is(x, K::Str)) ERR("@argument %s.%s is a string, got %s", w.c_str(), k, typeName(x));
      return toStr(x);
    };
    auto filter = [&](const char* k, const char* d) {
      std::string x = str(k, d);
      if (x != "nearest" && x != "linear") ERR("@argument %s.%s is \"nearest\" or \"linear\", not \"%s\"", w.c_str(), k, x.c_str());
      return x == "linear";
    };
    auto address = [&](const char* k, const char* d) {
      std::string x = str(k, d);
      if (x == "clamp" || x == "clamp-to-edge") return 0;
      if (x == "repeat") return 1;
      if (x == "mirror" || x == "mirror-repeat") return 2;
      ERR("@argument %s.%s is \"clamp\", \"repeat\" or \"mirror\", not \"%s\"", w.c_str(), k, x.c_str());
    };
    std::string all = filter("filter", "nearest") ? "linear" : "nearest";
    sm.magLinear = filter("mag", all.c_str()), sm.minLinear = filter("min", all.c_str()), sm.mipLinear = filter("mipmap", "nearest");
    std::string a = str("address", "clamp");
    sm.address[0] = address("addressU", a.c_str()), sm.address[1] = address("addressV", a.c_str());
    V lo = field(v, "lodMin"), hi = field(v, "lodMax");
    if (lo != NIL) sm.lodMin = (float)num(lo);
    if (hi != NIL) sm.lodMax = (float)num(hi);
    return sm;
  }
  static void texel(const Image& im, int l, int x, int y, float* o) {  // decoded, missing channels 0 (alpha 1)
    const uint8_t* p = im.levels[l] + ((size_t)y * im.width(l) + x) * im.texel;
    o[0] = o[1] = o[2] = 0, o[3] = 1;
    switch (im.fmt) {
      case RGBA8: case BGRA8: for (int i = 0; i < 4; i++) o[i] = (float)p[i] / 255.0f; break;
      case RGBA8_SRGB: case BGRA8_SRGB: for (int i = 0; i < 3; i++) o[i] = srgb(p[i]); o[3] = (float)p[3] / 255.0f; break;
      case R8: o[0] = (float)p[0] / 255.0f; break;
      case RG8: o[0] = (float)p[0] / 255.0f, o[1] = (float)p[1] / 255.0f; break;
      case RGBA16F: case R16F: case RG16F: {
        int n = im.fmt == RGBA16F ? 4 : im.fmt == RG16F ? 2 : 1;
        for (int i = 0; i < n; i++) { uint16_t hx; memcpy(&hx, p + 2 * i, 2); o[i] = half(hx); }
        break;
      }
      default: {
        int n = im.fmt == RGBA32F ? 4 : im.fmt == RG32F ? 2 : 1;
        memcpy(o, p, 4 * n);
      }
    }
    if (im.fmt == BGRA8 || im.fmt == BGRA8_SRGB) std::swap(o[0], o[2]);
  }
  static int wrap(int mode, int i, int n) {
    if (mode == 1) return ((i % n) + n) % n;
    if (mode == 2) {
      int t = ((i % (2 * n)) + 2 * n) % (2 * n);
      return t >= n ? 2 * n - 1 - t : t;
    }
    return std::min(std::max(i, 0), n - 1);
  }
  static void filtered(const Image& im, const Sampler& s, int l, bool linear, float u, float v, float* o) {
    int w = im.width(l), h = im.height(l);
    if (!linear) return texel(im, l, wrap(s.address[0], (int)std::floor(u * (float)w), w), wrap(s.address[1], (int)std::floor(v * (float)h), h), o);
    float x = u * (float)w - 0.5f, y = v * (float)h - 0.5f;
    float fx = std::floor(x), fy = std::floor(y), a = x - fx, b = y - fy;
    int x0 = wrap(s.address[0], (int)fx, w), x1 = wrap(s.address[0], (int)fx + 1, w);
    int y0 = wrap(s.address[1], (int)fy, h), y1 = wrap(s.address[1], (int)fy + 1, h);
    float t00[4], t10[4], t01[4], t11[4];
    texel(im, l, x0, y0, t00), texel(im, l, x1, y0, t10), texel(im, l, x0, y1, t01), texel(im, l, x1, y1, t11);
    for (int i = 0; i < 4; i++) o[i] = (1 - a) * (1 - b) * t00[i] + a * (1 - b) * t10[i] + (1 - a) * b * t01[i] + a * b * t11[i];
  }
  // at level of detail lambda (log2 of texels per pixel): the mag filter at or below 0, else the min filter, on the
  // nearest level (half rounding down) or between the two around it
  static void sampled(const Image& im, const Sampler& s, float u, float v, float lambda, float* o) {
    lambda = std::fmin(std::fmax(lambda, s.lodMin), s.lodMax);
    bool linear = lambda <= 0 ? s.magLinear : s.minLinear;
    float q = (float)(im.levels.size() - 1), d = std::fmin(std::fmax(lambda, 0.0f), q);
    if (!s.mipLinear) return filtered(im, s, d <= 0.5f ? 0 : (int)std::ceil(d + 0.5f) - 1, linear, u, v, o);
    int lo = (int)std::floor(d), hi = std::min(lo + 1, (int)q);
    float t = d - (float)lo, a[4], b[4];
    filtered(im, s, lo, linear, u, v, a), filtered(im, s, hi, linear, u, v, b);
    for (int i = 0; i < 4; i++) o[i] = a[i] * (1 - t) + b[i] * t;
  }
  static float lod(const Image& im, float dux, float dvx, float duy, float dvy) {  // from uv's change across and down
    float w = (float)im.w, h = (float)im.h;
    float x = std::sqrt(dux * w * dux * w + dvx * h * dvx * h), y = std::sqrt(duy * w * duy * w + dvy * h * dvy * h);
    return std::log2(std::fmax(x, y));
  }
  void texture(const Node& n, W* out) {
    const Node& t = at(kid(n, 0));
    Image im = image(t);
    auto u32At = [&](int i) { return evalU(kid(n, i)); };
    if (n.a == B_TLEVELS) { *out = (W)im.levels.size(); return; }
    if (n.a == B_TSIZE) {
      W l = u32At(1);
      if (l >= im.levels.size()) fail(n, "level %ld of a texture of %ld", (long)l, (long)im.levels.size());
      *out = (W)(n.b ? im.height((int)l) : im.width((int)l));
      return;
    }
    float o[4];
    if (n.a == B_TLOAD) {
      W x = u32At(1), y = u32At(2), l = u32At(3);
      if (l >= im.levels.size()) fail(n, "level %ld of a texture of %ld", (long)l, (long)im.levels.size());
      if (x >= (W)im.width((int)l) || y >= (W)im.height((int)l)) fail(n, "texel (%ld, %ld) of a texture whose level is smaller", (long)x, (long)y);
      texel(im, (int)l, (int)x, (int)y, o);
    } else {
      Sampler s = sampler(at(kid(n, 1)));
      W uv[2];
      eval(kid(n, 2), uv);
      float lambda = 0;
      if (n.a == B_TSAMPLE_LEVEL) lambda = evalF(kid(n, 3));
      else if (n.a == B_TSAMPLE_GRAD) {
        W dx[2], dy[2];
        eval(kid(n, 3), dx), eval(kid(n, 4), dy);
        lambda = lod(im, F(dx[0]), F(dx[1]), F(dy[0]), F(dy[1]));
      } else {  // its quad's derivatives of uv (a pixel alone has none: level 0)
        W d[4] = {0, 0, 0, 0};
        if (!derivative(n, uv, 2, d, 4)) { memset(out, 0, 16); return; }
        lambda = lod(im, F(d[0]), F(d[1]), F(d[2]), F(d[3])) + (n.a == B_TSAMPLE_BIAS ? evalF(kid(n, 3)) : 0.0f);
      }
      sampled(im, s, F(uv[0]), F(uv[1]), lambda, o);
    }
    for (int i = 0; i < 4; i++) out[i] = B(o[i]);
  }
  // In a quad's lane, a derivative's arguments (k words) noted in the trace, and its result (m words) if known: false if
  // not yet (the run stops here). A pixel alone: zeros.
  bool derivative(const Node& n, const W* args, int k, W* out, int m) {
    if (lane < 0) { memset(out, 0, 4 * m); return true; }
    size_t i = trace->nodes.size();
    trace->nodes.push_back(int(&n - u.nodes.data())), trace->args.emplace_back(args, args + k);
    if (i < known->size()) { memcpy(out, (*known)[i][lane].data(), 4 * m); return true; }
    memset(out, 0, 4 * m), discarded = true;  // not known yet: what follows can't be, so this run stops here
    return false;
  }

  // ---- statements ----
  Flow block(int x) {
    const Node& b = at(x);
    for (int i = 0; i < b.nk; i++)
      if (Flow f = exec(kid(b, i)); f != NEXT || discarded) return discarded ? RET : f;
    return NEXT;
  }
  W* slot(int s) { return fr->w.data() + (*fr->at)[s]; }
  Flow exec(int x) {
    const Node& n = at(x);
    switch (n.op) {
      case VAR: eval(kid(n, 0), slot(n.a)); return NEXT;
      case CALL: {  // its result unused
        std::vector<W> w(std::max(1, words(n.ty)));
        eval(x, w.data());
        return NEXT;
      }
      case ASSIGN: {
        const Node& t = at(kid(n, 0));
        if (stored(kid(n, 0))) {
          std::vector<W> w(words(t.ty));
          eval(kid(n, 1), w.data());
          if (!helper && !quiet) store(kid(n, 0), w.data());
          return NEXT;
        }
        if (t.op == LOCAL) {  // the whole value first, then the slot: the value may read what it replaces (v = vec2f(v.y, v.x))
          int k = words(t.ty);
          W tmp[64];
          std::vector<W> big(k > 64 ? k : 0);
          W* w = k > 64 ? big.data() : tmp;
          eval(kid(n, 1), w);
          memcpy(slot(t.a), w, 4 * k);
          return NEXT;
        }
        const Node& v = at(kid(t, 0));  // the local vector, or list
        if (isArray(v.ty)) {
          int k = words(t.ty);
          std::vector<W> w(k);
          eval(kid(n, 1), w.data());
          memcpy(element(t), w.data(), 4 * k);
          return NEXT;
        }
        W c;
        if (t.op == SWIZZLE) {
          const char* p = strchr("xyzw", t.s[0]);
          c = W(p - "xyzw");
        } else {
          c = evalU(kid(t, 1));
          if (c >= (W)size(v.ty)) fail(t, "index %ld of a vector of %ld", (long)c, (long)size(v.ty));
        }
        W val = evalU(kid(n, 1));
        slot(v.a)[c] = val;
        return NEXT;
      }
      case IF: {
        int conds = (n.nk - n.b) / 2;
        for (int i = 0; i < conds; i++)
          if (evalU(kid(n, 2 * i))) return block(kid(n, 2 * i + 1));
        return n.b ? block(kid(n, n.nk - 1)) : NEXT;
      }
      case WHILE:
        while (evalU(kid(n, 0)) && !discarded) {
          Flow f = block(kid(n, 1));
          if (f == BRK) break;
          if (f == RET) return f;
        }
        return NEXT;
      case FOR: {
        float end = evalF(kid(n, 1));
        for (*slot(n.a) = B(evalF(kid(n, 0))); F(*slot(n.a)) < end; *slot(n.a) = B(F(*slot(n.a)) + 1.0f)) {
          Flow f = block(kid(n, 2));
          if (f == BRK) break;
          if (f == RET) return f;
        }
        return NEXT;
      }
      case RETURN:
        if (n.nk) eval(kid(n, 0), fr->ret);
        return RET;
      case BREAK: return BRK;
      case DISCARD:  // a lane of a quad runs on, as a helper
        if (lane >= 0) { helper = true; return NEXT; }
        discarded = true;
        return RET;
      case CONTINUE: return CONT;
      case SWITCH: {
        W v = evalU(kid(n, 0));
        int otherwise = -1;
        for (int i = 1; i < n.nk; i++) {
          const Node& arm = at(kid(n, i));
          if (arm.b < 0) { otherwise = kid(arm, 0); continue; }
          for (int j = 0; j < arm.b; j++)
            if ((W)(int64_t)u.vals[arm.a + j] == v) return block(kid(arm, 0));
        }
        return otherwise >= 0 ? block(otherwise) : NEXT;
      }
    }
    return NEXT;
  }
  void call(int f, const W* args, W* out) {
    if (offsets.empty()) offsets.resize(u.fns.size());
    std::vector<int>& at = offsets[f];
    const Fn& fn = u.fns[f];
    if (at.empty()) {
      int o = 0;
      for (auto& s : fn.slots) at.push_back(o), o += words(s.ty);
      at.push_back(o);
    }
    Frame me{&fn, std::vector<W>(at.back()), &at, out};
    int argWords = 0;
    for (int t : fn.types) argWords += words(t);
    memcpy(me.w.data(), args, 4 * argWords);
    Frame* outer = fr;
    fr = &me;
    block(fn.body);
    fr = outer;
  }
};

// ---- between fut's values and words ----
void wordsOf(const Unit& u, Run& r, V v, int t, W* out, const std::string& what) {
  auto bad = [&](const char* want) { ERR("@argument %s is %s, got %s", what.c_str(), want, typeName(v)); };
  if (t == F32 || isInt(t)) {
    if (!isNum(v)) bad(t == F32 ? "a number" : t == U32 ? "a u32" : "an i32");
    double d = num(v);
    if (t == U32 && !(d >= 0 && d <= 4294967295.0 && d == std::floor(d))) bad("a u32 (a whole number from 0 to 4294967295)");
    if (t == I32 && !(d >= -2147483648.0 && d <= 2147483647.0 && d == std::floor(d))) bad("an i32 (a whole number from -2147483648 to 2147483647)");
    *out = t == F32 ? B((float)d) : (W)(int64_t)d;
    return;
  }
  if (t == BOOL) {
    if (v != TRUE_ && v != FALSE_) bad("a bool");
    *out = v == TRUE_;
    return;
  }
  if (isVec(t)) {
    int k = size(t);
    if (!is(v, K::Buf) || as<Buf>(v)->et != 'f' || as<Buf>(v)->n != (size_t)k) bad(tyName(u, t));
    memcpy(out, as<Buf>(v)->p, 4 * k);
    return;
  }
  if (isMat(t)) {
    int k = size(t);
    if (!is(v, K::List) || as<List>(v)->v().size() != (size_t)k) bad(tyName(u, t));
    for (int c = 0; c < k; c++) {
      V col = as<List>(v)->v()[c];
      if (!is(col, K::Buf) || as<Buf>(col)->et != 'f' || as<Buf>(col)->n != (size_t)k) bad(tyName(u, t));
      memcpy(out + c * k, as<Buf>(col)->p, 4 * k);
    }
    return;
  }
  const Struct& st = u.structs[t - STRUCT];
  int o = 0;
  for (auto& [name, ft] : st.fields) {
    V f;
    bool method = false;
    if (!fieldOf(v, intern(name), &f, &method) || method) ERR("@argument %s is a %s, which has a field %s: got %s", what.c_str(), st.name.c_str(), name.c_str(), toStr(v, true).c_str());
    wordsOf(u, r, f, ft, out + o, what + "." + name);
    o += r.words(ft);
  }
}
V valueOf(const Unit& u, Run& r, int t, const W* w) {
  if (t == F32) return box((double)F(*w));
  if (t == U32) return box((double)*w);
  if (t == I32) return box((double)(int32_t)*w);
  if (t == BOOL) return boxb(*w);
  if (isVec(t)) {
    Buf* b = newBuf('f', size(t));
    memcpy(b->p, w, 4 * size(t));
    return box(b);
  }
  if (isMat(t)) {
    int k = size(t);
    List* l = make<List>();
    volatile V keep = box(l);
    (void)keep;
    for (int c = 0; c < k; c++) {
      volatile V col = valueOf(u, r, V2 + k - 2, w + c * k);
      l->v().push_back((V)col);
    }
    return box(l);
  }
  const Struct& st = u.structs[t - STRUCT];
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  int o = 0;
  for (auto& [name, ft] : st.fields) {
    volatile V f = valueOf(u, r, ft, w + o);
    mapPut(m, name, (V)f);
    o += r.words(ft);
  }
  return box(m);
}

// gpu@call(sym, args): the gpu fn sym's unit run on args
// a call's arguments as words (its groups, r's)
std::vector<W> argsOf(Run& r, const std::vector<V>& a) {
  const Unit& u = r.u;
  const Fn& fn = u.fns.back();
  std::vector<W> in;
  for (size_t i = 0; i < fn.types.size(); i++) {
    size_t at = in.size();
    in.resize(at + r.words(fn.types[i]));
    if (isGroup(fn.types[i])) {  // a group: a map of its resources, read and set where they are
      if (!is(a[i], K::Map)) ERR("@argument argument %s of %s is a %s, a map of its resources, got %s", fn.params[i].c_str(), fn.name.c_str(), tyName(u, fn.types[i]), typeName(a[i]));
      in[at] = (W)r.groups.size();
      r.groups.push_back(a[i]);
      continue;
    }
    wordsOf(u, r, a[i], fn.types[i], in.data() + at, "argument " + fn.params[i] + " of " + fn.name);
  }
  return in;
}
V n_gpuCall(V sym, V args) {
  std::shared_ptr<const Unit> p = gpuUnitOf((int)num(sym));
  if (!p) ERR("@gpu %s has no translation: the program's gpu fns failed to compile", symName((int)num(sym)).c_str());
  const Unit& u = *p;
  Run r{u};
  const Fn& fn = u.fns.back();
  std::vector<W> in = argsOf(r, as<List>(args)->v());
  std::vector<W> out(std::max(1, r.words(fn.result)));
  r.call((int)u.fns.size() - 1, in.data(), out.data());
  return fn.result == VOID || r.discarded ? NIL : valueOf(u, r, fn.result, out.data());  // (a discarded fragment: nil)
}

// gpuQuad(f, [args, args, args, args]): the gpu fn f run on a quad of 4 pixels, (x, y) (x+1, y) (x, y+1) (x+1, y+1),
// each given its arguments, as a GPU runs a fragment: its derivatives (math.dpdx, ...) are the differences between them.
// Its results, each nil where that pixel discarded. Each lane runs alone, again and again, each run up to the first
// derivative not yet known, which the 4 lanes' arguments to it then give, until a run knows all of them; WGSL calls derivatives only in
// uniform control flow, so every lane calls the same ones in the same order. The last run (all known) sets storage.
V n_gpuQuad(V f, V lanes) {
  if (!is(f, K::Fn)) ERR("@argument gpuQuad(f, lanes): f is a gpu fn, got %s", typeName(f));
  std::shared_ptr<const Unit> p = gpuUnitOf(as<::Fn>(f)->name);
  if (!p) ERR("@argument gpuQuad(): %s is not a gpu fn", symName(as<::Fn>(f)->name).c_str());
  const Unit& u = *p;
  const Fn& fn = u.fns.back();
  if (!is(lanes, K::List) || as<List>(lanes)->size() != 4)
    ERR("@argument gpuQuad(f, lanes): lanes is a list of 4 pixels' arguments, each a list, got %s", typeName(lanes));
  for (V a : as<List>(lanes)->v())
    if (!is(a, K::List) || as<List>(a)->size() != fn.types.size())
      ERR("@argument gpuQuad(): each lane is a list of %s's %ld arguments, got %s", fn.name.c_str(), (long)fn.types.size(), toStr(a, true).c_str());
  std::vector<std::array<std::vector<W>, 4>> known;
  auto where = [&](int x) { return fn.file + ":" + std::to_string(u.nodes[x].line); };
  for (bool last = false;; ) {
    Run::Trace traces[4];
    std::array<V, 4> results{NIL, NIL, NIL, NIL};
    for (int l = 0; l < 4; l++) {
      Run r{u};
      r.lane = l, r.trace = &traces[l], r.known = &known, r.quiet = !last;
      std::vector<W> in = argsOf(r, as<List>(as<List>(lanes)->v()[l])->v());
      std::vector<W> out(std::max(1, r.words(fn.result)));
      r.call((int)u.fns.size() - 1, in.data(), out.data());
      if (last && fn.result != VOID && !r.helper) results[l] = valueOf(u, r, fn.result, out.data());
    }
    size_t i = known.size(), most = 0;
    for (auto& t : traces) most = std::max(most, t.nodes.size());
    for (int l = 1; l < 4; l++)  // the lanes agree on the derivatives they've called so far (those known exactly)
      for (size_t j = 0; j <= i && j < most; j++) {
        int a = j < traces[0].nodes.size() ? traces[0].nodes[j] : -1, b = j < traces[l].nodes.size() ? traces[l].nodes[j] : -1;
        if (a != b) {
          int x = a >= 0 ? a : b;
          ERR("@gpu %s: the derivative at %s runs in some of a quad's pixels and not others (WGSL calls derivatives only in uniform control flow)", fn.name.c_str(), where(x).c_str());
        }
      }
    if (last) {
      List* l = make<List>();
      volatile V keep = box(l);
      (void)keep;
      for (V v : results) l->v().push_back(v);
      return box(l);
    }
    if (most <= i) { last = true; continue; }  // every derivative this run called was known: once more, for real
    const Node& n = u.nodes[traces[0].nodes[i]];
    int k = (int)traces[0].args[i].size(), op = n.a, how = n.b;
    auto d = [&](int l, int c, bool y) {  // dpdx or dpdy of component c at lane l
      int a = y ? (how == 2 ? 0 : l & 1) : (how == 2 ? 0 : l & 2), b = y ? a + 2 : a + 1;
      return F(traces[b].args[i][c]) - F(traces[a].args[i][c]);
    };
    std::array<std::vector<W>, 4> got;
    for (int l = 0; l < 4; l++) {
      if (implicitLod(op)) {  // a texture's sample: uv's change across, then down (fine)
        how = 1;
        for (int c = 0; c < k; c++) got[l].push_back(B(d(l, c, false)));
        for (int c = 0; c < k; c++) got[l].push_back(B(d(l, c, true)));
        continue;
      }
      for (int c = 0; c < k; c++)
        got[l].push_back(B(op == B_DPDX ? d(l, c, false) : op == B_DPDY ? d(l, c, true) : std::fabs(d(l, c, false)) + std::fabs(d(l, c, true))));
    }
    known.push_back(got);
  }
}

// gpuPack(f, "G.r", value): the bytes a GPU reads for resource r of group type G (a type of f's file, or one it
// imports), which f takes or a gpu fn it calls does: value laid out as WGSL lays out r's type (a storage list: a list of
// its elements). gpuUnpack(f, "G.r", bytes): the value back.
struct Res { std::shared_ptr<const Unit> unit; int ty; bool list; };
Res resOf(V f, V name, const char* who) {
  if (!is(f, K::Fn)) ERR("@argument %s(f, \"G.r\", ...): f is a gpu fn, got %s", who, typeName(f));
  if (!is(name, K::Str)) ERR("@argument %s(f, \"G.r\", ...): G.r names a group type's resource, got %s", who, typeName(name));
  Res r{gpuUnitOf(as<::Fn>(f)->name), VOID, false};
  if (!r.unit) ERR("@argument %s(): %s is not a gpu fn", who, symName(as<::Fn>(f)->name).c_str());
  std::string s = toStr(name);
  size_t dot = s.find('.');
  std::string g = dot == std::string::npos ? "" : s.substr(0, dot), b = dot == std::string::npos ? s : s.substr(dot + 1);
  std::string have;
  for (const Group& gr : r.unit->groups) {
    for (const Binding& x : gr.bindings) {
      have += (have.empty() ? "" : ", ") + gr.name + "." + x.name;
      if (gr.name == g && x.name == b) {
        r.ty = x.ty, r.list = isArray(x.ty) && r.unit->arrays[x.ty - ARRAY].n == 0;
        return r;
      }
    }
  }
  ERR("@argument %s(): %s takes no %s (it takes %s)", who, symName(as<::Fn>(f)->name).c_str(), s.c_str(), have.empty() ? "no groups" : have.c_str());
}
V n_gpuPack(V f, V name, V value) {
  Res res = resOf(f, name, "gpuPack");
  const Unit& u = *res.unit;
  Run r{u};
  int t = res.list ? u.arrays[res.ty - ARRAY].elem : res.ty;
  std::string what = toStr(name);
  size_t n = 1;
  if (res.list) {
    if (!is(value, K::List)) ERR("@argument gpuPack(): %s is a list of %s, got %s", what.c_str(), tyName(u, t), typeName(value));
    n = as<List>(value)->size();
  }
  size_t each = res.list ? r.strideB(t) : r.sizeB(t);
  Buf* out = newBuf('b', n * each);
  volatile V keep = box(out);
  (void)keep;
  std::vector<W> w(r.words(t));
  for (size_t i = 0; i < n; i++) {
    wordsOf(u, r, res.list ? as<List>(value)->v()[i] : value, t, w.data(), res.list ? what + "[" + std::to_string(i) + "]" : what);
    r.bytes(t, out->p + i * each, w.data(), false);
  }
  return box(out);
}
V n_gpuUnpack(V f, V name, V buf) {
  Res res = resOf(f, name, "gpuUnpack");
  const Unit& u = *res.unit;
  Run r{u};
  int t = res.list ? u.arrays[res.ty - ARRAY].elem : res.ty;
  if (!is(buf, K::Buf) || as<Buf>(buf)->et == 'd') ERR("@argument gpuUnpack(): its bytes are an f32s, u32s, i32s or u8s, got %s", typeName(buf));
  Buf* b = bufLive(buf);
  size_t bytes = b->n * bufElem(b->et), each = res.list ? r.strideB(t) : r.sizeB(t);
  if (!res.list && bytes < each) ERR("@argument gpuUnpack(): %s is %ld bytes, and these are %ld", toStr(name).c_str(), (long)each, (long)bytes);
  std::vector<W> w(r.words(t));
  if (!res.list) return r.bytes(t, b->p, w.data(), true), valueOf(u, r, t, w.data());
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (size_t i = 0; i < bytes / each; i++) {
    r.bytes(t, b->p + i * each, w.data(), true);
    volatile V v = valueOf(u, r, t, w.data());
    l->v().push_back((V)v);
  }
  return box(l);
}
}  // namespace
}  // namespace gpu

void gpuEvalInit() {
  native<gpu::n_gpuCall>("gpu@call"), native<gpu::n_gpuPack>("gpuPack"), native<gpu::n_gpuUnpack>("gpuUnpack");
  native<gpu::n_gpuQuad>("gpuQuad");
}
