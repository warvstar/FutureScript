// A gpu fn on the CPU: its unit (gpu_ir.h) run as the GPU runs its WGSL, in f32, u32 and i32. Each + - * / rounds to f32
// as the GPU's does, u32 and i32 arithmetic wraps, and u32() or i32() of an f32 drops its fraction and stays in range,
// so a gpu fn computes the same bits on both wherever WGSL fixes them. WGSL leaves some results to the GPU: / and
// sqrt within a few ulps, and sin, exp, pow and the rest (computed here as std/math's, rounded to f32) within its own
// bounds; there the two agree that closely rather than exactly.
//
// A gpu fn's compiled body calls gpu@callN(its symbol, its arguments) (compile.cpp), which runs it here. Values are
// 32-bit words: a number, a u32, an i32 or a bool one, a vector one per component, a matrix its columns, a struct its
// fields, a list its elements. A group is one: which of the call's groups (wika maps of its resources) it is; a resource
// is read from its wika value (a storage list an element at a time) and set in place, so the caller sees what the gpu fn
// set, as it would read back a storage buffer. A resource's value is its wika value (a map, a list of them, ...) or the
// bytes the GPU reads (an f32s, u32s, i32s or u8s), laid out as WGSL lays it out (gpuPack makes them).
#pragma clang fp contract(off)
#include "compile.h"
#include "numeric.h"
#include <bit>
#include <cmath>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#if !ONE_THREAD  // (natively, and wika-mt.wasm, whose threads are web workers over shared memory)
#include <csetjmp>
#include <pthread.h>
#include <unistd.h>
#define GPU_THREADS 1
#else
#define GPU_THREADS 0
#endif

namespace fmath {
double sin(double), cos(double), tan(double), asin(double), acos(double), atan(double), atan2(double, double);
double exp(double), log(double), log2(double), pow(double, double);
}  // namespace fmath

std::shared_ptr<const std::vector<std::string>> gpuGroupNames(const V* fs, size_t n, V consts);  // (wgsl.cpp)
namespace gpu {
namespace {
using W = uint32_t;
float F(W w) { float f; memcpy(&f, &w, 4); return f; }
W B(float f) { W w; memcpy(&w, &f, 4); return w; }
// A for's counter of type ty (F32, U32 or I32): whether i is before end, and the next one
bool forBefore(int ty, W i, W end) { return ty == U32 ? i < end : ty == I32 ? (int32_t)i < (int32_t)end : F(i) < F(end); }
W forNext(int ty, W i) { return ty == F32 ? B(F(i) + 1.0f) : i + 1; }
double litD(double n) {  // a literal as its WGSL reads it: written to 9 digits (wgsl.cpp); the last few kept (an
                         // evaluator reads its literals again and again)
  struct Seen { uint64_t bits; double d; bool set; };
  static thread_local Seen seen[64];
  uint64_t bits;
  memcpy(&bits, &n, 8);
  Seen& e = seen[(bits * 0x9e3779b97f4a7c15ull) >> 58];
  if (e.set && e.bits == bits) return e.d;
  char b[40];
  snprintf(b, sizeof b, "%.9g", n);
  e = {bits, strtod(b, nullptr), true};
  return e.d;
}
float lit(double n) { return (float)litD(n); }  // and as an f32
// WGSL's pow(x, y) is exp2(y * log2(x)): with x < 0 (or 0 and y <= 0) there is no result, and GPUs give NaN
double pow(double x, double y) { return x < 0 || (x == 0 && y <= 0) ? NAN : fmath::pow(x, y); }
W toI32(float f) { return (W)(int32_t)numeric::truncate32(f, true); }
W toU32(float f) { return (W)numeric::truncate32(f, false); }

// ---- 64-bit whole numbers: two words, low then high (WGSL's vec2u, as wgsl.cpp's wika_int64 does them) ----
uint64_t U64of(const W* w) { return w[0] | (uint64_t)w[1] << 32; }
void put64(W* w, uint64_t v) { w[0] = (W)v, w[1] = (W)(v >> 32); }
// a conversion where one side is 64-bit: between them the same bits; from a u32 widened, an i32 sign-extended; from an
// f32 toward zero with saturation; to a u32 or i32 the low word; to an f32 the nearest representable value
void conv64(int to, int from, const W* in, W* out) {
  if (isWide(to)) {
    if (isWide(from)) { out[0] = in[0], out[1] = in[1]; return; }
    if (from == U32) { out[0] = in[0], out[1] = 0; return; }
    if (from == I32) { put64(out, (uint64_t)(int64_t)(int32_t)in[0]); return; }
    float f = F(in[0]);
    if (f != f) { put64(out, 0); return; }
    float t = std::trunc(f);
    if (to == U64) put64(out, t <= 0 ? 0 : t >= 0x1p64f ? UINT64_MAX : (uint64_t)t);
    else put64(out, (uint64_t)(t <= -0x1p63f ? INT64_MIN : t >= 0x1p63f ? INT64_MAX : (int64_t)t));
    return;
  }
  if (to == U32 || to == I32) { out[0] = in[0]; return; }
  uint64_t bits = U64of(in);
  out[0] = B(from == I64 ? (float)(int64_t)bits : (float)bits);
}
// a binary operation on 64-bit numbers (t: the operands' type), WGSL's way for x / 0 and x % 0; an i64's / toward
// zero, its % floored; shifts by their count's low 6 bits
void bin64(int op, int t, const W* a, const W* b, W* out) {
  uint64_t x = U64of(a), y = U64of(b);
  int64_t sx = (int64_t)x, sy = (int64_t)y;
  bool s = t == I64;
  auto cmp = [&](bool r) { out[0] = r; };
  switch (op) {
    case T_EQ: return cmp(x == y);
    case T_NE: return cmp(x != y);
    case '<': return cmp(s ? sx < sy : x < y);
    case T_LE: return cmp(s ? sx <= sy : x <= y);
    case '>': return cmp(s ? sx > sy : x > y);
    case T_GE: return cmp(s ? sx >= sy : x >= y);
    case '+': return put64(out, x + y);
    case '-': return put64(out, x - y);
    case '*': return put64(out, x * y);
    case '&': return put64(out, x & y);
    case '|': return put64(out, x | y);
    case '^': return put64(out, x ^ y);
    case T_SHL: return put64(out, x << (b[0] & 63));
    case T_SHR: return put64(out, s ? (uint64_t)(sx >> (b[0] & 63)) : x >> (b[0] & 63));
    case '/':
      if (!s) return put64(out, y ? x / y : x);
      return put64(out, sy == 0 || (sy == -1 && sx == INT64_MIN) ? x : (uint64_t)(sx / sy));
    case '%': {
      if (!s) return put64(out, y ? x % y : 0);
      int64_t r = sy == 0 || sy == -1 ? 0 : sx % sy;
      return put64(out, (uint64_t)(r != 0 && (r < 0) != (sy < 0) ? r + sy : r));
    }
  }
}

// ---- textures on the CPU: an image (gpu.image's map: width, height, format, levels, each level's bytes) and a sampler
// (a map of WebGPU's sampler fields), read and filtered as WebGPU says (textures.md) ----
enum Fmt { RGBA8, RGBA8_SRGB, BGRA8, BGRA8_SRGB, R8, RG8, RGBA16F, R16F, RG16F, R32F, RG32F, RGBA32F, R32U, DEPTH32F };
struct FmtInfo { const char* name; int bytes; };
const FmtInfo FORMATS[] = {{"rgba8unorm", 4}, {"rgba8unorm-srgb", 4}, {"bgra8unorm", 4}, {"bgra8unorm-srgb", 4}, {"r8unorm", 1},
                           {"rg8unorm", 2}, {"rgba16float", 8}, {"r16float", 2}, {"rg16float", 4}, {"r32float", 4}, {"rg32float", 8}, {"rgba32float", 16}, {"r32uint", 4}, {"depth32float", 4}};
struct Image {
  static const int MAX_LEVELS = 16;  // (a 32768-texel side's)
  int w = 0, h = 0, fmt = RGBA8, texel = 4, nlevels = 0;
  const uint8_t* levels[MAX_LEVELS] = {};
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
enum class TextureBounds : uint8_t { None, Level, Texel };
static const char* textureBoundsMessage(TextureBounds kind) {
  return kind == TextureBounds::Level ? "level %ld of a texture of %ld" : "texel (%ld, %ld) of a texture whose level is smaller";
}
struct Sampler {
  bool magLinear = false, minLinear = false, mipLinear = false;
  int address[2] = {0, 0};  // 0 clamp-to-edge, 1 repeat, 2 mirror-repeat
  float lodMin = 0, lodMax = 32;
};

uint16_t halfOf(float f);
W roundHalf(W w) { return B(half(halfOf(F(w)))); }  // an f32 word as the nearest f16's value
Mutex atomicMu;  // (gpuDispatch's threads' atomics on wika values, one at a time)
// a callable's reference, not a copy of it (as std::function may malloc to hold)
template <class S> struct FnRef;
template <class R, class... A> struct FnRef<R(A...)> {
  const void* p;
  R (*f)(const void*, A...);
  template <class F, class = std::enable_if_t<!std::is_same_v<std::decay_t<F>, FnRef>>>
  FnRef(const F& fn) : p(&fn), f([](const void* q, A... a) -> R { return (*(const F*)q)(a...); }) {}
  R operator()(A... a) const { return f(p, a...); }
};
using Why = FnRef<std::string()>;  // what a value is, for an error: made only if there is one
struct Run;
void wordsOf(const Unit& u, V v, int t, W* out, Why what);
V valueOf(const Unit& u, int t, const W* w);

// ---- scratch: a thread's words for values in flight. A stack: each Tmp takes words from its top and gives them back in
// the reverse order (as locals go out of scope), in blocks that never move, so the runners below never malloc once a
// thread has run a while. Each top-level call (gpu@call, gpuQuad, gpuDraw, gpuDispatch and its threads' parts) starts it
// empty: an error that unwinds past Tmps without their destructors (wasm's longjmp) leaves it as it was. ----
struct Scratch {
  struct Block { std::unique_ptr<W[]> p; size_t n; };
  std::vector<Block> blocks;
  size_t b = 0, used = 0;  // the block in use and its words taken
  W* top() { return blocks.empty() ? nullptr : blocks[b].p.get() + used; }
  W* take(size_t n) {
    used = (used + 1) & ~(size_t)1;  // (8 bytes aligned: a pointer's, a double's)
    if (blocks.empty()) blocks.push_back({std::make_unique<W[]>(1 << 16), 1 << 16});
    while (used + n > blocks[b].n) {
      if (b + 1 == blocks.size()) {
        size_t sz = std::max<size_t>(n, 2 * blocks[b].n);
        blocks.push_back({std::make_unique<W[]>(sz), sz});
      }
      b++, used = 0;
    }
    W* p = blocks[b].p.get() + used;
    used += n;
    return p;
  }
};
static TLS Scratch* scratchOf;
static Scratch& scratch() {
  if (!scratchOf) scratchOf = new Scratch;  // (a thread's, as long as it runs)
  return *scratchOf;
}
static void scratchReset() { Scratch& s = scratch(); s.b = 0, s.used = 0; }
struct Tmp {  // n words of scratch, zeroed
  W* p = nullptr;
  size_t n = 0, b0 = 0, u0 = 0;
  bool held = false;
  Tmp() = default;
  explicit Tmp(size_t words) : n(words) {
    Scratch& s = scratch();
    b0 = s.b, u0 = s.used, p = s.take(n), held = true;
    memset(p, 0, 4 * n);
  }
  Tmp(const Tmp&) = delete;
  Tmp(Tmp&& o) noexcept : p(o.p), n(o.n), b0(o.b0), u0(o.u0), held(o.held) { o.held = false; }
  Tmp& operator=(Tmp&& o) noexcept {
    if (held) give();
    p = o.p, n = o.n, b0 = o.b0, u0 = o.u0, held = o.held, o.held = false;
    return *this;
  }
  ~Tmp() { if (held) give(); }
  void give() {
    Scratch& s = scratch();
    if (s.top() != p + n) fputs("wika: internal error: gpu scratch given back out of order\n", stderr), abort();
    s.b = b0, s.used = u0, held = false;
  }
  W* data() { return p; }
  W& operator[](size_t i) { return p[i]; }
  W* begin() { return p; }
  W* end() { return p + n; }
  size_t size() const { return n; }
};

// gpuDraw's and gpuDispatch's profile: true: what each node of a unit cost as it ran (the CPU's model of the GPU),
// reported by wika source line. evals: the times it ran (a gang's lanes at once, or one); slots: the lanes those runs
// had; live: those whose result counted (divergence: the rest idle); trips: a loop's lanes' iterations, a log2 histogram
struct GpuDetail {
  const Unit* u = nullptr;
  std::vector<uint64_t> evals, slots, live, gathers, byLane, atomics, conflicts;
  std::vector<std::array<uint64_t, 18>> trips;
  uint64_t invocations = 0, helpers = 0, helperNodes = 0;
  void reset(const Unit& unit) {
    u = &unit;
    size_t n = unit.nodes.size();
    for (auto* v : {&evals, &slots, &live, &gathers, &byLane, &atomics, &conflicts}) v->assign(n, 0);
    trips.assign(n, {});
    invocations = helpers = helperNodes = 0;
  }
};
static int log2Bucket(uint64_t n) { return n == 0 ? 0 : std::min(17, 1 + (int)std::bit_width(n) - 1); }
// The compiled phase visits lanes individually. Merge its events back into
// the source expression masks, including the single-lane work of uniform arguments.
struct CpuOrderedProfile {
  struct Site {
    uint64_t seen = 0, children = 0;
    int node = -1, parent = -1;
  };
  struct Loop { uint64_t active; std::array<uint32_t, CPU_DISPATCH_LANES> trips{}; };
  GpuDetail* detail;
  uint32_t lanes = 0;
  std::vector<Site> sites;
  std::unordered_map<int, Loop> loops;
  void trace(int node, int lane, int at, int parent) {
    if ((size_t)at >= sites.size()) sites.resize(at + 1);
    Site& site = sites[at];
    site.seen |= 1ull << lane;
    site.node = node, site.parent = parent;
  }
  void flush() {
    const Unit& u = *detail->u;
    for (Site& site : sites) {
      uint64_t mask = site.parent < 0 ? site.seen : site.seen & sites[site.parent].children;
      site.children = mask;
      if (!mask) continue;
      int node = site.node, live = std::popcount(mask);
      detail->evals[node]++;
      detail->slots[node] += lanes;
      detail->live[node] += live;
      if ((size_t)node < u.uniform.size() && u.uniform[node] && u.nodes[node].op > GVAR) site.children = mask & -mask;
    }
    for (Site& site : sites) site.seen = 0;
  }
  void loop(int node, uint64_t active, CpuProfileLoop step) {
    uint64_t mask = lanes == CPU_DISPATCH_LANES ? active : active & ((1ull << lanes) - 1);
    if (step == CpuProfileLoop::Enter) { loops[node] = {mask}; return; }
    Loop& loop = loops.at(node);
    if (step == CpuProfileLoop::Leave) mask = loop.active;
    for (; mask; mask &= mask - 1) {
      int lane = std::countr_zero(mask);
      if (step == CpuProfileLoop::Iterate) loop.trips[lane]++;
      else detail->trips[node][log2Bucket(loop.trips[lane])]++;
    }
    if (step == CpuProfileLoop::Leave) loops.erase(node);
  }
};
static TLS GpuDetail* detailNow[2];  // the units a profiled call is running (null: none)
static GpuDetail* detailOf(const Unit* u) {
  for (GpuDetail* d : detailNow) if (d && d->u == u) return d;
  return nullptr;
}

struct TypeLayout {
  const Unit& u;

  int words(int t) const {
    if (isWide(t) || t == ATOMIC_U64 || t == ATOMIC_I64) return 2;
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
  int alignB(int t) const {
    if (t == F16) return 2;
    if (isWide(t) || t == ATOMIC_U64 || t == ATOMIC_I64) return 8;
    if (isHalfVec(t)) return size(t) == 2 ? 4 : 8;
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
  int strideB(int t) const { return roundUp(alignB(t), sizeB(t)); }  // an array's element's
  int fieldB(int t, int field) const {
    const auto& fields = u.structs[t - STRUCT].fields;
    int offset = 0;
    for (int i = 0; i < field; ++i) offset = roundUp(alignB(fields[i].second), offset) + sizeB(fields[i].second);
    return roundUp(alignB(fields[field].second), offset);
  }
  int sizeB(int t) const {
    if (isHalf(t)) return 2 * words(t);
    if (isWide(t) || t == ATOMIC_U64 || t == ATOMIC_I64) return 8;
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
  void bytes(int t, uint8_t* p, W* w, bool load) const {  // load: p's bytes into w; else w into p
    auto move = [&](uint8_t* b, W* x, int n) { load ? memcpy(x, b, 4 * n) : memcpy(b, x, 4 * n); };
    if (isHalf(t)) {  // 2 bytes each
      for (int i = 0; i < words(t); i++) {
        uint16_t h;
        if (load) memcpy(&h, p + 2 * i, 2), w[i] = B(half(h));
        else h = halfOf(F(w[i])), memcpy(p + 2 * i, &h, 2);
      }
    } else if (isArray(t)) {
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
  int fieldAt(int st, int i) const {
    int n = 0;
    for (int k = 0; k < i; k++) n += words(u.structs[st].fields[k].second);
    return n;
  }
};

struct QuadTrace {  // (kept from run to run: cleared, its words not freed)
  std::vector<int> nodes, at = {0};  // each derivative's node, and where its arguments start in w (and w's end)
  std::vector<W> w;
  void clear() { nodes.clear(), at.resize(1), w.clear(); }
  const W* args(size_t i) const { return w.data() + at[i]; }
  int argN(size_t i) const { return at[i + 1] - at[i]; }
};
struct QuadResults {  // each derivative's results, each lane's (n words, lane after lane)
  std::vector<W> w;
  std::vector<std::pair<size_t, int>> at;
  size_t size() const { return at.size(); }
  const W* of(size_t i, int lane) const { return w.data() + at[i].first + (size_t)lane * at[i].second; }
  void clear() { w.clear(), at.clear(); }
};

struct MeetingLane {
  std::vector<W> reads;  // its reads of groups (and atomics' results), in order, word after word, kept from run to run
  size_t read = 0;       // a run's place in them
  int passed = 0;                     // the meetings a run has passed
  int node = -1;                      // where a run stopped (-1: it ran to its end), and the arguments there
  std::vector<W> args;
};
struct MeetingResults {  // each meeting's results, each invocation's (n words, invocation after invocation)
  std::vector<W> w;
  std::vector<std::pair<size_t, int>> at;
  size_t size() const { return at.size(); }
  const W* of(size_t m, int inv) const { return w.data() + at[m].first + (size_t)inv * at[m].second; }
  void clear() { w.clear(), at.clear(); }
};

static void subgroupValue(int op, int t, int k, int xk, const W* const* args, int m, int me, W* out) {
  switch (op) {
    case S_ELECT: *out = me == 0; return;
    case S_ALL: case S_ANY: {
      bool all = true, any = false;
      for (int i = 0; i < m; i++) all = all && args[i][0], any = any || args[i][0];
      *out = op == S_ALL ? all : any;
      return;
    }
    case S_BROADCAST_FIRST: memcpy(out, args[0], 4 * k); return;
    case S_BROADCAST: case S_SHUFFLE: case S_SHUFFLE_XOR: case S_SHUFFLE_UP: case S_SHUFFLE_DOWN: {
      int64_t d = args[me][xk];
      int64_t from = op == S_SHUFFLE_XOR ? (me ^ d) : op == S_SHUFFLE_UP ? me - d : op == S_SHUFFLE_DOWN ? me + d : d;
      if (from >= 0 && from < m) memcpy(out, args[from], 4 * k);  // (else none's: 0)
      return;
    }
  }
  // a reduction over all of them, or a scan over those before me (exclusive) or up to me (inclusive), in their order
  int b = op, end = m;
  if (b == S_EXCLUSIVE_ADD || b == S_EXCLUSIVE_MUL) end = me;
  if (b == S_INCLUSIVE_ADD || b == S_INCLUSIVE_MUL) end = me + 1;
  if (b == S_EXCLUSIVE_ADD || b == S_INCLUSIVE_ADD) b = S_ADD;
  if (b == S_EXCLUSIVE_MUL || b == S_INCLUSIVE_MUL) b = S_MUL;
  bool f = t == F32 || t == F16 || isVec(t), s = t == I32;
  for (int c = 0; c < k; c++) {
    W acc = b == S_ADD || b == S_OR || b == S_XOR ? (f ? B(0.0f) : 0u) : b == S_MUL ? (f ? B(1.0f) : 1u) : b == S_AND ? ~0u
          : b == S_MIN ? (f ? B(INFINITY) : s ? (W)INT32_MAX : ~0u) : (f ? B(-INFINITY) : s ? (W)INT32_MIN : 0u);
    for (int i = 0; i < end; i++) {
      W v = args[i][c];
      switch (b) {
        case S_ADD: acc = f ? B(F(acc) + F(v)) : acc + v; break;
        case S_MUL: acc = f ? B(F(acc) * F(v)) : acc * v; break;
        case S_MIN: acc = f ? B(std::fmin(F(acc), F(v))) : s ? (W)std::min((int32_t)acc, (int32_t)v) : std::min(acc, v); break;
        case S_MAX: acc = f ? B(std::fmax(F(acc), F(v))) : s ? (W)std::max((int32_t)acc, (int32_t)v) : std::max(acc, v); break;
        case S_AND: acc &= v; break;
        case S_OR: acc |= v; break;
        case S_XOR: acc ^= v; break;
      }
    }
    out[c] = acc;
  }
}

// a subgroup's operation (n), for invocation me of the subgroup's invocations, each one's arguments in args
static void subgroupOp(const TypeLayout& layout, const Node& n, const W* const* args, int m, int me, W* out) {
  int xk = n.nk ? layout.words(layout.u.nodes[layout.u.kid(n, 0)].ty) : 0;  // the first argument's words (then its id, mask or delta)
  subgroupValue(n.b, n.ty, layout.words(n.ty), xk, args, m, me, out);
}

struct Run : TypeLayout {
  explicit Run(const Unit& unit) : TypeLayout{unit} {}
  GpuDetail* dt = detailOf(&u);
  uint64_t* cost = nullptr;
  const std::vector<V>* gs = nullptr;  // the groups the call was given (each a map), which a group's word indexes
  V group(W g) const { return (*gs)[g]; }
  enum Flow { NEXT, RET, BRK, CONT };
  struct Frame { const Fn* fn; W* w; const std::vector<int>* at; W* ret; };  // w: its slots' words (a gang's: a lane's)
  Frame* fr = nullptr;
  int depth = 0;
  bool discarded = false;  // a fragment's discard ran: nothing after it matters (a gpu fn changes nothing outside it)
  // A quad's lane (gpuQuad): one of the 4 pixels a fragment runs beside, (x, y) (x+1, y) (x, y+1) (x+1, y+1). Its
  // derivatives' arguments go in trace (with each one's node), and the first known.size() have their results there; at
  // one not known yet, the run stops. A discard makes the lane a helper, which runs on (its neighbours' derivatives read it)
  // and sets nothing; quiet: a run whose stores don't count either. lane < 0: a pixel alone, whose derivatives are 0.
  int lane = -1;
  QuadTrace* trace = nullptr;
  const QuadResults* known = nullptr;
  bool helper = false, quiet = false;
  // A workgroup's invocation (gpuDispatch) whose fns meet (isSync: a barrier, a subgroup's operation): like a quad's lane,
  // it runs from its start again and again, each run up to the first meeting not yet met (where it stops, its arguments
  // noted), until a run meets none. Up to the last meeting met, a run replays what ran before: its reads of groups are
  // what they read then (reads), and it sets nothing; past it, it runs for real. met: each meeting's results, each
  // invocation's (inv: this one's).
  MeetingLane* meet = nullptr;
  const MeetingResults* met = nullptr;
  int inv = 0;
  int storing = 0;  // in store(), whose reads (of what it sets) aren't the fn's
  // on one of gpuDispatch's threads: its atomics take a lock (atomicMu), and its resources are those found before it
  // started (cache: each group's, by node), as a lookup in a map may make a value, which only the wika thread may
  bool threaded = false;
  const std::vector<V>* cache = nullptr;
  bool replaying() const { return meet && meet->passed < (int)met->size(); }
  bool mute() const { return helper || quiet || discarded || replaying(); }  // its stores don't count (or it stopped)
  // a read of a group's (k words into out, by get): a replay's, what it read before; else noted, for the replays to come
  template <class Get> void readGroup(W* out, int k, Get&& get) {
    if (replaying()) {
      if (meet->read + k > meet->reads.size()) ERR("@gpu %s: a replay of a workgroup's invocation read what it didn't before", fr->fn->name.c_str());
      memcpy(out, meet->reads.data() + meet->read, 4 * k), meet->read += k;
      return;
    }
    get();
    if (meet && !storing && !discarded) meet->reads.insert(meet->reads.end(), out, out + k);
  }

  const Node& at(int x) { return u.nodes[x]; }
  int kid(const Node& n, int i) { return u.kid(n, i); }
  [[noreturn]] static void indexFail(const Fn& fn, const Node& n, const char* fmt, long a, long b) {
    char m[256];
    snprintf(m, sizeof m, fmt, a, b);
    ERR("@index %s (%s:%d, in gpu fn %s)", m, fn.file.c_str(), n.line, fn.name.c_str());
  }
  [[noreturn]] void fail(const Node& n, const char* fmt, long a = 0, long b = 0) {
    indexFail(*fr->fn, n, fmt, a, b);
  }

  // ---- expressions: x's value into out ----
  W evalU(int x) { W w; eval(x, &w); return w; }
  float evalF(int x) { W w; eval(x, &w); return F(w); }
  Flow loop(const Node& n, uint64_t& trips) {  // a while or a for (trips: its iterations)
    if (n.op == WHILE) {
      while (evalU(kid(n, 0)) && !discarded) {
        trips++;
        Flow f = block(kid(n, 1));
        if (f == BRK) break;
        if (f == RET) return f;
      }
      return NEXT;
    }
    W end;
    eval(kid(n, 1), &end), eval(kid(n, 0), slot(n.a));
    for (; forBefore(n.ty, *slot(n.a), end); *slot(n.a) = forNext(n.ty, *slot(n.a))) {
      trips++;
      Flow f = block(kid(n, 2));
      if (f == BRK) break;
      if (f == RET) return f;
    }
    return NEXT;
  }
  void eval(int x, W* out) {  // (an f16's: each operation rounded to an f16, as the GPU's are)
    if (dt && !quiet && !replaying()) {
      if (helper) dt->helperNodes++;
      else dt->evals[x]++, dt->slots[x]++, dt->live[x]++, cost && ++*cost;
    }
    calc(x, out);
    if (isHalf(at(x).ty))
      for (int i = 0, k = words(at(x).ty); i < k; i++) out[i] = roundHalf(out[i]);
  }
  void calc(int x, W* out) {
    const Node& n = at(x);
    if (discarded) { memset(out, 0, 4 * words(n.ty)); return; }
    if (n.op != LIT && u.folds[x]) { *out = n.ty == BOOL ? (W)(fold(x) != 0) : B((float)fold(x)); return; }
    switch (n.op) {
      case LIT:
        if (isWide(n.ty)) return put64(out, n.bits);
        *out = n.ty == BOOL || isInt(n.ty) ? (W)(int64_t)n.n : B(lit(n.n));
        return;
      case LOCAL: memcpy(out, fr->w + (*fr->at)[n.a], 4 * words(n.ty)); return;
      case GVAR: {  // a gpu var that is a number (a table is read by INDEX)
        const Table& t = u.tables[n.a];
        *out = isInt(t.elem) ? (W)(int64_t)t.vals[0] : B(lit(t.vals[0]));
        return;
      }
      case INDEX: return index(n, out);
      case FIELD: {
        const Node& b = at(kid(n, 0));
        if (isGroup(b.ty))
          return readGroup(out, words(n.ty), [&] {
            V v = resource(n);
            if (uint8_t* p = whole(n, v)) return bytes(n.ty, p, out, true);
            wordsOf(u, v, n.ty, out, [&] { return what(n); });
          });
        Tmp s(words(b.ty));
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
        if (isWide(n.ty)) return put64(out, 0 - U64of(out));
        for (int i = 0; i < k; i++) out[i] = n.ty == I32 ? 0u - out[i] : B(-F(out[i]));  // (an i32 wraps)
        return;
      }
      case NOT: *out = !evalU(kid(n, 0)); return;
      case BIN: return binary(n, out);
      case SELECT: return eval(kid(n, evalU(kid(n, 0)) ? 1 : 2), out);
      case CONV: {  // between f32 and u32 or i32 as WGSL converts; between u32 and i32, the same bits
        int from = at(kid(n, 0)).ty;
        if (isWide(n.ty) || isWide(from)) {
          W in[2];
          eval(kid(n, 0), in);
          return conv64(n.ty, from, in, out);
        }
        W w = evalU(kid(n, 0));
        bool fromFloat = from == F32 || from == F16;
        if (n.ty == F32 || n.ty == F16) *out = fromFloat ? w : B(from == I32 ? (float)(int32_t)w : (float)w);
        else if (!fromFloat) *out = w;
        else *out = n.ty == U32 ? toU32(F(w)) : toI32(F(w));
        return;
      }
      case CALL: {
        const Fn& f = u.fns[n.a];
        Tmp args(std::max(1, f.argWords));
        for (int i = 0, at = 0; i < n.nk; i++) eval(kid(n, i), args.data() + at), at += words(f.types[i]);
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
  // a group's list (a storage list, of no fixed size, or workgroup memory's of n), indexed where it is
  bool groupList(const Node& b) { return b.op == FIELD && isArray(b.ty) && isGroup(at(kid(b, 0)).ty); }
  std::string what(const Node& n) { return u.groups[at(kid(n, 0)).ty - GROUP].name + "." + n.s; }
  V resource(const Node& n) {
    W g = evalU(kid(n, 0));
    V v = NIL;
    bool method = false;
    if (cache) {
      size_t key = (size_t)g * u.nodes.size() + (size_t)(&n - u.nodes.data());
      if (key < cache->size()) v = (*cache)[key];
    } else if (!fieldOf(group(g), intern(n.s), &v, &method) || method) v = NIL;
    if (v == NIL) ERR("@argument %s: the group has no %s (in gpu fn %s)", what(n).c_str(), n.s.c_str(), fr->fn->name.c_str());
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
  // a storage list's element: its wika value (a list's element), or where its bytes are (p, null wika value)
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
  // Update a storage map in place; scalar, vector and matrix values are replaced by the caller.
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
    return valueOf(u, t, w);
  }
  // x (a part of a storage resource) = w: what holds it read, changed and set, down to the resource
  void store(int x, const W* w) {
    const Node& n = at(x);
    const Node& b = at(kid(n, 0));
    if (n.op == FIELD && isGroup(b.ty)) {
      V g = group(evalU(kid(n, 0)));
      if (!is(g, K::Map)) ERR("@argument %s is set: the group is a map, got %s", what(n).c_str(), typeName(g));
      V old = resource(n);
      if (uint8_t* p = whole(n, old)) return bytes(n.ty, p, const_cast<W*>(w), false);
      volatile V v = update(old, n.ty, w);
      if ((V)v != old) mapPut(as<Map>(g), n.s, (V)v);
      return;
    }
    if (n.op == INDEX && groupList(b)) {
      Elem e = storageAt(n);
      if (e.p) return bytes(n.ty, e.p, const_cast<W*>(w), false);
      V nv = update(e.l->v()[e.i], n.ty, w);
      e.l->v()[e.i] = nv;
      return;
    }
    Tmp whole(words(b.ty));
    storing++;
    eval(kid(n, 0), whole.data());
    storing--;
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
  // where place x is, if a resource's bytes hold it (else null: a wika value, or a local)
  uint8_t* addr(int x) {
    const Node& n = at(x);
    if ((n.op != FIELD && n.op != INDEX) || n.nk < 1) return nullptr;
    const Node& b = at(kid(n, 0));
    if (n.op == FIELD && isGroup(b.ty)) return whole(n, resource(n));
    if (n.op == INDEX && groupList(b)) return storageAt(n).p;
    uint8_t* p = isStruct(b.ty) || isArray(b.ty) ? addr(kid(n, 0)) : nullptr;
    if (!p) return nullptr;
    if (n.op == FIELD) {
      return p + fieldB(b.ty, n.a);
    }
    W i = evalU(kid(n, 1));
    if (i >= u.arrays[b.ty - ARRAY].n) fail(n, "index %ld of a list of %ld", (long)i, (long)u.arrays[b.ty - ARRAY].n);
    return p + (size_t)i * strideB(n.ty);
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
    if (groupList(b))  // a group's list's element, from its wika value or its bytes
      return readGroup(out, words(n.ty), [&] {
        Elem e = storageAt(n);
        if (e.p) return bytes(n.ty, e.p, out, true);
        wordsOf(u, e.l->v()[e.i], n.ty, out, [&] { return what(b) + "[i]"; });
      });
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
    eval(kid(n, 0), a);
    if (n.nk > 1) eval(kid(n, 1), b);
    methodOn(n, a, b, out);
  }
  void methodOn(const Node& n, const W* a, const W* b, W* out) {  // its vector's words, and its argument's
    int vt = at(kid(n, 0)).ty, k = size(vt);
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
  // A bitcast can observe which NaN payload the CPU chooses. Use the same
  // instructions in every scalar path, even for commutative operators.
  [[gnu::noinline]] static W arithBits(int op, bool floored, W left, W right) {
    float a = F(left), b = F(right);
    switch (op) {
      case '+': return B(a + b);
      case '-': return B(a - b);
      case '*': return B(a * b);
      case '/': return B(a / b);
      default: return B(floored ? a - b * std::floor(a / b) : std::fmod(a, b));
    }
  }
  void binary(const Node& n, W* out) {
    int op = n.a;
    const Node &l = at(kid(n, 0)), &r = at(kid(n, 1));
    if (op == T_AND) { *out = evalU(kid(n, 0)) && evalU(kid(n, 1)); return; }
    if (op == T_OR) { *out = evalU(kid(n, 0)) || evalU(kid(n, 1)); return; }
    W a[16], b[16];
    eval(kid(n, 0), a), eval(kid(n, 1), b);
    binaryOn(n, a, b, out);
  }
  void binaryOn(const Node& n, const W* a, const W* b, W* out) {  // its operands' words (not && or ||)
    int op = n.a;
    const Node &l = at(kid(n, 0)), &r = at(kid(n, 1));
    if (isWide(l.ty)) return bin64(op, l.ty, a, b, out);
    if (n.ty == BOOL) {  // a comparison
      bool lt, eq;
      bool ge, gt, le;
      if (l.ty == F32 || l.ty == F16) {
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
        case '-': *out = x - y; return;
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
    if (n.ty == I32) {  // two's complement, wrapping; % floored (wika's), and 0 by 0 (WGSL's)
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
    for (int i = 0; i < k; i++) out[i] = arithBits(op, n.b, a[sa ? 0 : i], b[sb ? 0 : i]);
  }
  void matrix(int lt, int rt, const W* a, const W* b, W* out) {  // m * v, v * m, m * m, m * k (columns)
    bool left = isMat(lt), right = isMat(rt), scalar = words(lt) == 1 || words(rt) == 1;
    int k = size(left ? lt : rt);
    float x[16], y[16], product[16];
    memcpy(x, a, sizeof(float) * words(lt));
    memcpy(y, b, sizeof(float) * words(rt));
    matProduct(x, y, product, k, left, right, scalar);
    memcpy(out, product, sizeof(float) * ((left && right) || scalar ? k * k : k));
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
    if (n.a == B_ATOMIC) return atomic(n, out);
    if (isSync(n)) return sync(n, out);
    if (n.a == B_FROM_BITS || n.a == B_BITS) { eval(kid(n, 0), out); return; }  // (a word is its bits already)
    if (n.a == B_COUNT_ONES) { *out = (W)std::popcount(evalU(kid(n, 0))); return; }
    if (n.a == B_LEADING_ZEROS) { *out = (W)std::countl_zero(evalU(kid(n, 0))); return; }
    if (n.a == B_UNPACK) {
      W x = evalU(kid(n, 0));
      for (int i = 0; i < 4; i++) out[i] = B((float)((x >> (8 * i)) & 255) / 255.0f);
      return;
    }
    W a[4], b[4], c[4];
    eval(kid(n, 0), a);
    if (n.nk > 1) eval(kid(n, 1), b);
    if (n.nk > 2) eval(kid(n, 2), c);
    mathOn(n, a, b, c, out);
  }
  // a math builtin (sqrt ... mix smoothstep clamp, min max abs sign of i32s), of its arguments' words
  static bool isMath(int b) { return gpu::isMath(b); }
  static W mathI32(int op, W a, W b, W c) {
    int32_t x = (int32_t)a, y = (int32_t)b, z = (int32_t)c;
    switch (op) {
      case B_ABS: return x < 0 ? 0u - a : a;
      case B_MIN: return (W)std::min(x, y);
      case B_MAX: return (W)std::max(x, y);
      case B_CLAMP: return (W)std::min(std::max(x, y), z);
      case B_SIGN: return (W)(x > 0 ? 1 : x < 0 ? -1 : 0);
    }
    return 0;
  }
  static float mathF32(int op, float x, float y, float z) {
    switch (op) {
      case B_MIX: return x * (1.0f - z) + y * z;
      case B_SMOOTHSTEP: {
        float t = std::fmin(std::fmax((z - x) / (y - x), 0.0f), 1.0f);
        return t * t * (3.0f - 2.0f * t);
      }
      case B_CLAMP: return std::fmin(std::fmax(x, y), z);
      case B_ATAN2: case B_POW: case B_MIN: case B_MAX: return math2(op, x, y);
      default: return math1(op, x);
    }
  }
  [[gnu::noinline]] static W mathBits(int op, W a, W b, W c) {
    return B(mathF32(op, F(a), F(b), F(c)));
  }
  void mathOn(const Node& n, const W* a, const W* b, const W* c, W* out) {
    if (n.ty == I32) { *out = mathI32(n.a, a[0], n.nk > 1 ? b[0] : 0, n.nk > 2 ? c[0] : 0); return; }
    auto arg = [&](const W* w, int i, int which) {
      return which >= n.nk ? W(0) : words(at(kid(n, which)).ty) == 1 ? w[0] : w[i];
    };
    for (int i = 0, k = words(n.ty); i < k; ++i)
      out[i] = mathBits(n.a, arg(a, i, 0), arg(b, i, 1), arg(c, i, 2));
  }

  // An atomic's method, on the atomic where it is: read, changed and set at once (one invocation runs at a time here)
  void atomic(const Node& n, W* out) {
    int place = kid(n, 0);
    if (at(place).ty == ATOMIC_U64 || at(place).ty == ATOMIC_I64) return atomic64(n, out);
    bool i32 = at(place).ty == ATOMIC_I32;
    W old, a = 0, b = 0;
    if (n.nk > 1) a = evalU(kid(n, 1));
    if (n.nk > 2) b = evalU(kid(n, 2));
    W got[2];  // its result: one read of a group's, replayed as one
    int k = n.b == A_COMPARE_EXCHANGE ? 2 : n.b == A_STORE ? 0 : 1;
    if (replaying()) return readGroup(out, k, [] {});
    auto change = [&](W old, W& v) {  // the atomic's value after it, from old; false: unchanged
      v = old;
      switch (n.b) {
        case A_LOAD: return false;
        case A_STORE: case A_EXCHANGE: v = a; break;
        case A_ADD: v = old + a; break;
        case A_SUB: v = old - a; break;
        case A_MAX: v = i32 ? (W)std::max((int32_t)old, (int32_t)a) : std::max(old, a); break;
        case A_MIN: v = i32 ? (W)std::min((int32_t)old, (int32_t)a) : std::min(old, a); break;
        case A_AND: v = old & a; break;
        case A_OR: v = old | a; break;
        case A_XOR: v = old ^ a; break;
        case A_COMPARE_EXCHANGE: v = b; return old == a;  // (never failing as WGSL's weak one may)
      }
      return true;
    };
    W v;
    if (threaded && !mute())  // on one of several threads: on its bytes, at once (or under the lock, a wika value's)
      if (W* q = (W*)addr(place)) {
        old = __atomic_load_n(q, __ATOMIC_SEQ_CST);
        while (change(old, v) && !__atomic_compare_exchange_n(q, &old, v, true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        got[0] = old, got[1] = old == a;
        return readGroup(out, k, [&] { memcpy(out, got, 4 * k); });
      }
    std::optional<Locked> hold;
    if (threaded) hold.emplace(atomicMu);
    storing++;
    eval(place, &old);
    storing--;
    if (discarded) return;
    if (change(old, v) && !mute()) store(place, &v);
    got[0] = old, got[1] = old == a;
    readGroup(out, k, [&] { memcpy(out, got, 4 * k); });
  }

  // a 64-bit atomic's: load, store, add, sub, and, or, xor (one invocation at a time, so exact; the GPU's two halves are
  // exact once all are done)
  void atomic64(const Node& n, W* out) {
    int place = kid(n, 0);
    W old[2], a[2] = {0, 0};
    if (n.nk > 1) eval(kid(n, 1), a);
    int k = n.b == A_LOAD ? 2 : 0;
    if (replaying()) return readGroup(out, k, [] {});
    uint64_t x = U64of(a);
    auto change = [&](uint64_t o) {
      switch (n.b) {
        case A_STORE: return x;
        case A_ADD: return o + x;
        case A_SUB: return o - x;
        case A_AND: return o & x;
        case A_OR: return o | x;
        case A_XOR: return o ^ x;
      }
      return o;
    };
    if (threaded && !mute())  // (its two words, low first, a uint64_t aligned to 8)
      if (uint64_t* q = (uint64_t*)addr(place)) {
        uint64_t o = __atomic_load_n(q, __ATOMIC_SEQ_CST);
        while (n.b != A_LOAD && !__atomic_compare_exchange_n(q, &o, change(o), true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        put64(old, o);
        return readGroup(out, k, [&] { memcpy(out, old, 4 * k); });
      }
    std::optional<Locked> hold;
    if (threaded) hold.emplace(atomicMu);
    storing++;
    eval(place, old);
    storing--;
    if (discarded) return;
    uint64_t o = U64of(old), v = change(o);
    W nv[2];
    put64(nv, v);
    if (n.b != A_LOAD && !mute()) store(place, nv);
    readGroup(out, k, [&] { memcpy(out, old, 4 * k); });
  }

  // ---- where a workgroup's invocations meet: a barrier, a subgroup's operation ----
  // Alone (a call, not a workgroup's dispatch), an invocation is a workgroup and a subgroup of one; in a dispatch, the
  // meeting's result if met (met), or else the run stops here, its arguments noted.
  void sync(const Node& n, W* out) {
    int k = words(n.ty);
    int aw = 0;
    for (int i = 0; i < n.nk; i++) aw += words(at(kid(n, i)).ty);
    Tmp args(std::max(1, aw));
    for (int i = 0, o = 0; i < n.nk; i++) eval(kid(n, i), args.data() + o), o += words(at(kid(n, i)).ty);
    memset(out, 0, 4 * k);
    if (discarded) return;
    if (!meet) {
      const W* one = args.data();
      if (n.a == B_SUBGROUP) subgroupOp(*this, n, &one, 1, 0, out);
      return;
    }
    if (meet->passed < (int)met->size()) {
      memcpy(out, met->of(meet->passed++, inv), 4 * k);
      return;
    }
    meet->node = int(&n - u.nodes.data()), meet->args.assign(args.begin(), args.end()), discarded = true;
  }
  // ---- textures ----
  static V field(V m, int name) {
    V f;
    bool method = false;
    return fieldOf(m, name, &f, &method) && !method ? f : NIL;
  }
  static Image blankImage() {
    static const uint8_t black[4] = {0, 0, 0, 255};
    Image im;
    im.w = im.h = 1, im.fmt = RGBA8, im.texel = 4, im.levels[0] = black, im.nlevels = 1;
    return im;
  }
  // (their errors' strings made only for an error: these run at each sample)
  Image image(const Node& t) {  // t: a group's texture, or a table's (an INDEX of the table)
    V v;
    W ti = 0;
    if (t.op == INDEX) {  // a table's: past its end, or an empty slot, opaque black (as a resource table's empty slot reads)
      const Node& tb = at(kid(t, 0));
      V l = resource(tb);
      ti = evalU(kid(t, 1));
      if (!is(l, K::List)) ERR("@argument %s is a table of textures: on the CPU a list of images, got %s", what(tb).c_str(), typeName(l));
      v = ti < as<List>(l)->size() ? as<List>(l)->v()[ti] : NIL;
      if (v == NIL) return blankImage();
    } else v = resource(t);
    auto name = [&] { return t.op == INDEX ? what(at(kid(t, 0))) + "[" + std::to_string(ti) + "]" : what(t); };
    Image im;
    readImage(v, t.ty, im, name);
    return im;
  }
  static bool readImage(V v, int type, Image& im, Why name, bool strict = true) {
    static const int WIDTH = intern("width"), HEIGHT = intern("height"), FORMAT = intern("format"), LEVELS = intern("levels");
    auto error = [&](auto message) { if (strict) message(); return false; };
    if (!is(v, K::Map)) return error([&] { ERR("@argument %s is a texture: on the CPU an image (gpu.image({width, height, format, data})), got %s", name().c_str(), typeName(v)); });
    V wv = field(v, WIDTH), hv = field(v, HEIGHT), fv = field(v, FORMAT), lv = field(v, LEVELS);
    auto dimension = [](V x) { return isNum(x) && num(x) >= 1 && num(x) <= INT32_MAX; };
    if (!dimension(wv) || !dimension(hv)) return error([&] { ERR("@argument %s: an image has a width and a height (whole numbers from 1)", name().c_str()); });
    im.w = (int)num(wv), im.h = (int)num(hv);
    std::string_view f = is(fv, K::Str) ? as<Str>(fv)->sv() : std::string_view();
    im.fmt = -1;
    for (int i = 0; i < (int)(sizeof FORMATS / sizeof *FORMATS); i++) if (f == FORMATS[i].name) im.fmt = i, im.texel = FORMATS[i].bytes;
    if (im.fmt < 0) return error([&] { ERR("@argument %s: an image's format is rgba8unorm, rgba8unorm-srgb, bgra8unorm, r8unorm, rg8unorm, rgba16float, r32float, rgba32float, r32uint, depth32float, ..., got %s", name().c_str(), toStr(fv, true).c_str()); });
    if ((type == UTEXTURE) != (im.fmt == R32U)) return error([&] {
      ERR("@argument %s is a %s, and its image is %s: %s", name().c_str(), type == UTEXTURE ? "texture2d<u32>" : "texture2d", FORMATS[im.fmt].name, type == UTEXTURE ? "a texture2d<u32> reads an r32uint image" : "an r32uint image is read by a texture2d<u32>");
    });
    if (!is(lv, K::List) || !as<List>(lv)->size()) return error([&] { ERR("@argument %s: an image has levels, a list of each mip level's bytes", name().c_str()); });
    if (as<List>(lv)->size() > Image::MAX_LEVELS) return error([&] { ERR("@argument %s: an image has at most %d levels, got %ld", name().c_str(), Image::MAX_LEVELS, (long)as<List>(lv)->size()); });
    for (size_t l = 0; l < as<List>(lv)->size(); l++) {
      V b = as<List>(lv)->v()[l];
      uint64_t pixels = (uint64_t)im.width((int)l) * im.height((int)l);
      if (pixels > SIZE_MAX / im.texel) return error([&] { ERR("@argument %s: level %ld is too large for a CPU image buffer", name().c_str(), (long)l); });
      size_t want = (size_t)pixels * im.texel;
      const Buf* buffer = is(b, K::Buf) ? strict ? bufLive(b) : as<Buf>(b) : nullptr;
      if (!buffer || buffer->gone || buffer->n * bufElem(buffer->et) < want)
        return error([&] { ERR("@argument %s: level %ld of a %dx%d %s image is %ld bytes", name().c_str(), (long)l, im.w, im.h, FORMATS[im.fmt].name, (long)want); });
      im.levels[im.nlevels++] = buffer->p;
    }
    return true;
  }
  Sampler sampler(const Node& s) {
    Sampler sm;
    readSampler(resource(s), sm, [&] { return what(s); });
    return sm;
  }
  static bool readSampler(V v, Sampler& sm, Why name, bool strict = true) {
    static const int FILTER = intern("filter"), MAG = intern("mag"), MIN = intern("min"), MIPMAP = intern("mipmap"), ADDRESS = intern("address"),
                     ADDRESS_U = intern("addressU"), ADDRESS_V = intern("addressV"), LOD_MIN = intern("lodMin"), LOD_MAX = intern("lodMax");
    if (!is(v, K::Map)) {
      if (strict) ERR("@argument %s is a sampler: on the CPU a map of its fields ({filter: \"linear\", address: \"repeat\", ...}), got %s", name().c_str(), typeName(v));
      return false;
    }
    bool ok = true;
    auto str = [&](int k, std::string_view d) -> std::string_view {
      V x = field(v, k);
      if (x == NIL) return d;
      if (!is(x, K::Str)) {
        if (strict) ERR("@argument %s.%s is a string, got %s", name().c_str(), symName(k).c_str(), typeName(x));
        ok = false;
        return d;
      }
      return as<Str>(x)->sv();
    };
    auto filter = [&](int k, std::string_view d) {
      std::string_view x = str(k, d);
      if (x != "nearest" && x != "linear") {
        if (strict) ERR("@argument %s.%s is \"nearest\" or \"linear\", not \"%.*s\"", name().c_str(), symName(k).c_str(), (int)x.size(), x.data());
        ok = false;
      }
      return x == "linear";
    };
    auto address = [&](int k, std::string_view d) {
      std::string_view x = str(k, d);
      if (x == "clamp" || x == "clamp-to-edge") return 0;
      if (x == "repeat") return 1;
      if (x == "mirror" || x == "mirror-repeat") return 2;
      if (strict) ERR("@argument %s.%s is \"clamp\", \"repeat\" or \"mirror\", not \"%.*s\"", name().c_str(), symName(k).c_str(), (int)x.size(), x.data());
      ok = false;
      return 0;
    };
    std::string_view all = filter(FILTER, "nearest") ? "linear" : "nearest";
    sm.magLinear = filter(MAG, all), sm.minLinear = filter(MIN, all), sm.mipLinear = filter(MIPMAP, "nearest");
    std::string_view a = str(ADDRESS, "clamp");
    sm.address[0] = address(ADDRESS_U, a), sm.address[1] = address(ADDRESS_V, a);
    V lo = field(v, LOD_MIN), hi = field(v, LOD_MAX);
    if (lo != NIL) sm.lodMin = (float)num(lo);
    if (hi != NIL) sm.lodMax = (float)num(hi);
    return ok;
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
  [[gnu::noinline]] static void sampled(const Image& im, const Sampler& s, float u, float v, float lambda, float* o) {
    lambda = std::fmin(std::fmax(lambda, s.lodMin), s.lodMax);
    bool linear = lambda <= 0 ? s.magLinear : s.minLinear;
    float q = (float)(im.nlevels - 1), d = std::fmin(std::fmax(lambda, 0.0f), q);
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
    if (n.a == B_TLEVELS) { *out = (W)im.nlevels; return; }
    if (n.a == B_TSIZE) {
      W l = u32At(1);
      if (l >= (W)im.nlevels) fail(n, textureBoundsMessage(TextureBounds::Level), (long)l, (long)im.nlevels);
      *out = (W)(n.b ? im.height((int)l) : im.width((int)l));
      return;
    }
    float o[4];
    if (n.a == B_TLOAD) {
      W x = u32At(1), y = u32At(2), l = u32At(3);
      if (l >= (W)im.nlevels) fail(n, textureBoundsMessage(TextureBounds::Level), (long)l, (long)im.nlevels);
      if (x >= (W)im.width((int)l) || y >= (W)im.height((int)l)) fail(n, textureBoundsMessage(TextureBounds::Texel), (long)x, (long)y);
      if (im.fmt == R32U) { memcpy(out, im.levels[l] + ((size_t)y * im.width((int)l) + x) * 4, 4); return; }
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
    trace->nodes.push_back(int(&n - u.nodes.data())), trace->w.insert(trace->w.end(), args, args + k), trace->at.push_back((int)trace->w.size());
    if (i < known->size()) { memcpy(out, known->of(i, lane), 4 * m); return true; }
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
  W* slot(int s) { return fr->w + (*fr->at)[s]; }
  Flow exec(int x) {
    const Node& n = at(x);
    switch (n.op) {
      case VAR: eval(kid(n, 0), slot(n.a)); return NEXT;
      case CALL: case BUILTIN: {  // its result unused
        Tmp w(std::max(2, words(n.ty)));
        eval(x, w.data());
        return NEXT;
      }
      case ASSIGN: {
        const Node& t = at(kid(n, 0));
        if (stored(kid(n, 0))) {
          Tmp w(words(t.ty));
          eval(kid(n, 1), w.data());
          if (!mute()) store(kid(n, 0), w.data());
          return NEXT;
        }
        if (t.op == LOCAL) {  // the whole value first, then the slot: the value may read what it replaces (v = vec2f(v.y, v.x))
          int k = words(t.ty);
          Tmp w(k);
          eval(kid(n, 1), w.data());
          memcpy(slot(t.a), w.data(), 4 * k);
          return NEXT;
        }
        const Node& v = at(kid(t, 0));
        if (isArray(v.ty)) {
          int k = words(t.ty);
          Tmp w(k);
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
          if (c >= (W)size(v.ty))
            fail(t, isMat(v.ty) ? "index %ld of a matrix of %ld columns" : "index %ld of a vector of %ld", (long)c, (long)size(v.ty));
        }
        int k = words(t.ty);
        Tmp value(k);
        eval(kid(n, 1), value.data());
        memcpy(slot(v.a) + (size_t)c * k, value.data(), sizeof(W) * k);
        return NEXT;
      }
      case IF: {
        int conds = (n.nk - n.b) / 2;
        for (int i = 0; i < conds; i++)
          if (evalU(kid(n, 2 * i))) return block(kid(n, 2 * i + 1));
        return n.b ? block(kid(n, n.nk - 1)) : NEXT;
      }
      case WHILE: case FOR: {
        uint64_t trips = 0;
        Flow f = loop(n, trips);
        if (dt && !quiet && !helper && !replaying()) dt->trips[&n - u.nodes.data()][log2Bucket(trips)]++;
        return f;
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
  // fn f's slots' words in its frame, and the frame's size last
  const std::vector<int>& offsetsOf(int f) { return u.fns[f].frame; }
  int argWords(int f) { return u.fns[f].argWords; }
  void call(int f, const W* args, W* out) {
    const std::vector<int>& at = offsetsOf(f);
    const Fn& fn = u.fns[f];
    Tmp mem(std::max(1, at.back()));
    Frame me{&fn, mem.data(), &at, out};
    memcpy(me.w, args, 4 * argWords(f));
    Frame* outer = fr;
    fr = &me;
    block(fn.body);
    fr = outer;
  }
};

// ---- a gang: up to 64 invocations of a fn at once (SPMD, as a GPU's lanes), each node evaluated once for the lanes
// live there (a mask), and in it lane by lane. A value in flight is its words lane by lane (word w of lane l at
// w * L + l); a frame's slots are each lane's own (lane l's at l * size), as a Run's frame is, so what the gang doesn't
// do itself Run does for one lane at a time, reading and setting that lane's slots: the same code, so the same bits.
// Lanes run interleaved, node by node, so invocations that race (one reading what another sets) may see other values
// than one after another would; a GPU's may too.
struct Gang {
  using M = uint64_t;
  const Unit& u;
  Run& r;  // its scalar runner: sizes, resources, and one lane's run of what the gang doesn't do itself
  int L;
  struct Frame {
    const Fn* fn;
    W* w;  // each lane's slots
    int size;
    const std::vector<int>* at;
    W* ret;            // the result's words, lane by lane
    M returned = 0, brk = 0, cont = 0;  // lanes that returned; that broke out of (or continued) the innermost loop
  };
  Frame* fr = nullptr;
  M discarded = 0;
  int sub = 0;  // a workgroup's gang (its lanes all of one workgroup, by local index): its subgroups' size, else 0
  GpuStats* st = nullptr;  // wika --profile's, and this gang's counts until it ends
  uint64_t nNodes = 0, nLive = 0, nByLane = 0, nGathers = 0;
  GpuDetail* dt;    // profiling it (gpuDraw's or gpuDispatch's profile: true): its nodes' counts, and each lane's
  GpuDetail* rDt;   // (r's, which counts nothing while it runs a lane's part of the gang's)
  bool skipCount = false;
  uint32_t laneCost[64];
  Gang(const Unit& u, Run& r, int lanes, GpuStats* st = nullptr) : u(u), r(r), L(lanes), st(st), dt(detailOf(&u)), rDt(r.dt) {
    r.dt = nullptr;
    if (dt) memset(laneCost, 0, sizeof laneCost);
  }
  ~Gang() {
    r.dt = rDt;
    if (!st) return;
    st->invocations.fetch_add(L, std::memory_order_relaxed), st->nodes.fetch_add(nNodes, std::memory_order_relaxed);
    st->slots.fetch_add(nNodes * L, std::memory_order_relaxed), st->live.fetch_add(nLive, std::memory_order_relaxed);
    st->byLane.fetch_add(nByLane, std::memory_order_relaxed), st->gathers.fetch_add(nGathers, std::memory_order_relaxed);
  }

  const Node& at(int x) { return u.nodes[x]; }
  int kid(const Node& n, int i) { return u.kid(n, i); }
  int words(int t) { return t <= BOOL || t == I32 ? 1 : r.words(t); }  // (the usual ones inline)
  static int first(M m) { return std::countr_zero(m); }
  template <class F> static void each(M m, F&& f) {
    if (m == ~M(0)) {  // every lane of 64: a plain loop, which the compiler makes vector code of where it can
      for (int l = 0; l < 64; l++) f(l);
      return;
    }
    for (; m; m &= m - 1) f(first(m));
  }
  W* slotOf(int l, int s) { return fr->w + (size_t)l * fr->size + (*fr->at)[s]; }
  // run's frame for lane l (Run reads and sets its slots where they are)
  struct LaneRun {
    Gang& g;
    Run::Frame f;
    Run::Frame* outer;
    LaneRun(Gang& g, int l) : g(g), f{g.fr->fn, g.fr->w + (size_t)l * g.fr->size, g.fr->at, nullptr}, outer(g.r.fr) {
      g.r.fr = &f, g.r.discarded = false;
    }
    ~LaneRun() {
      g.r.fr = outer;
    }
  };
  // x for lane l alone, by Run: its words into out (lane by lane)
  void byLane(int x, int l, W* out) {
    if (st) nByLane++;
    if (dt) dt->byLane[x]++;
    int k = words(at(x).ty);
    W tmp[64];
    std::vector<W> big(k > 64 ? k : 0);
    W* w = k > 64 ? big.data() : tmp;
    {
      LaneRun lr(*this, l);
      r.eval(x, w);
      if (r.discarded) discarded |= M(1) << l;
    }
    for (int i = 0; i < k; i++) out[(size_t)i * L + l] = w[i];
  }
  void byLanes(int x, M m, W* out) {
    if (dt && at(x).op == BUILTIN && at(x).a == B_ATOMIC) atomicLanes(x, m);
    each(m, [&](int l) { byLane(x, l, out); });
  }
  // profiling: an atomic's lanes, and those of them on a place another lane of the gang is on too (they wait on each other)
  void atomicLanes(int x, M m) {
    const void* ps[64];
    int n = 0, same = 0;
    each(m, [&](int l) {
      const void* p;
      {
        LaneRun lr(*this, l);
        p = r.addr(kid(at(x), 0));
      }
      if (!p) return;
      for (int j = 0; j < n; j++) if (ps[j] == p) { same++; return; }
      ps[n++] = p;
    });
    dt->atomics[x] += std::popcount(m), dt->conflicts[x] += same;
  }

  // scratch words, lane by lane (the thread's scratch: a gang mallocs nothing)
  struct Vals : Tmp {
    Vals() = default;
    Vals(Gang&, size_t n) : Tmp(n) {}
  };

  // ---- expressions: x's value for the lanes in m, into out (lane by lane) ----
  Vals value(int x, M m) {
    Vals v(*this, (size_t)std::max(1, words(at(x).ty)) * L);
    eval(x, m, v.data());
    return v;
  }
  void eval(int x, M m, W* out) {
    if (!m) return;
    int t = at(x).ty;
    if (st) nNodes++, nLive += std::popcount(m);
    if (dt) {
      if (skipCount) skipCount = false;
      else dt->evals[x]++, dt->slots[x] += L, dt->live[x] += std::popcount(m), each(m, [&](int l) { laneCost[l]++; });
    }
    if ((m & (m - 1)) && x < (int)u.uniform.size() && u.uniform[x] && at(x).op > GVAR) {  // the same for every lane: once, then copied
      int l = first(m), k = words(t);
      skipCount = dt != nullptr;
      eval(x, M(1) << l, out);
      for (int i = 0; i < k; i++) {
        W w = out[(size_t)i * L + l];
        each(m, [&](int j) { out[(size_t)i * L + j] = w; });
      }
      return;
    }
    calc(x, m, out);
    if (isHalf(t))
      for (int i = 0, k = words(t); i < k; i++) each(m, [&](int l) { out[(size_t)i * L + l] = roundHalf(out[(size_t)i * L + l]); });
  }
  // k words of src's lanes in m into dst (each word's L lanes apart): never the others, which another branch may have set
  void copy(M m, W* dst, const W* src, int k) {
    if (m == (L == 64 ? ~M(0) : (M(1) << L) - 1)) { memcpy(dst, src, 4 * (size_t)k * L); return; }
    for (int i = 0; i < k; i++) each(m, [&](int l) { dst[(size_t)i * L + l] = src[(size_t)i * L + l]; });
  }
  void broadcast(M m, const W* w, int k, W* out) {
    for (int i = 0; i < k; i++) each(m, [&](int l) { out[(size_t)i * L + l] = w[i]; });
  }
  void calc(int x, M m, W* out) {
    const Node& n = at(x);
    if (n.op != LIT && u.folds[x]) {
      W w = n.ty == BOOL ? (W)(r.fold(x) != 0) : B((float)r.fold(x));
      return broadcast(m, &w, 1, out);
    }
    int k = words(n.ty);
    switch (n.op) {
      case LIT: {
        W w[2] = {n.ty == BOOL || isInt(n.ty) ? (W)(int64_t)n.n : B(lit(n.n)), 0};
        if (isWide(n.ty)) put64(w, n.bits);
        return broadcast(m, w, isWide(n.ty) ? 2 : 1, out);
      }
      case GVAR: {
        const Table& t = u.tables[n.a];
        W w = isInt(t.elem) ? (W)(int64_t)t.vals[0] : B(lit(t.vals[0]));
        return broadcast(m, &w, 1, out);
      }
      case LOCAL:
        each(m, [&](int l) {
          const W* s = slotOf(l, n.a);
          for (int i = 0; i < k; i++) out[(size_t)i * L + l] = s[i];
        });
        return;
      case FIELD: {
        const Node& b = at(kid(n, 0));
        if (isGroup(b.ty)) return byLanes(x, m, out);
        Vals s = value(kid(n, 0), m);
        int o = r.fieldAt(b.ty - STRUCT, n.a);
        copy(m, out, s.data() + (size_t)o * L, k);
        return;
      }
      case SWIZZLE: {
        Vals v = value(kid(n, 0), m);
        for (size_t i = 0; i < n.s.size(); i++) {
          const char* c = strchr("xyzw", n.s[i]);
          int from = c ? int(c - "xyzw") : int(strchr("rgba", n.s[i]) - "rgba");
          copy(m, out + i * L, v.data() + (size_t)from * L, 1);
        }
        return;
      }
      case NEG: {
        eval(kid(n, 0), m, out);
        if (isWide(n.ty)) {
          each(m, [&](int l) { W w[2] = {out[l], out[L + l]}; put64(w, 0 - U64of(w)); out[l] = w[0], out[L + l] = w[1]; });
          return;
        }
        for (int i = 0; i < k; i++) {
          W* o = out + (size_t)i * L;
          if (n.ty == I32) each(m, [&](int l) { o[l] = 0u - o[l]; });
          else each(m, [&](int l) { o[l] = B(-F(o[l])); });
        }
        return;
      }
      case NOT:
        eval(kid(n, 0), m, out);
        each(m, [&](int l) { out[l] = !out[l]; });
        return;
      case BIN: return binary(n, m, out);
      case SELECT: {
        Vals c = value(kid(n, 0), m);
        M yes = 0;
        each(m, [&](int l) { if (c[l]) yes |= M(1) << l; });
        eval(kid(n, 1), m & yes, out);
        eval(kid(n, 2), m & ~yes, out);
        return;
      }
      case CONV: {
        int from = at(kid(n, 0)).ty;
        if (isWide(n.ty) || isWide(from)) {
          Vals v = value(kid(n, 0), m);
          int kf = words(from);
          each(m, [&](int l) {
            W in[2] = {v[l], kf > 1 ? v[L + l] : 0}, o[2];
            conv64(n.ty, from, in, o);
            for (int i = 0; i < k; i++) out[(size_t)i * L + l] = o[i];
          });
          return;
        }
        eval(kid(n, 0), m, out);
        bool fromFloat = from == F32 || from == F16;
        each(m, [&](int l) {
          W w = out[l];
          if (n.ty == F32 || n.ty == F16) out[l] = fromFloat ? w : B(from == I32 ? (float)(int32_t)w : (float)w);
          else if (fromFloat) out[l] = n.ty == U32 ? toU32(F(w)) : toI32(F(w));
        });
        return;
      }
      case CALL: {
        const Fn& f = u.fns[n.a];
        int aw = r.argWords(n.a);
        Vals args(*this, (size_t)std::max(1, aw) * L);
        for (int i = 0, o = 0; i < n.nk; i++) eval(kid(n, i), m, args.data() + (size_t)o * L), o += words(f.types[i]);
        return call(n.a, args.data(), m, out);
      }
      case BUILTIN: return builtin(n, x, m, out);
      case METHOD: {
        Vals a = value(kid(n, 0), m), b = n.nk > 1 ? value(kid(n, 1), m) : Vals();
        int ka = words(at(kid(n, 0)).ty), kb = n.nk > 1 ? words(at(kid(n, 1)).ty) : 0;
        each(m, [&](int l) {
          W la[4], lb[4], lo[4];
          for (int i = 0; i < ka; i++) la[i] = a[(size_t)i * L + l];
          for (int i = 0; i < kb; i++) lb[i] = b[(size_t)i * L + l];
          r.methodOn(n, la, lb, lo);
          for (int i = 0; i < k; i++) out[(size_t)i * L + l] = lo[i];
        });
        return;
      }
      case INDEX: return index(n, x, m, out);
      case ARRAY_: {
        if (!n.nk) {
          for (int i = 0; i < k; i++) each(m, [&](int l) { out[(size_t)i * L + l] = 0; });
          return;
        }
        int e = words(u.arrays[n.ty - ARRAY].elem);
        for (int i = 0; i < n.nk; i++) eval(kid(n, i), m, out + (size_t)i * e * L);
        return;
      }
      case STRUCT_: {
        int o = 0;
        for (int i = 0; i < n.nk; i++) eval(kid(n, i), m, out + (size_t)o * L), o += words(u.structs[n.a].fields[i].second);
        return;
      }
    }
    byLanes(x, m, out);
  }
  void binary(const Node& n, M m, W* out) {
    int op = n.a;
    int lt = at(kid(n, 0)).ty, rt = at(kid(n, 1)).ty;
    if (op == T_AND || op == T_OR) {  // the right only where the left doesn't decide
      eval(kid(n, 0), m, out);
      M more = 0;
      each(m, [&](int l) { out[l] = out[l] != 0; if ((op == T_AND) == (out[l] != 0)) more |= M(1) << l; });
      Vals b = value(kid(n, 1), m & more);
      each(m & more, [&](int l) { out[l] = b[l] != 0; });
      return;
    }
    Vals a = value(kid(n, 0), m), b = value(kid(n, 1), m);
    int k = words(n.ty), ka = words(lt), kb = words(rt);
    if (n.ty == F32) {
      each(m, [&](int l) { out[l] = Run::arithBits(op, n.b, a[l], b[l]); });
      return;
    }
    if (isVec(n.ty) && !isHalf(n.ty) && (lt == F32 || isVec(lt)) && (rt == F32 || isVec(rt))) {
      for (int i = 0; i < k; i++) {
        const W* x = a.data() + (size_t)(ka == 1 ? 0 : i) * L;
        const W* y = b.data() + (size_t)(kb == 1 ? 0 : i) * L;
        W* o = out + (size_t)i * L;
        switch (op) {
          case '+': each(m, [&](int l) { o[l] = B(F(x[l]) + F(y[l])); }); break;
          case '-': each(m, [&](int l) { o[l] = B(F(x[l]) - F(y[l])); }); break;
          case '*': each(m, [&](int l) { o[l] = B(F(x[l]) * F(y[l])); }); break;
          case '/': each(m, [&](int l) { o[l] = B(F(x[l]) / F(y[l])); }); break;
          default: each(m, [&](int l) { o[l] = Run::arithBits(op, n.b, x[l], y[l]); });
        }
      }
      return;
    }
    if (n.ty == BOOL && lt == F32) {
      each(m, [&](int l) {
        float x = F(a[l]), y = F(b[l]);
        out[l] = op == T_EQ ? x == y : op == T_NE ? x != y : op == '<' ? x < y : op == T_LE ? x <= y : op == '>' ? x > y : x >= y;
      });
      return;
    }
    each(m, [&](int l) {
      W la[16], lb[16], lo[16];
      for (int i = 0; i < ka; i++) la[i] = a[(size_t)i * L + l];
      for (int i = 0; i < kb; i++) lb[i] = b[(size_t)i * L + l];
      r.binaryOn(n, la, lb, lo);
      for (int i = 0; i < k; i++) out[(size_t)i * L + l] = lo[i];
    });
  }
  void builtin(const Node& n, int x, M m, W* out) {
    int k = words(n.ty);
    if (isSync(n)) {  // a workgroup's gang meets there at once: all its lanes, or it's not uniform control flow
      M all = L == 64 ? ~M(0) : (M(1) << L) - 1;
      const Fn& top = u.fns.back();
      if (!sub) ERR("@gpu %s: the %s() at %s:%d meets a workgroup's invocations, run here in gangs of lanes too few", top.name.c_str(), n.s.c_str(), top.file.c_str(), n.line);
      if (m != all)
        ERR("@gpu %s: the %s() at %s:%d runs in some of a workgroup's invocations and not others (WGSL meets there only in uniform control flow)",
            top.name.c_str(), n.s.c_str(), top.file.c_str(), n.line);
      if (n.a == B_BARRIER) return;  // (they're all here: what each set before it, the others read after it)
      int xk = n.nk ? words(at(kid(n, 0)).ty) : 0;
      Vals a = n.nk ? value(kid(n, 0), m) : Vals(), d = n.nk > 1 ? value(kid(n, 1), m) : Vals();
      Vals lanes(*this, (size_t)L * (xk + 1));  // each lane's arguments, lane after lane
      for (int l = 0; l < L; l++) {
        for (int i = 0; i < xk; i++) lanes[(size_t)l * (xk + 1) + i] = a[(size_t)i * L + l];
        if (n.nk > 1) lanes[(size_t)l * (xk + 1) + xk] = d[l];
      }
      Vals o(*this, std::max(1, k));
      const W* args[64];
      for (int first = 0; first < L; first += sub) {
        int cnt = std::min(sub, L - first);
        for (int i = 0; i < cnt; i++) args[i] = lanes.data() + (size_t)(first + i) * (xk + 1);
        for (int i = 0; i < cnt; i++) {
          std::fill(o.begin(), o.end(), 0);
          subgroupOp(r, n, args, cnt, i, o.data());
          for (int w = 0; w < k; w++) out[(size_t)w * L + first + i] = o[w];
        }
      }
      return;
    }
    if (n.a == B_VEC || n.a == B_MAT) {
      int o = 0;
      for (int i = 0; i < n.nk; i++) eval(kid(n, i), m, out + (size_t)o * L), o += words(at(kid(n, i)).ty);
      for (; o < k; o++) copy(m, out + (size_t)o * L, out, 1);
      return;
    }
    if (Run::isMath(n.a)) {
      Vals a = value(kid(n, 0), m), b = n.nk > 1 ? value(kid(n, 1), m) : Vals(),
                     c = n.nk > 2 ? value(kid(n, 2), m) : Vals();
      int ka = words(at(kid(n, 0)).ty), kb = n.nk > 1 ? words(at(kid(n, 1)).ty) : 0, kc = n.nk > 2 ? words(at(kid(n, 2)).ty) : 0;
      each(m, [&](int l) {
        W la[4], lb[4], lc[4], lo[4];
        for (int i = 0; i < ka; i++) la[i] = a[(size_t)i * L + l];
        for (int i = 0; i < kb; i++) lb[i] = b[(size_t)i * L + l];
        for (int i = 0; i < kc; i++) lc[i] = c[(size_t)i * L + l];
        r.mathOn(n, la, lb, lc, lo);
        for (int i = 0; i < k; i++) out[(size_t)i * L + l] = lo[i];
      });
      return;
    }
    if (n.a == B_FROM_BITS || n.a == B_BITS) return eval(kid(n, 0), m, out);
    if (n.a == B_COUNT_ONES || n.a == B_LEADING_ZEROS) {
      eval(kid(n, 0), m, out);
      each(m, [&](int l) { out[l] = n.a == B_COUNT_ONES ? (W)std::popcount(out[l]) : (W)std::countl_zero(out[l]); });
      return;
    }
    if (n.a == B_UNPACK) {
      Vals a = value(kid(n, 0), m);
      each(m, [&](int l) { for (int i = 0; i < 4; i++) out[(size_t)i * L + l] = B((float)((a[l] >> (8 * i)) & 255) / 255.0f); });
      return;
    }
    byLanes(x, m, out);  // a storage list's length, a texture's, an atomic's: one lane at a time
  }
  void index(const Node& n, int x, M m, W* out) {
    const Node& b = at(kid(n, 0));
    int k = words(n.ty);
    if (b.ty == TABLE) {  // (uniform: one lane)
      if (m & (m - 1)) {
        if (st) nGathers++;
        if (dt) dt->gathers[x]++;
      }
      return byLanes(x, m, out);
    }
    if (r.groupList(b)) return storageRead(n, x, m, out);
    if (isArray(b.ty) && b.op == LOCAL) {  // a local list's element, in each lane's slots
      const Array& a = u.arrays[b.ty - ARRAY];
      Vals i = value(kid(n, 1), m);
      int e = words(a.elem);
      if (st || dt) {
        bool varies = false;
        W i0 = i[first(m)];
        each(m, [&](int l) { varies |= i[l] != i0; });
        nGathers += varies;
        if (dt) dt->gathers[x] += varies;
      }
      each(m, [&](int l) {
        if (i[l] >= a.n) { LaneRun lr(*this, l); r.fail(n, "index %ld of a list of %ld", (long)i[l], (long)a.n); }
        const W* s = slotOf(l, b.a) + (size_t)i[l] * e;
        for (int w = 0; w < k; w++) out[(size_t)w * L + l] = s[w];
      });
      return;
    }
    if (isArray(b.ty)) return byLanes(x, m, out);
    Vals v = value(kid(n, 0), m), i = value(kid(n, 1), m);
    int sz = size(b.ty);
    each(m, [&](int l) {
      if (i[l] >= (W)sz) { LaneRun lr(*this, l); r.fail(n, isMat(b.ty) ? "index %ld of a matrix of %ld columns" : "index %ld of a vector of %ld", (long)i[l], (long)sz); }
      int from = isMat(b.ty) ? (int)i[l] * sz : (int)i[l];
      for (int w = 0; w < k; w++) out[(size_t)w * L + l] = v[(size_t)(from + w) * L + l];
    });
  }
  // a group's storage list's element, lane by lane: the list found once where the lanes' group is one (as it is but
  // for a group passed on differently), its bytes read where they are
  void storageRead(const Node& n, int x, M m, W* out) {
    const Node& b = at(kid(n, 0));
    Vals g = value(kid(b, 0), m);
    int l0 = first(m);
    bool one = true;
    each(m, [&](int l) { one = one && g[l] == g[l0]; });
    if (!one) return byLanes(x, m, out);
    V v;
    {
      LaneRun lr(*this, l0);
      v = r.resource(b);
    }
    uint8_t* p;
    size_t bytes;
    if (!r.packed(b, v, p, bytes)) return byLanes(x, m, out);
    W len = (W)(bytes / r.strideB(n.ty));
    int st = r.strideB(n.ty), k = words(n.ty);
    Vals i = value(kid(n, 1), m);
    bool plain = !isHalf(n.ty) && r.sizeB(n.ty) == 4 * k && !isStruct(n.ty) && !isMat(n.ty) && !isArray(n.ty) && (k == 1 || isVec(n.ty));
    each(m, [&](int l) {
      if (i[l] >= len) { LaneRun lr(*this, l); r.fail(n, "index %ld of a storage list of %ld", (long)i[l], (long)len); }
      uint8_t* e = p + (size_t)i[l] * st;
      if (plain) {
        for (int w = 0; w < k; w++) memcpy(&out[(size_t)w * L + l], e + 4 * w, 4);
        return;
      }
      W lo[64];
      std::vector<W> big(k > 64 ? k : 0);
      W* wv = k > 64 ? big.data() : lo;
      r.bytes(n.ty, e, wv, true);
      for (int w = 0; w < k; w++) out[(size_t)w * L + l] = wv[w];
    });
  }

  // ---- statements, for the lanes in m ----
  M live(M m) { return m & ~fr->returned & ~fr->brk & ~fr->cont & ~discarded; }
  void block(int x, M m) {
    const Node& b = at(x);
    for (int i = 0; i < b.nk; i++) {
      M now = live(m);
      if (!now) return;
      exec(kid(b, i), now);
    }
  }
  void exec(int x, M m) {
    const Node& n = at(x);
    switch (n.op) {
      case VAR: {
        int k = words(n.ty);
        Vals v = value(kid(n, 0), m);
        each(m, [&](int l) { W* s = slotOf(l, n.a); for (int i = 0; i < k; i++) s[i] = v[(size_t)i * L + l]; });
        return;
      }
      case CALL: case BUILTIN: {  // its result unused
        Vals v(*this, (size_t)std::max(2, words(n.ty)) * L);
        eval(x, m, v.data());
        return;
      }
      case ASSIGN: return assign(n, m);
      case IF: {
        int conds = (n.nk - n.b) / 2;
        M rest = m;
        for (int i = 0; i < conds && rest; i++) {
          Vals c = value(kid(n, 2 * i), rest);
          M yes = 0;
          each(rest, [&](int l) { if (c[l]) yes |= M(1) << l; });
          if (yes) block(kid(n, 2 * i + 1), yes);
          rest &= ~yes;
        }
        if (n.b && rest) block(kid(n, n.nk - 1), rest);
        return;
      }
      case WHILE: case FOR: return loop(n, m);
      case RETURN: {
        if (n.nk) eval(kid(n, 0), m, fr->ret);
        fr->returned |= m;
        return;
      }
      case BREAK: fr->brk |= m; return;
      case CONTINUE: fr->cont |= m; return;
      case DISCARD: discarded |= m; return;
      case SWITCH: {
        Vals v = value(kid(n, 0), m);
        M rest = m;
        int otherwise = -1;
        for (int i = 1; i < n.nk; i++) {
          const Node& arm = at(kid(n, i));
          if (arm.b < 0) { otherwise = kid(arm, 0); continue; }
          M hit = 0;
          each(rest, [&](int l) {
            for (int j = 0; j < arm.b; j++)
              if ((W)(int64_t)u.vals[arm.a + j] == v[l]) { hit |= M(1) << l; break; }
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
    uint32_t trips[64];
    M ran = m;
    if (dt) memset(trips, 0, sizeof trips);
    loopOf(n, m, dt ? trips : nullptr);
    if (dt) each(ran, [&](int l) { dt->trips[&n - u.nodes.data()][log2Bucket(trips[l])]++; });
  }
  void loopOf(const Node& n, M m, uint32_t* trips) {
    M outerBrk = fr->brk, outerCont = fr->cont;
    fr->brk = fr->cont = 0;
    bool isFor = n.op == FOR;
    Vals end;
    if (isFor) {
      end = value(kid(n, 1), m);
      Vals from = value(kid(n, 0), m);
      each(m, [&](int l) { *slotOf(l, n.a) = from[l]; });
    }
    for (;;) {
      M on = m & ~fr->returned & ~fr->brk & ~discarded;
      if (!on) break;
      M go = 0;
      if (isFor) each(on, [&](int l) { if (forBefore(n.ty, *slotOf(l, n.a), end[l])) go |= M(1) << l; });
      else {
        Vals c = value(kid(n, 0), on);
        each(on, [&](int l) { if (c[l]) go |= M(1) << l; });
      }
      m = go;  // (lanes whose condition failed are done with it)
      if (!go) break;
      if (trips) each(go, [&](int l) { trips[l]++; });
      block(kid(n, isFor ? 2 : 1), go);
      fr->cont = 0;
      if (isFor) each(go & ~fr->brk & ~fr->returned & ~discarded, [&](int l) { W* i = slotOf(l, n.a); *i = forNext(n.ty, *i); });
    }
    fr->brk = outerBrk, fr->cont = outerCont;
  }
  void assign(const Node& n, M m) {
    const Node& t = at(kid(n, 0));
    int k = words(t.ty);
    Vals v = value(kid(n, 1), m);
    if (r.stored(kid(n, 0))) {  // a resource's part: Run sets it, a lane at a time (its places found in its slots)
      Vals w(*this, std::max(1, k));
      each(m, [&](int l) {
        for (int i = 0; i < k; i++) w[i] = v[(size_t)i * L + l];
        LaneRun lr(*this, l);
        r.store(kid(n, 0), w.data());
      });
      return;
    }
    if (t.op == LOCAL) {
      each(m, [&](int l) { W* s = slotOf(l, t.a); for (int i = 0; i < k; i++) s[i] = v[(size_t)i * L + l]; });
      return;
    }
    const Node& b = at(kid(t, 0));
    if (isArray(b.ty)) {
      const Array& a = u.arrays[b.ty - ARRAY];
      Vals i = value(kid(t, 1), m);
      each(m, [&](int l) {
        if (i[l] >= a.n) { LaneRun lr(*this, l); r.fail(t, "index %ld of a list of %ld", (long)i[l], (long)a.n); }
        W* s = slotOf(l, b.a) + (size_t)i[l] * words(a.elem);
        for (int w = 0; w < k; w++) s[w] = v[(size_t)w * L + l];
      });
      return;
    }
    Vals i;
    if (t.op != SWIZZLE) i = value(kid(t, 1), m);
    each(m, [&](int l) {
      W c;
      if (t.op == SWIZZLE) c = W(strchr("xyzw", t.s[0]) - "xyzw");
      else {
        c = i[l];
        if (c >= (W)size(b.ty)) {
          LaneRun lr(*this, l);
          r.fail(t, isMat(b.ty) ? "index %ld of a matrix of %ld columns" : "index %ld of a vector of %ld", (long)c, (long)size(b.ty));
        }
      }
      W* dst = slotOf(l, b.a) + (size_t)c * k;
      for (int w = 0; w < k; w++) dst[w] = v[(size_t)w * L + l];
    });
  }
  // fn f for the lanes in m: its arguments' words lane by lane, and its result's into out
  void call(int f, const W* args, M m, W* out) {
    const std::vector<int>& at = r.offsetsOf(f);
    Tmp mem(std::max<size_t>(1, (size_t)at.back() * L));
    Frame me;
    me.fn = &u.fns[f], me.size = at.back(), me.at = &at, me.ret = out, me.w = mem.data();
    int aw = r.argWords(f);
    each(m, [&](int l) { W* s = me.w + (size_t)l * me.size; for (int i = 0; i < aw; i++) s[i] = args[(size_t)i * L + l]; });
    Frame* outer = fr;
    fr = &me;
    block(u.fns[f].body, m);
    fr = outer;
  }
};

// ---- between wika's values and words ----
V opt(V m, const char* k);
template <class Write>
static bool readLeaves(const Unit& u, V v, int t, Why what, Write& write, bool strict = true) {
  if (isAtomic(t)) t = atomicOf(t);  // (its number)
  auto bad = [&](const char* want) {
    if (strict) ERR("@argument %s is %s, got %s", what().c_str(), want, typeName(v));
    return false;
  };
  if (isWide(t)) {  // a u64 or i64 (either kind's, in range), or a number whole and in range
    uint64_t bits;
    if (!wideBits(v, t == I64, &bits))
      return bad(t == U64 ? "a u64 (a whole number from 0 to 2^64 - 1)" : "an i64 (a whole number from -2^63 to 2^63 - 1)");
    write(t, bits);
    return true;
  }
  if (t == F32 || t == F16 || isInt(t)) {
    if (!isNum(v)) return bad(t == F32 || t == F16 ? "a number" : t == U32 ? "a u32" : "an i32");
    double d = num(v);
    if (t == U32 && !(d >= 0 && d <= 4294967295.0 && d == std::floor(d))) return bad("a u32 (a whole number from 0 to 4294967295)");
    if (t == I32 && !(d >= -2147483648.0 && d <= 2147483647.0 && d == std::floor(d))) return bad("an i32 (a whole number from -2147483648 to 2147483647)");
    write(t, t == F32 ? B((float)d) : t == F16 ? roundHalf(B((float)d)) : (W)(int64_t)d);
    return true;
  }
  if (t == BOOL) {
    if (v != TRUE_ && v != FALSE_) return bad("a bool");
    write(t, v == TRUE_);
    return true;
  }
  if (isVec(t)) {
    int k = size(t);
    if (!isVecOf(v, k)) return bad(tyName(u, t));
    const ::Vec* vec = as<::Vec>(v);
    int elem = elemOf(t);
    for (int i = 0; i < k; ++i) {
      W bits = B(vec->c[i]);
      write(elem, elem == F16 ? roundHalf(bits) : bits);
    }
    return true;
  }
  if (isMat(t)) {
    int k = size(t);
    float columns[16];
    if (!matColumns(v, k, columns)) return bad(tyName(u, t));
    for (int i = 0; i < k * k; ++i) write(F32, B(columns[i]));
    return true;
  }
  const Struct& st = u.structs[t - STRUCT];
  for (auto& [name, ft] : st.fields) {
    V f;
    bool method = false;
    if (strict) {
      if (!fieldOf(v, intern(name), &f, &method) || method)
        ERR("@argument %s is a %s, which has a field %s: got %s", what().c_str(), st.name.c_str(), name.c_str(), toStr(v, true).c_str());
    } else f = opt(v, name.c_str());
    if (!readLeaves(u, f, ft, [&] { return what() + "." + name; }, write, strict)) return false;
  }
  return true;
}
void wordsOf(const Unit& u, V v, int t, W* out, Why what) {
  auto write = [&](int type, uint64_t bits) {
    if (isWide(type)) put64(out, bits), out += 2;
    else *out++ = (W)bits;
  };
  readLeaves(u, v, t, what, write);
}
template <class Read>
static V putLeaves(const Unit& u, int t, Read& read) {
  if (isAtomic(t)) t = atomicOf(t);
  if (t == VOID) return NIL;
  if (t == F32 || t == F16) return box((double)F((W)read(t)));
  if (t == U32) return box((double)(W)read(t));
  if (t == I32) return box((double)(int32_t)read(t));
  if (isWide(t)) return newWide(read(t), t == I64);
  if (t == BOOL) return boxb(read(t) != 0);
  if (isVec(t)) {
    float components[4];
    for (int i = 0; i < size(t); ++i) components[i] = F((W)read(elemOf(t)));
    return newVec(components, size(t), isHalfVec(t));
  }
  if (isMat(t)) {
    int k = size(t);
    float columns[16];
    for (int i = 0; i < k * k; ++i) columns[i] = F((W)read(F32));
    return newMat(columns, k);
  }
  const Struct& st = u.structs[t - STRUCT];
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  for (auto& [name, ft] : st.fields) {
    volatile V f = putLeaves(u, ft, read);
    mapPut(m, name, (V)f);
  }
  return box(m);
}
V valueOf(const Unit& u, int t, const W* w) {
  auto read = [&](int type) -> uint64_t {
    if (!isWide(type)) return *w++;
    uint64_t bits = U64of(w);
    w += 2;
    return bits;
  };
  return putLeaves(u, t, read);
}

// A group of workgroup memory (g), each of its resources the zeroed bytes it is (into m, a map, where it lacks them; m
// nil: a new map).
V workgroupOf(const TypeLayout& r, const Group& g, V m) {
  if (m == NIL) m = box(make<Map>());
  volatile V keep = m;
  (void)keep;
  for (const Binding& b : g.bindings) {
    V have;
    bool method = false;
    if (fieldOf(m, intern(b.name), &have, &method) && !method) continue;
    Buf* bytes = newBuf('b', r.sizeB(b.ty));
    mapPut(as<Map>(m), b.name, box(bytes));
  }
  return m;
}
// a call's arguments' words into in (its fn's argWords of them), and its groups into gs, which r reads them from
void argsOf(Run& r, V* a, W* in, std::vector<V>& gs) {
  const Unit& u = r.u;
  const Fn& fn = u.fns.back();
  gs.clear(), r.gs = &gs;
  for (size_t i = 0, at = 0; i < fn.types.size(); at += r.words(fn.types[i]), i++) {
    if (isGroup(fn.types[i]) && u.groups[fn.types[i] - GROUP].workgroup() && (a[i] == NIL || is(a[i], K::Map)))
      a[i] = workgroupOf(r, u.groups[fn.types[i] - GROUP], a[i]);  // workgroup memory: zeroed, where it isn't given
    if (isGroup(fn.types[i])) {  // a group: a map of its resources, read and set where they are
      if (!is(a[i], K::Map)) ERR("@argument argument %s of %s is a %s, a map of its resources, got %s", fn.params[i].c_str(), fn.name.c_str(), tyName(u, fn.types[i]), typeName(a[i]));
      in[at] = (W)gs.size();
      gs.push_back(a[i]);
      continue;
    }
    wordsOf(u, a[i], fn.types[i], in + at, [&] { return "argument " + fn.params[i] + " of " + fn.name; });
  }
}
// a thread's groups for a call (kept: cleared, not freed, from call to call)
static std::vector<V>& callGroups(int i = 0) {
  static TLS std::vector<V>* gs;
  if (!gs) gs = new std::vector<V>[4];
  return gs[i];
}
static V cpuLeaf(int t, uint64_t bits) {
  if (t == BOOL) return boxb(bits != 0);
  if (t == I32) return (V)(int64_t)(int32_t)bits;
  if (t == U32 || isWide(t)) return bits;
  double value = F((W)bits);
  return std::isnan(value) ? 0x7ff8000000000000ull : box(value);
}
static uint64_t gpuLeaf(int t, V v, bool rawResult = false) {
  if (rawResult && t == F32) return (W)v;
  return isWide(t) ? v : t == BOOL ? W(v == TRUE_) : isInt(t) ? W(v) : B((float)num(v));
}
static V* cpuUniform(const Unit& u, V value, int type, V* out, bool rawFloat = false) {
  auto write = [&](int t, uint64_t bits) { *out++ = cpuLeaf(rawFloat && t == F32 ? U32 : t, bits); };
  if (is(value, K::Buf)) {
    const Buf* bytes = as<Buf>(value);
    TypeLayout layout{u};
    if (bytes->gone || bytes->et == 'd' || (uint64_t)bytes->n * bufElem(bytes->et) < (uint64_t)layout.sizeB(type)) return nullptr;
    W words[2 * MAX_CPU_LEAVES];
    layout.bytes(type, bytes->p, words, true);
    const W* in = words;
    cpuLeaves(u, type, [&](int t) {
      write(t, isWide(t) ? U64of(in) : in[0]);
      in += isWide(t) ? 2 : 1;
      return true;
    });
    return out;
  }
  return readLeaves(u, value, type, [] { return std::string{}; }, write, false) ? out : nullptr;
}
static void divergentMeeting(const Unit& u, int at);
struct CpuDispatchMeetings {
  const Unit& unit;
  std::vector<MeetingLane> lanes;
  MeetingResults met;
  std::vector<int> nodes;
  const V* fragmentDiscarded = nullptr;
  uint64_t inactive = 0;
  bool quiet = false;
  bool fragmentMuted(int lane) const {
    return fragmentDiscarded && (quiet || ((inactive >> lane) & 1) || fragmentDiscarded[lane]);
  }
  struct Failure {
    int node = -1, function = -1;
    uint32_t index = 0, length = 0;
    V invalidElement = ABSENT;
    TextureBounds texture = TextureBounds::None;
    void raise(const Unit& u) const {
      if (node < 0) return;
      if (function < 0) divergentMeeting(u, node);
      else {
        const Node& at = u.nodes[node];
        if (texture != TextureBounds::None)
          Run::indexFail(u.fns[function], at, textureBoundsMessage(texture), index, length);
        const Node& base = u.nodes[u.kid(at, 0)];
        if (invalidElement != ABSENT) {
          auto ignore = [](int, uint64_t) {};
          readLeaves(u, invalidElement, at.ty, [&] { return Run{u}.what(base) + "[i]"; }, ignore);
          return;
        }
        bool resource = base.op == FIELD && isGroup(u.nodes[u.kid(base, 0)].ty);
        const char* fmt = resource ? "index %ld of a storage list of %ld"
                        : isVec(base.ty) ? "index %ld of a vector of %ld"
                        : isMat(base.ty) ? "index %ld of a matrix of %ld columns"
                        : base.ty == TABLE ? "index %ld of a list of %ld (a gpu var's)" : "index %ld of a list of %ld";
        Run::indexFail(u.fns[function], at, fmt, index, length);
      }
    }
  } failure;
};
struct CpuOrderedFault {
  // The compiled phase can test this word directly before committing writes.
  uint64_t order = UINT64_MAX;
  CpuDispatchMeetings::Failure failure;
};
static V* cpuReadGroup(const Unit& u, V group, int type, V* out, bool effects = false) {
  if (!is(group, K::Map)) return nullptr;
  bool ok = cpuReadBindings(u, type, [&](int, const Binding& b, const CpuPackedLayout& layout) {
    V value = opt(group, b.name.c_str());
    // A direct shader's writes can alias a uniform through bytes or a shared Wika map.
    if (b.space == UNIFORM && !effects) {
      out = cpuUniform(u, value, b.ty, out);
      return out != nullptr;
    }
    if (cpuImageBinding(b) || cpuSamplerBinding(b)) {
      if (!is(value, K::Map)) return false;
      *out++ = value;
      return true;
    }
    if (cpuTableBinding(b)) {
      if (!is(value, K::List)) return false;
      *out++ = value;
      return true;
    }
    bool array = isArray(b.ty);
    if (is(value, K::Buf)) {
      const Buf* buf = as<Buf>(value);
      if (buf->gone || buf->et == 'd' || ((uintptr_t)buf->p & 3)) return false;
      if (b.written && (buf->frozenView || (buf->typed & FROZEN))) return false;
      uint64_t bytes = (uint64_t)buf->n * bufElem(buf->et);
      if (!array && bytes < (uint64_t)byteSize(u, b.ty)) return false;
      uint64_t count = array ? bytes / layout.stride : 1;
      if (count > UINT32_MAX) return false;
      *out++ = (V)(uintptr_t)buf->p;
      *out++ = count;
      return true;
    }
    if (array ? !is(value, K::List) : value == NIL) return false;
    uint64_t count = array ? as<List>(value)->size() : 1;
    if (count > UINT32_MAX) return false;
    *out++ = effects && !array ? group : value;
    *out++ = CPU_STORAGE_BOXED | count;
    return true;
  }, effects);
  return ok ? out : nullptr;
}
static V* cpuArguments(const Unit& u, V* args, V* out, const CpuEntries& cpu) {
  const Fn& fn = u.fns.back();
  auto write = [&](int t, uint64_t bits) { *out++ = cpuLeaf(cpu.rawArguments && t == F32 ? U32 : t, bits); };
  for (size_t i = 0; i < fn.types.size(); ++i) {
    int type = fn.types[i];
    if (isGroup(type)) {
      const Group& group = u.groups[type - GROUP];
      if (group.workgroup() && (args[i] == NIL || is(args[i], K::Map)))
        args[i] = workgroupOf(TypeLayout{u}, group, args[i]);
      out = cpuReadGroup(u, args[i], type, out, cpu.effects);
      if (!out) return nullptr;
    } else readLeaves(u, args[i], type, [&] { return "argument " + fn.params[i] + " of " + fn.name; }, write);
  }
  return out;
}
static V cpuResult(const Unit& u, const V*& values, bool rawResult) {
  auto read = [&](int t) { return gpuLeaf(t, *values++, rawResult); };
  return putLeaves(u, u.fns.back().result, read);
}
// gpu@call(sym, [args]), and gpu@callN(sym, a, b, ...) for a gpu fn of N parameters (no list to make: a call mallocs
// nothing of its own)
V gpuCall(V sym, V* args) {
  CpuEntries cpu;
  std::shared_ptr<const Unit> p = gpuUnitOf((int)num(sym), &cpu);
  if (!p) ERR("@gpu %s has no translation: the program's gpu fns failed to compile", symName((int)num(sym)).c_str());
  const Unit& u = *p;
  const Fn& fn = u.fns.back();
  if (cpu.call && (!cpu.effects || !vm->txn) && (!WASM || !__atomic_load_n(&vm->poll, __ATOMIC_RELAXED))) {
    V values[MAX_CPU_LEAVES]{}, result[MAX_CPU_LEAVES], discarded = 0;
    if (cpuArguments(u, args, values, cpu)) {
      bool expanded = cpuExpanded(u, fn);
      V frame[8] = {(V)(uintptr_t)values, (V)(uintptr_t)result, 1, (V)(uintptr_t)&discarded, 0, (V)(uintptr_t)&u};
      V value;
      if (cpu.effects) {
        CpuDispatchMeetings ctx{u};
        if (fn.stage == GPU_FRAGMENT) ctx.fragmentDiscarded = &discarded;
        frame[6] = (V)(uintptr_t)&ctx;
        value = vmEnter(cpu.call, frame);
        ctx.failure.raise(u);
      } else value = vmEnter(cpu.call, expanded ? frame : values);
      if (value != ABSENT) {
        const V* out = result;
        return discarded || value == END ? NIL : expanded ? cpuResult(u, out, cpu.rawResult) : value;
      }
    }
  }
  scratchReset();
  Run r{u};
  Tmp in(std::max(1, fn.argWords));
  argsOf(r, args, in.data(), callGroups());
  Tmp out(std::max(1, r.words(fn.result)));
  r.call((int)u.fns.size() - 1, in.data(), out.data());
  return fn.result == VOID || r.discarded ? NIL : valueOf(u, fn.result, out.data());  // (a discarded fragment: nil)
}
V n_gpuCall(V sym, V args) { return gpuCall(sym, as<List>(args)->v().data()); }
// wika --evidence f (compile.cpp's evidenceCall): the outer call of f, not the one it makes of itself
thread_local bool evidenceInside;
V n_evidenceIn() { return evidenceInside ? FALSE_ : (evidenceInside = true, TRUE_); }
V n_evidence(V sym, V r64, V args) {  // f's result, and its f32 translation's on the same arguments
  evidenceInside = false;
  V r32 = gpuCall(sym, as<List>(args)->v().data());
  if (isNum(r64) && isNum(r32)) profileEvidence(num(r64), num(r32));
  return evidenceAs == 1 ? r32 : r64;
}
V n_gpuCall0(V s) { return gpuCall(s, nullptr); }
V n_gpuCall1(V s, V a) { V v[] = {a}; return gpuCall(s, v); }
V n_gpuCall2(V s, V a, V b) { V v[] = {a, b}; return gpuCall(s, v); }
V n_gpuCall3(V s, V a, V b, V c) { V v[] = {a, b, c}; return gpuCall(s, v); }
V n_gpuCall4(V s, V a, V b, V c, V d) { V v[] = {a, b, c, d}; return gpuCall(s, v); }
V n_gpuCall5(V s, V a, V b, V c, V d, V e) { V v[] = {a, b, c, d, e}; return gpuCall(s, v); }
#if !__x86_64__
V n_gpuCall6(V s, V a, V b, V c, V d, V e, V f) { V v[] = {a, b, c, d, e, f}; return gpuCall(s, v); }
V n_gpuCall7(V s, V a, V b, V c, V d, V e, V f, V g) { V v[] = {a, b, c, d, e, f, g}; return gpuCall(s, v); }
#endif

// A quad of 4 pixels, (x, y) (x+1, y) (x, y+1) (x+1, y+1), running f (u.fns.back()) as a GPU runs a fragment: its
// derivatives (math.dpdx, ...) are the differences between them. Each lane runs alone, again and again, each run up to
// the first derivative not yet known, which the 4 lanes' arguments to it then give, until a run knows all of them; WGSL
// calls derivatives only in uniform control flow, so every lane calls the same ones in the same order. The last run
// (all known) sets storage. A lane not live (a pixel outside the triangle) runs as a helper throughout: its
// neighbours' derivatives read it, and it sets nothing.
struct Lane {
  const W* in = nullptr;                // its arguments' words
  const std::vector<V>* gs = nullptr;  // the groups (maps) its group words index
  bool live = true;
  W* out = nullptr;                     // its result's words (as many as the result's, and 1 at least)
  bool ran = false;                     // it ran to a result: live, and didn't discard
  uint64_t cost = 0;                    // profiling: the nodes its last run ran
};
static bool traceQuad(const Unit& u, FnRef<bool(const QuadResults&, QuadTrace*, bool)> run) {
  const Fn& fn = u.fns.back();
  struct Quad { QuadResults known; QuadTrace traces[4]; };  // (a thread's, kept: cleared, not freed)
  static TLS Quad* q;
  if (!q) q = new Quad;
  QuadResults& known = q->known;
  QuadTrace* traces = q->traces;
  known.clear();
  auto where = [&](int x) { return fn.file + ":" + std::to_string(u.nodes[x].line); };
  for (bool last = false;; ) {
    for (int l = 0; l < 4; ++l) traces[l].clear();
    if (!run(known, traces, last)) return false;
    if (last) return true;
    size_t i = known.size(), most = 0;
    for (int l = 0; l < 4; l++) most = std::max(most, traces[l].nodes.size());
    for (int l = 1; l < 4; l++)  // the lanes agree on the derivatives they've called so far (those known exactly)
      for (size_t j = 0; j <= i && j < most; j++) {
        int a = j < traces[0].nodes.size() ? traces[0].nodes[j] : -1, b = j < traces[l].nodes.size() ? traces[l].nodes[j] : -1;
        if (a != b) {
          int x = a >= 0 ? a : b;
          ERR("@gpu %s: the derivative at %s runs in some of a quad's pixels and not others (WGSL calls derivatives only in uniform control flow)", fn.name.c_str(), where(x).c_str());
        }
      }
    if (most <= i) { last = true; continue; }  // every derivative this run called was known: once more, for real
    const Node& n = u.nodes[traces[0].nodes[i]];
    int k = traces[0].argN(i), op = n.a, how = n.b;
    auto d = [&](int l, int c, bool y) {  // dpdx or dpdy of component c at lane l
      int a = y ? (how == 2 ? 0 : l & 1) : (how == 2 ? 0 : l & 2), b = y ? a + 2 : a + 1;
      return F(traces[b].args(i)[c]) - F(traces[a].args(i)[c]);
    };
    bool lod = implicitLod(op);
    int each = lod ? 2 * k : k;  // each lane's words: a texture's sample's, uv's change across, then down (fine)
    if (lod) how = 1;
    known.at.push_back({known.w.size(), each});
    for (int l = 0; l < 4; l++) {
      if (lod) {
        for (int c = 0; c < k; c++) known.w.push_back(B(d(l, c, false)));
        for (int c = 0; c < k; c++) known.w.push_back(B(d(l, c, true)));
        continue;
      }
      for (int c = 0; c < k; c++)
        known.w.push_back(B(op == B_DPDX ? d(l, c, false) : op == B_DPDY ? d(l, c, true) : std::fabs(d(l, c, false)) + std::fabs(d(l, c, true))));
    }
  }
}
void quad(const Unit& u, std::array<Lane, 4>& lanes) {
  const Fn& fn = u.fns.back();
  traceQuad(u, [&](const QuadResults& known, QuadTrace* traces, bool last) {
    for (int l = 0; l < 4; ++l) {
      Run r{u};
      r.gs = lanes[l].gs;
      r.lane = l, r.trace = &traces[l], r.known = &known, r.quiet = !last, r.helper = !lanes[l].live;
      memset(lanes[l].out, 0, 4 * std::max(1, r.words(fn.result)));
      r.call((int)u.fns.size() - 1, lanes[l].in, lanes[l].out);
      lanes[l].ran = last && !r.helper;
    }
    return true;
  });
}
bool derivatives(const Unit& u) {  // whether any of its fns takes a derivative (then its fragments run in quads)
  for (const Node& n : u.nodes)
    if (n.op == BUILTIN && (isDerivative(n.a) || implicitLod(n.a))) return true;
  return false;
}
struct CpuQuadTrace { const QuadResults& known; QuadTrace* traces; };
static bool enterCpuQuad(const Unit& u, void* code, V* frame, bool trace, bool effects = false, uint64_t inactive = 0) {
  std::optional<CpuDispatchMeetings> effectsCtx;
  if (effects) {
    effectsCtx.emplace(u);
    effectsCtx->fragmentDiscarded = (const V*)(uintptr_t)frame[3];
    effectsCtx->inactive = inactive;
    frame[6] = (V)(uintptr_t)&*effectsCtx;
  }
  auto enter = [&] {
    V result = vmEnter(code, frame);
    if (effectsCtx) effectsCtx->failure.raise(u);
    return result != ABSENT;
  };
  if (!trace) return enter();
  return traceQuad(u, [&](const QuadResults& known, QuadTrace* traces, bool last) {
    CpuQuadTrace context{known, traces};
    frame[4] = (V)(uintptr_t)&context;
    std::fill_n((V*)(uintptr_t)frame[3], 4, 0);
    if (effectsCtx) effectsCtx->quiet = !last;
    return enter();
  });
}

// gpuQuad(f, [args, args, args, args]): the gpu fn f run on a quad of 4 pixels (quad above), each given its arguments.
// Its results, each nil where that pixel discarded.
V n_gpuQuad(V f, V lanes) {
  if (!is(f, K::Fn)) ERR("@argument gpuQuad(f, lanes): f is a gpu fn, got %s", typeName(f));
  CpuEntries cpu;
  std::shared_ptr<const Unit> p = gpuUnitOf(as<::Fn>(f)->name, &cpu);
  if (!p) ERR("@argument gpuQuad(): %s is not a gpu fn", symName(as<::Fn>(f)->name).c_str());
  const Unit& u = *p;
  const Fn& fn = u.fns.back();
  if (!is(lanes, K::List) || as<List>(lanes)->size() != 4)
    ERR("@argument gpuQuad(f, lanes): lanes is a list of 4 pixels' arguments, each a list, got %s", typeName(lanes));
  for (V a : as<List>(lanes)->v())
    if (!is(a, K::List) || as<List>(a)->size() != fn.types.size())
      ERR("@argument gpuQuad(): each lane is a list of %s's %ld arguments, got %s", fn.name.c_str(), (long)fn.types.size(), toStr(a, true).c_str());
  if (cpu.call && fn.stage && (!cpu.effects || !vm->txn) && (!WASM || !__atomic_load_n(&vm->poll, __ATOMIC_RELAXED))) {
    V values[4 * MAX_CPU_LEAVES], result[4 * MAX_CPU_LEAVES], discarded[4]{};
    V* in = values;
    for (V a : as<List>(lanes)->v()) {
      in = cpuArguments(u, as<List>(a)->v().data(), in, cpu);
      if (!in) break;
    }
    V frame[8] = {(V)(uintptr_t)values, (V)(uintptr_t)result, 4, (V)(uintptr_t)discarded, 0, (V)(uintptr_t)&u};
    if (in && enterCpuQuad(u, cpu.call, frame, derivatives(u), cpu.effects)) {
      List* results = make<List>();
      volatile V keep = box(results);
      const V* out = result;
      for (int i = 0; i < 4; ++i) {
        if (discarded[i]) {
          cpuLeaves(u, fn.result, [&](int) { ++out; return true; });
          results->v().push_back(NIL);
        } else results->v().push_back(cpuResult(u, out, cpu.rawResult));
      }
      return keep;
    }
  }
  scratchReset();
  std::array<Lane, 4> ls;
  int iw = std::max(1, fn.argWords), ow = std::max(1, TypeLayout{u}.words(fn.result));
  Tmp in((size_t)4 * iw), out((size_t)4 * ow);
  for (int l = 0; l < 4; l++) {
    Run r{u};
    argsOf(r, as<List>(as<List>(lanes)->v()[l])->v().data(), in.data() + l * iw, callGroups(l));
    ls[l].in = in.data() + l * iw, ls[l].out = out.data() + l * ow, ls[l].gs = &callGroups(l);
  }
  quad(u, ls);
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (int i = 0; i < 4; ++i)
    l->v().push_back(fn.result != VOID && ls[i].ran ? valueOf(u, fn.result, ls[i].out) : NIL);
  return box(l);
}

// ---- gpuDraw: a draw on the CPU, rasterized as a GPU rasterizes it ----
// The vertex fn runs for each vertex; each triangle is clipped to 0 <= z <= w, snapped to 1/256 of a pixel, and covers
// the pixels whose centers it holds (an edge's, by the top-left rule); each pixel's varyings are interpolated
// perspective-correct (linear<T> linearly, flat<T> and whole numbers from the first vertex), and the fragment fn runs on
// it, in quads of 4 pixels if it takes derivatives. Depth (with depth: true, nearer wins) and source-over blending
// follow; each target keeps its format's bytes, as a texture would.
V opt(V m, const char* k) {
  V v;
  bool method = false;
  int sym = symFind(k);
  if (sym >= 0) return fieldOf(m, sym, &v, &method) && !method ? v : NIL;
  // Runtime option lookups must leave the compiler's symbol numbering unchanged.
  if (is(m, K::Map))
    for (const auto& [key, value] : as<Map>(m)->e)
      if (is(key, K::Str) && as<Str>(key)->sv() == k) return value;
  return NIL;
}
uint16_t halfOf(float f) {  // an f32 as a float16, rounded to nearest even
  uint32_t x;
  memcpy(&x, &f, 4);
  uint32_t sign = (x >> 16) & 0x8000, m = x & 0x7fffff;
  int fe = (x >> 23) & 0xff, e = fe - 127 + 15;
  if (fe == 0xff) return sign | 0x7c00 | (m ? 0x200 : 0);
  if (e >= 31) return sign | 0x7c00;
  if (e <= 0) {
    if (e < -10) return sign;
    m |= 0x800000;
    int shift = 14 - e;
    uint32_t h = m >> shift, rem = m & ((1u << shift) - 1), half = 1u << (shift - 1);
    if (rem > half || (rem == half && (h & 1))) h++;
    return sign | h;
  }
  uint32_t h = ((uint32_t)e << 10) | (m >> 13), rem = m & 0x1fff;
  if (rem > 0x1000 || (rem == 0x1000 && (h & 1))) h++;
  return sign | h;
}
uint8_t unorm8(float v) { return v != v ? 0 : (uint8_t)std::lround(std::fmin(std::fmax(v, 0.0f), 1.0f) * 255.0f); }
uint8_t srgb8(float v) {  // linear to an sRGB byte
  v = v != v ? 0 : std::fmin(std::fmax(v, 0.0f), 1.0f);
  return unorm8(v <= 0.0031308f ? v * 12.92f : (float)(1.055 * std::pow((double)v, 1 / 2.4) - 0.055));
}
void encode(int fmt, const float* v, uint8_t* p) {  // a texel of fmt, from its channels (r, g, b, a)
  switch (fmt) {
    case RGBA8: for (int i = 0; i < 4; i++) p[i] = unorm8(v[i]); break;
    case BGRA8: p[0] = unorm8(v[2]), p[1] = unorm8(v[1]), p[2] = unorm8(v[0]), p[3] = unorm8(v[3]); break;
    case RGBA8_SRGB: for (int i = 0; i < 3; i++) p[i] = srgb8(v[i]); p[3] = unorm8(v[3]); break;
    case BGRA8_SRGB: p[0] = srgb8(v[2]), p[1] = srgb8(v[1]), p[2] = srgb8(v[0]), p[3] = unorm8(v[3]); break;
    case R8: p[0] = unorm8(v[0]); break;
    case RG8: p[0] = unorm8(v[0]), p[1] = unorm8(v[1]); break;
    case RGBA16F: case R16F: case RG16F: {
      int n = fmt == RGBA16F ? 4 : fmt == RG16F ? 2 : 1;
      for (int i = 0; i < n; i++) { uint16_t h = halfOf(v[i]); memcpy(p + 2 * i, &h, 2); }
      break;
    }
    default: memcpy(p, v, 4 * (fmt == RGBA32F ? 4 : fmt == RG32F ? 2 : 1));
  }
}
struct Target { int fmt, texel; std::vector<uint8_t> bytes; };
struct Vert { float clip[4]; W* w; };  // a vertex: its position, and its result's words (the draw's scratch)

struct CpuDrawBatch {
  struct Input { int type, word; V uniform = 0; };
  void* code = nullptr, *rawCode = nullptr;
  bool used = false, usedRaw = false, effects = false, rawArguments = false, rawResult = false;
  std::vector<Input> inputTypes;
  std::vector<int> outputTypes;
  std::vector<V> inputs, outputs;

  void setup(const Unit& u, const CpuEntries& cpu, int lanes, const std::vector<W>& layout,
             const std::vector<int>& offsets, const std::vector<V>& groups) {
    code = cpu.call, used = false, effects = cpu.effects, rawResult = cpu.rawResult;
    rawCode = cpu.rawCall, usedRaw = false, rawArguments = cpu.rawArguments;
    if (!code && !rawCode) return;
    inputTypes.clear(), outputTypes.clear();
    const Fn& fn = u.fns.back();
    for (size_t i = 0; i < fn.types.size(); ++i) {
      int type = fn.types[i], word = offsets[i];
      if (isGroup(type)) {
        const auto& bindings = u.groups[type - GROUP].bindings;
        if (std::none_of(bindings.begin(), bindings.end(), [](const Binding& b) { return b.used; })) continue;
        V values[MAX_CPU_LEAVES];
        V* end = cpuReadGroup(u, groups[layout[word]], type, values, effects);
        if (!end) { code = rawCode = nullptr; return; }
        for (V* v = values; v < end; ++v) inputTypes.push_back({VOID, -1, *v});
      } else cpuLeaves(u, type, [&](int leaf) {
        inputTypes.push_back({leaf, word});
        word += isWide(leaf) ? 2 : 1;
        return true;
      });
    }
    cpuLeaves(u, fn.result, [&](int ty) { outputTypes.push_back(ty); return true; });
    inputs.resize(lanes * inputTypes.size()), outputs.resize(lanes * outputTypes.size());
  }

  bool runEntry(const Unit& u, const W* in, int iw, int lanes, W* out, int ow, Gang::M& gone,
                bool trace, uint64_t inactive, void* entry, bool rawInput, bool rawOutput) {
    V* dst = inputs.data();
    for (int lane = 0; lane < lanes; ++lane) {
      const W* src = in + (size_t)lane * iw;
      for (const Input& input : inputTypes)
        *dst++ = input.word < 0 ? input.uniform : cpuLeaf(rawInput && input.type == F32 ? U32 : input.type,
                                                         isWide(input.type) ? U64of(src + input.word) : src[input.word]);
    }
    V discarded[64]{};
    V frame[8] = {(V)(uintptr_t)inputs.data(), (V)(uintptr_t)outputs.data(), (V)lanes, (V)(uintptr_t)discarded, 0, (V)(uintptr_t)&u};
    if (!enterCpuQuad(u, entry, frame, trace, effects, inactive)) return false;
    const V* src = outputs.data();
    Gang::M rejected = 0;
    for (int lane = 0; lane < lanes; ++lane) {
      if (discarded[lane]) {
        rejected |= Gang::M(1) << lane;
        src += outputTypes.size();
        continue;
      }
      W* words = out + (size_t)lane * ow;
      for (int t : outputTypes) {
        V v = *src++;
        // A float target can expose a NaN's payload as bytes.
        if (!effects && ((!rawOutput && t == F32) || t == F16) && std::isnan(num(v))) return false;
        uint64_t bits = gpuLeaf(t, v, rawOutput);
        if (isWide(t)) put64(words, bits), words += 2;
        else *words++ = (W)bits;
      }
    }
    gone |= rejected;
    return true;
  }

  bool run(const Unit& u, const W* in, int iw, int lanes, W* out, int ow, Gang::M& gone, bool trace = false, uint64_t inactive = 0) {
    if (WASM && vm->poll) return false;
    if (code && runEntry(u, in, iw, lanes, out, ow, gone, trace, inactive, code, rawArguments, rawResult)) return used = true;
    if (rawCode && runEntry(u, in, iw, lanes, out, ow, gone, trace, inactive, rawCode, true, true)) return used = usedRaw = true;
    return false;
  }
};

// a draw's setup, a thread's: kept from draw to draw (cleared, not freed)
// a profiled unit's report (gpuDraw's and gpuDispatch's profile: true): {name, file, line, invocations, nodes, laneFill,
// gathers, byLane, lines: [{file, line, nodes, laneFill, ...}], loops: [{file, line, runs, trips}], atomics: [...]}. nodes
// counts each lane a node ran for (the work); laneFill, of the lanes its gangs had, those it ran for
static V detailReport(const GpuDetail& d) {
  const Unit& u = *d.u;
  std::vector<int> fileOf(u.nodes.size(), -1);  // each node's fn's file (an index into u.fns)
  for (size_t f = 0; f < u.fns.size(); f++) {
    if (u.fns[f].body < 0) continue;
    std::vector<int> todo{u.fns[f].body};
    while (!todo.empty()) {
      int x = todo.back();
      todo.pop_back();
      if (x < 0 || x >= (int)u.nodes.size() || fileOf[x] >= 0) continue;
      fileOf[x] = (int)f;
      for (int i = 0; i < u.nodes[x].nk; i++) todo.push_back(u.kid(u.nodes[x], i));
    }
  }
  const Fn& top = u.fns.back();
  auto fileName = [&](int x) { return fileOf[x] >= 0 ? u.fns[fileOf[x]].file : top.file; };
  struct Line { uint64_t evals = 0, slots = 0, live = 0, gathers = 0, byLane = 0, atomics = 0, conflicts = 0; };
  std::map<std::pair<std::string, int>, Line> lines;
  Line all;
  for (size_t x = 0; x < u.nodes.size(); x++) {
    if (!d.evals[x] && !d.byLane[x]) continue;
    Line& l = lines[{fileName((int)x), u.nodes[x].line}];
    for (Line* t : {&l, &all})
      t->evals += d.evals[x], t->slots += d.slots[x], t->live += d.live[x], t->gathers += d.gathers[x], t->byLane += d.byLane[x],
          t->atomics += d.atomics[x], t->conflicts += d.conflicts[x];
  }
  Map* m = make<Map>();
  volatile V keep[4] = {box(m)};
  (void)keep;
  auto put = [](Map* to, const char* k, double v) { mapPut(to, k, box(v)); };
  auto fill = [](const Line& l) { return l.slots ? (double)l.live / (double)l.slots : 1.0; };
  mapPut(m, "name", box(newStr(top.name))), mapPut(m, "file", box(newStr(top.file))), put(m, "line", top.line);
  put(m, "invocations", (double)d.invocations), put(m, "nodes", (double)all.live), put(m, "laneFill", fill(all));
  put(m, "gathers", (double)all.gathers), put(m, "byLane", (double)all.byLane);
  if (d.helpers) put(m, "helpers", (double)d.helpers), put(m, "helperNodes", (double)d.helperNodes);
  if (all.atomics) put(m, "atomics", (double)all.atomics), put(m, "conflicts", (double)all.conflicts);
  std::vector<std::pair<std::pair<std::string, int>, Line>> byWork(lines.begin(), lines.end());
  std::stable_sort(byWork.begin(), byWork.end(), [](auto& a, auto& b) { return a.second.live > b.second.live; });
  List* ls = make<List>();
  keep[1] = box(ls);
  mapPut(m, "lines", box(ls));
  for (auto& [at, l] : byWork) {
    Map* e = make<Map>();
    keep[2] = box(e);
    ls->v().push_back(box(e));
    mapPut(e, "file", box(newStr(at.first))), put(e, "line", at.second), put(e, "nodes", (double)l.live), put(e, "laneFill", fill(l));
    if (l.gathers) put(e, "gathers", (double)l.gathers);
    if (l.byLane) put(e, "byLane", (double)l.byLane);
    if (l.atomics) put(e, "atomics", (double)l.atomics), put(e, "conflicts", (double)l.conflicts);
  }
  List* loops = make<List>();
  keep[1] = box(loops);
  mapPut(m, "loops", box(loops));
  for (size_t x = 0; x < u.nodes.size(); x++) {
    uint64_t runs = 0;
    for (uint64_t n : d.trips[x]) runs += n;
    if (!runs) continue;
    Map* e = make<Map>();
    keep[2] = box(e);
    loops->v().push_back(box(e));
    mapPut(e, "file", box(newStr(fileName((int)x)))), put(e, "line", u.nodes[x].line), put(e, "runs", (double)runs);
    Map* h = make<Map>();
    keep[3] = box(h);
    mapPut(e, "trips", box(h));  // {"0": runs that didn't iterate, "1": once, "2": 2-3 times, "4": 4-7, ...}
    for (int b = 0; b < 18; b++)
      if (d.trips[x][b]) mapPut(h, std::to_string(b == 0 ? 0 : 1ull << (b - 1)).c_str(), box((double)d.trips[x][b]));
  }
  return box(m);
}
// a profiled call's units (profile: true), as it starts: counted by its Runs and Gangs until it ends
struct DetailScope {
  GpuDetail* was[2];
  DetailScope(GpuDetail* a, GpuDetail* b) { was[0] = detailNow[0], was[1] = detailNow[1], detailNow[0] = a, detailNow[1] = b; }
  ~DetailScope() { detailNow[0] = was[0], detailNow[1] = was[1]; }
};

struct DrawKeep {
  std::vector<Target> targets;
  std::vector<float> depth;
  std::vector<W> vin, fin;
  std::vector<int> vat, fat, mode, colorAt, colorTy;
  std::vector<V> vgs, fgs;  // the vertex fn's groups, the fragment fn's
  CpuDrawBatch vertexCpu, fragmentCpu;
};
V n_gpuDraw(V o) {
  if (!is(o, K::Map)) ERR("@argument gpuDraw(o): o is a map ({vertex, fragment, count, width, height, ...}), got %s", typeName(o));
  auto whole = [&](const char* k, double d, double lo, double hi) {
    V v = opt(o, k);
    if (v == NIL) return d;
    if (!isNum(v) || num(v) != std::floor(num(v)) || num(v) < lo || num(v) > hi) ERR("@argument gpuDraw(): %s is a whole number from %g to %g, got %s", k, lo, hi, toStr(v, true).c_str());
    return num(v);
  };
  auto flag = [&](const char* k) { return opt(o, k) == TRUE_; };
  int lanes = (int)whole("lanes", 64, 1, 64);  // how many vertices (or fragments) run at once, as a gang
  // what it draws into: a new picture (width, height, targets: formats, clear: 0xRRGGBB), or into: an earlier one's
  int W_ = 0, H_ = 0;
  static TLS DrawKeep* keepOf;
  if (!keepOf) keepOf = new DrawKeep;
  DrawKeep& keep = *keepOf;
  size_t nt = 0;  // the targets (keep's first nt)
  auto add = [&]() -> Target& {
    if (nt == keep.targets.size()) keep.targets.emplace_back();
    Target& t = keep.targets[nt++];
    t.fmt = -1, t.texel = 0;
    return t;
  };
  std::vector<float>& depth = keep.depth;
  V into = opt(o, "into");
  if (into != NIL) {
    if (!is(into, K::Map)) ERR("@argument gpuDraw(): into is what an earlier gpuDraw returned, got %s", typeName(into));
    V cs = opt(into, "colors"), d = opt(into, "depth");
    if (!is(cs, K::List) || !as<List>(cs)->size()) ERR("@argument gpuDraw(): into has colors, a list of images");
    for (V im : as<List>(cs)->v()) {
      V wv = opt(im, "width"), hv = opt(im, "height"), fv = opt(im, "format"), lv = opt(im, "levels");
      if (!isNum(wv) || !isNum(hv) || !is(lv, K::List) || !as<List>(lv)->size()) ERR("@argument gpuDraw(): into's colors are images ({width, height, format, levels})");
      if (!W_) W_ = (int)num(wv), H_ = (int)num(hv);
      if ((int)num(wv) != W_ || (int)num(hv) != H_) ERR("@argument gpuDraw(): into's colors are all one size");
      Target& t = add();
      std::string_view f = is(fv, K::Str) ? as<Str>(fv)->sv() : std::string_view();
      for (int i = 0; i < DEPTH32F; i++) if (f == FORMATS[i].name) t.fmt = i, t.texel = FORMATS[i].bytes;
      if (t.fmt < 0) ERR("@argument gpuDraw(): into's color format %.*s isn't one a draw writes", (int)f.size(), f.data());
      V b = as<List>(lv)->v()[0];
      size_t want = (size_t)W_ * H_ * t.texel;
      if (!is(b, K::Buf) || bufLive(b)->n * bufElem(bufLive(b)->et) < want) ERR("@argument gpuDraw(): into's %.*s image is %ld bytes", (int)f.size(), f.data(), (long)want);
      t.bytes.assign(bufLive(b)->p, bufLive(b)->p + want);
    }
    depth.assign((size_t)W_ * H_, 1.0f);
    if (d != NIL) {
      if (!is(d, K::Buf) || bufLive(d)->et != 'f' || bufLive(d)->n < depth.size()) ERR("@argument gpuDraw(): into's depth is an f32s of its pixels");
      memcpy(depth.data(), bufLive(d)->p, 4 * depth.size());
    }
  } else {
    W_ = (int)whole("width", 0, 1, 16384), H_ = (int)whole("height", 0, 1, 16384);
    if (!W_ || !H_) ERR("@argument gpuDraw(): width and height are the picture's size, or into: an earlier draw's");
    V ts = opt(o, "targets");
    if (ts != NIL && !is(ts, K::List)) ERR("@argument gpuDraw(): targets is a list of formats ([\"rgba8unorm\", ...]), got %s", typeName(ts));
    size_t nf = ts == NIL ? 1 : as<List>(ts)->size();
    double rgb = whole("clear", 0, 0, 0xffffff);
    int c = (int)rgb;
    float clear[4] = {((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, 1};
    for (size_t k = 0; k < nf; k++) {
      V fv = ts == NIL ? NIL : as<List>(ts)->v()[k];
      std::string_view f = ts == NIL ? "rgba8unorm" : is(fv, K::Str) ? as<Str>(fv)->sv() : "?";
      Target& t = add();
      for (int i = 0; i < DEPTH32F; i++) if (f == FORMATS[i].name) t.fmt = i, t.texel = FORMATS[i].bytes;
      if (t.fmt < 0) ERR("@argument gpuDraw(): a target's format is rgba8unorm, rgba8unorm-srgb, bgra8unorm, r8unorm, rgba16float, r32float, ..., got %.*s", (int)f.size(), f.data());
      t.bytes.resize((size_t)W_ * H_ * t.texel);
      if (t.fmt != R32U)  // (a u32 target clears to 0)
        for (size_t i = 0; i < (size_t)W_ * H_; i++) encode(t.fmt, clear, t.bytes.data() + i * t.texel);
      else memset(t.bytes.data(), 0, t.bytes.size());
    }
    depth.assign((size_t)W_ * H_, 1.0f);
  }
  std::span<Target> targets(keep.targets.data(), nt);

  auto result = [&]() -> V {
    // ---- {width, height, colors: [images], depth: f32s}
    Map* m = make<Map>();
    volatile V keep[3] = {box(m)};
    (void)keep;
    List* cs = make<List>();
    keep[1] = box(cs);
    mapPut(m, "width", box((double)W_)), mapPut(m, "height", box((double)H_)), mapPut(m, "colors", box(cs));
    for (auto& t : targets) {
      Map* im = make<Map>();
      keep[2] = box(im);
      cs->v().push_back(box(im));
      List* lv = make<List>();
      mapPut(im, "width", box((double)W_)), mapPut(im, "height", box((double)H_)), mapPut(im, "format", box(newStr(FORMATS[t.fmt].name))), mapPut(im, "levels", box(lv));
      Buf* b = newBuf('b', t.bytes.size());
      lv->v().push_back(box(b));
      memcpy(b->p, t.bytes.data(), t.bytes.size());
    }
    Buf* d = newBuf('f', depth.size());
    mapPut(m, "depth", box(d));
    memcpy(d->p, depth.data(), 4 * depth.size());
    return box(m);
  };
  auto unitOf = [&](const char* k, int stage, const char* what, CpuEntries& cpu) {
    V f = opt(o, k);
    std::shared_ptr<const Unit> p = is(f, K::Fn) ? gpuUnitOf(as<::Fn>(f)->name, &cpu) : nullptr;
    if (!p || p->fns.back().stage != stage) ERR("@argument gpuDraw(): %s is a gpu %s fn, got %s", k, what, is(f, K::Fn) ? symName(as<::Fn>(f)->name).c_str() : typeName(f));
    return p;
  };
  bool profiling = flag("profile");  // what each wika line of the fns cost, and a cost per pixel (as result()'s profile)
  DetailScope noDetail(nullptr, nullptr);  // (none but this draw's, if profiled)
  if (opt(o, "vertex") == NIL && opt(o, "fragment") == NIL) return result();  // no draw: the picture, cleared
  CpuEntries vertexCpu, fragmentCpu;
  std::shared_ptr<const Unit> vp = unitOf("vertex", GPU_VERTEX, "vertex", vertexCpu),
                              fp = unitOf("fragment", GPU_FRAGMENT, "fragment", fragmentCpu);
  const Unit &vu = *vp, &fu = *fp;
  const Fn &vf = vu.fns.back(), &ff = fu.fns.back();
  int count = (int)whole("count", -1, 0, 1 << 24), instances = (int)whole("instances", 1, 0, 1 << 20);
  if (count < 0) ERR("@argument gpuDraw(): count is how many vertices it draws");
  // a drawIndirect's first vertex and first instance: the vertex fn's VertexIn counts from them, vertices read from first
  int firstV = (int)whole("first", 0, 0, 1 << 24), firstI = (int)whole("firstInstance", 0, 0, 1 << 24);
  static TLS GpuDetail *vdt, *fdt;
  if (profiling) {
    if (!vdt) vdt = new GpuDetail, fdt = new GpuDetail;
    vdt->reset(vu), fdt->reset(fu);
  }
  DetailScope detail(profiling ? vdt : nullptr, profiling ? fdt : nullptr);
  bool strip = false;
  if (V d = opt(o, "draw"); d != NIL) {
    std::string t = is(d, K::Str) ? toStr(d) : "";
    if (t == "strip") strip = true;
    else if (t != "triangles") ERR("@argument gpuDraw(): draw is \"triangles\" or \"strip\" (points and lines aren't drawn on the CPU yet), got %s", toStr(d, true).c_str());
  }
  bool depthTest = flag("depth"), blend = flag("blend");

  // the groups, in the pipeline's order (a list, as g.render's groups) or by their type's name (a map)
  V groups = opt(o, "groups"), consts = opt(o, "consts");
  std::shared_ptr<const std::vector<std::string>> names;
  if (!is(groups, K::Map)) {
    V fs[2] = {opt(o, "vertex"), opt(o, "fragment")};
    names = gpuGroupNames(fs, 2, consts);
  }
  static const std::vector<std::string> none;
  const std::vector<std::string>& bound = names ? *names : none;
  auto groupOf = [&](const Unit& u, int t) -> V {
    const char* name = tyName(u, t);
    if (is(groups, K::Map)) {
      V g = opt(groups, name);
      if (g == NIL) ERR("@argument gpuDraw(): groups has no %s", name);
      return g;
    }
    for (size_t i = 0; i < bound.size(); i++)
      if (bound[i] == name) {
        if (!is(groups, K::List) || i >= as<List>(groups)->size()) ERR("@argument gpuDraw(): groups is a list of %ld groups (as g.render's), got %s", (long)bound.size(), toStr(groups, true).c_str());
        return as<List>(groups)->v()[i];
      }
    return box(make<Map>());  // (a group none of them uses)
  };
  // a fn's arguments' words: its groups, consts and built-ins; fill(i, at) sets the rest (VertexIn, a vertex, varyings)
  auto argsFor = [&](const Unit& u, Run& r, std::vector<W>& in, std::vector<int>& at, std::vector<V>& gs) {
    const Fn& fn = u.fns.back();
    in.clear(), at.clear(), gs.clear(), r.gs = &gs;
    for (size_t i = 0; i < fn.types.size(); i++) {
      at.push_back((int)in.size());
      in.resize(in.size() + r.words(fn.types[i]));
      if (isGroup(fn.types[i])) {
        V g = groupOf(u, fn.types[i]);
        if (!is(g, K::Map)) ERR("@argument gpuDraw(): a group (%s) is a map of its resources, got %s", tyName(u, fn.types[i]), typeName(g));
        in[at.back()] = (W)gs.size(), gs.push_back(g);
      } else if ((int)i == fn.immediate) {
        V c = opt(o, "immediates");
        if (c == NIL) ERR("@argument gpuDraw(): %s's %s is an immediate<%s>: give its value in immediates", fn.name.c_str(), fn.params[i].c_str(), tyName(u, fn.types[i]));
        wordsOf(u, c, fn.types[i], in.data() + at.back(), [] { return std::string("immediates"); });
      } else if (fn.consts[i]) {
        V c = is(consts, K::Map) ? opt(consts, fn.params[i].c_str()) : NIL;
        if (c == NIL) ERR("@argument gpuDraw(): %s's %s is const: give its value in consts", fn.name.c_str(), fn.params[i].c_str());
        wordsOf(u, c, fn.types[i], in.data() + at.back(), [&] { return "consts." + fn.params[i]; });
      }
    }
  };

  // ---- the vertices
  Run vr{vu};
  std::vector<W>& vin = keep.vin;
  std::vector<int>& vat = keep.vat;
  argsFor(vu, vr, vin, vat, keep.vgs);
  V verts = opt(o, "vertices");
  int vertexIn = -1, vertexOf = -1;
  for (size_t i = 0; i < vf.types.size(); i++) {
    if (isGroup(vf.types[i]) || vf.consts[i] || (int)i == vf.immediate) continue;
    if (std::string(tyName(vu, vf.types[i])) == "VertexIn") vertexIn = (int)i;
    else vertexOf = (int)i;
  }
  int vertexWords = vertexOf >= 0 ? vr.words(vf.types[vertexOf]) : 0;
  bool packedVerts = vertexOf >= 0 && is(verts, K::Buf) && bufLive(verts)->et != 'd';  // a vertex buffer's bytes, packed tight
  if (packedVerts && bufLive(verts)->n * bufElem(bufLive(verts)->et) < (size_t)(firstV + count) * vertexWords * 4)
    ERR("@argument gpuDraw(): vertices holds %ld bytes, and %d of %s are %ld", (long)(bufLive(verts)->n * bufElem(bufLive(verts)->et)), firstV + count, tyName(vu, vf.types[vertexOf]), (long)(firstV + count) * vertexWords * 4);
  if (vertexOf >= 0 && !packedVerts && (!is(verts, K::List) || (int)as<List>(verts)->size() < firstV + count))
    ERR("@argument gpuDraw(): %s takes a vertex (%s): vertices is a list of at least count (%d) of them, or their bytes", vf.name.c_str(), tyName(vu, vf.types[vertexOf]), count);
  const Struct& vs = vu.structs[vf.result - STRUCT];
  int posAt = -1, words = 0;
  for (auto& [n, t] : vs.fields) {
    if (n == "position") posAt = words;
    words += vr.words(t);
  }
  // the fragment's varyings: each word's interpolation (0 perspective, 1 linear, 2 flat), + 4 for an f16's (rounded)
  Run fr0{fu};
  std::vector<W>& fin = keep.fin;
  std::vector<int>& fat = keep.fat;
  argsFor(fu, fr0, fin, fat, keep.fgs);
  int varyIn = -1, fragIn = -1, colorsN = 0, depthAt = -1;
  for (size_t i = 0; i < ff.types.size(); i++) {
    if (isGroup(ff.types[i]) || ff.consts[i] || (int)i == ff.immediate) continue;
    if (std::string(tyName(fu, ff.types[i])) == "FragmentIn") fragIn = (int)i;
    else varyIn = (int)i;
  }
  std::vector<int>& mode = keep.mode;
  mode.clear();
  for (size_t i = 0; i < vs.fields.size(); i++) {
    auto& [n, t] = vs.fields[i];
    std::string_view a = i < vs.attrs.size() ? std::string_view(vs.attrs[i]) : std::string_view();
    int m = isInt(t) || a.find("flat") != std::string::npos ? 2 : a.find("linear") != std::string::npos ? 1 : 0;
    for (int k = 0; k < vr.words(t); k++) mode.push_back(m + (isHalf(t) ? 4 : 0));
  }
  if (varyIn >= 0 && fr0.words(ff.types[varyIn]) != words)
    ERR("@argument gpuDraw(): %s takes %s, and %s returns %s", ff.name.c_str(), tyName(fu, ff.types[varyIn]), vf.name.c_str(), tyName(vu, vf.result));
  std::vector<int>&colorAt = keep.colorAt, &colorTy = keep.colorTy;  // the fragment's result: each color's word and type, and its depth's word
  colorAt.clear(), colorTy.clear();
  if (ff.result == V4 || ff.result == U32) colorAt.push_back(0), colorTy.push_back(ff.result);
  else {
    int w = 0;
    for (auto& [n, t] : fu.structs[ff.result - STRUCT].fields) {
      if (n == "depth") depthAt = w;
      else colorAt.push_back(w), colorTy.push_back(t);
      w += fr0.words(t);
    }
  }
  colorsN = (int)colorAt.size();
  if (colorsN != (int)targets.size())
    ERR("@argument gpuDraw(): %s returns %d color%s, and it draws into %ld target%s", ff.name.c_str(), colorsN, colorsN == 1 ? "" : "s", (long)targets.size(), targets.size() == 1 ? "" : "s");
  for (int t = 0; t < colorsN && t < (int)targets.size(); t++) {
    bool whole = colorTy[t] == U32, r32u = targets[t].fmt == R32U;
    if (whole != r32u)
      ERR("@argument gpuDraw(): %s's color %d is a %s, and its target is %s: a u32 goes to an r32uint target, a vec4f to the others", ff.name.c_str(), t, whole ? "u32" : "vec4f", FORMATS[targets[t].fmt].name);
    if (r32u && blend) ERR("@argument gpuDraw(): an r32uint target holds whole numbers, which don't blend: draw into it without blend");
  }
  bool quads = derivatives(fu);
  bool cpuBatches = lanes > 1 && !profiling && profilePass < 0;
  // The fragment stage can write bytes shared with a vertex uniform between instances.
  bool vertexGroups = std::any_of(vf.types.begin(), vf.types.end(), isGroup);
  bool fragmentWrites = std::any_of(fu.groups.begin(), fu.groups.end(), [](const Group& g) {
    return std::any_of(g.bindings.begin(), g.bindings.end(), [](const Binding& b) { return b.written; });
  });
  if (vertexGroups && fragmentWrites) vertexCpu.call = nullptr;
  // A float attachment can expose a NaN payload, requiring the evaluator before any storage side effects run.
  if (fragmentCpu.effects && (vm->txn || (!fragmentCpu.rawResult &&
      std::any_of(targets.begin(), targets.end(), [](const Target& t) { return t.fmt > RG8 && t.fmt != R32U; })))) fragmentCpu.call = nullptr;
  if (!cpuBatches) vertexCpu.call = fragmentCpu.call = fragmentCpu.rawCall = nullptr;
  keep.vertexCpu.setup(vu, vertexCpu, lanes, vin, vat, keep.vgs);
  keep.fragmentCpu.setup(fu, fragmentCpu, lanes, fin, fat, keep.fgs);

  // one fragment's result, at pixel (x, y) of depth z (its own, if it writes one): tested, blended and written
  auto write = [&](int x, int y, float z, const W* out) {
    size_t p = (size_t)y * W_ + x;
    if (depthAt >= 0) z = std::fmin(std::fmax(F(out[depthAt]), 0.0f), 1.0f);
    if (depthTest) {
      if (!(z < depth[p])) return;
      depth[p] = z;
    }
    for (int t = 0; t < colorsN; t++) {
      Target& tg = targets[t];
      if (tg.fmt == R32U) { memcpy(tg.bytes.data() + p * 4, &out[colorAt[t]], 4); continue; }
      float c[4];
      for (int i = 0; i < 4; i++) c[i] = F(out[colorAt[t] + i]);
      if (tg.fmt <= RG8)  // a unorm target's color is clamped to 0..1 before it blends
        for (float& x : c) x = x != x ? 0 : std::fmin(std::fmax(x, 0.0f), 1.0f);
      if (blend) {
        Image im;
        im.w = W_, im.h = H_, im.fmt = tg.fmt, im.texel = tg.texel, im.levels[0] = tg.bytes.data(), im.nlevels = 1;
        float d[4];
        Run::texel(im, 0, x, y, d);
        float a = c[3];
        for (int i = 0; i < 3; i++) c[i] = c[i] * a + d[i] * (1.0f - a);
        c[3] = a + d[3] * (1.0f - a);
      }
      encode(tg.fmt, c, tg.bytes.data() + p * tg.texel);
    }
  };

  // ---- each instance's vertices, then its triangles (in the thread's scratch: nothing here mallocs once it has run)
  scratchReset();
  int VW = std::max(1, words), fw = std::max(1, (int)fin.size()), ow = std::max(1, fr0.words(ff.result));
  Tmp vxw((size_t)count * VW);
  Tmp vxs(((size_t)count * sizeof(Vert) + 3) / 4);
  Vert* vx = (Vert*)vxs.data();
  for (int i = 0; i < count; i++) vx[i].w = vxw.data() + (size_t)i * VW;
  // a gang's lanes' arguments (n lanes' iw words each, lane after lane), run at once, and each lane's result (ow words)
  // into outs
  auto stats = [](const Unit& gu) { return profilePass >= 0 ? profileGpu(&gu, gu.fns.back().file, gu.fns.back().name, gu.fns.back().line) : nullptr; };
  GpuStats *vprof = stats(vu), *fprof = stats(fu);
  std::vector<float> costs;  // profiling: each pixel's fragments' nodes, and its fragments (overdraw)
  std::vector<uint32_t> shaded;
  if (profiling) costs.assign((size_t)W_ * H_, 0), shaded.assign((size_t)W_ * H_, 0);
  uint32_t laneCosts[64];
  auto gang = [&](const Unit& gu, Run& r, const W* ins, int iw, int n, W* outs, int ow, Gang::M& discarded) {
    int last = (int)gu.fns.size() - 1, aw = r.argWords(last), k = std::max(1, r.words(gu.fns[last].result));
    Tmp args((size_t)std::max(1, aw) * n), out((size_t)k * n);
    for (int l = 0; l < n; l++) for (int i = 0; i < aw; i++) args[(size_t)i * n + l] = ins[(size_t)l * iw + i];
    Gang g(gu, r, n, &gu == &vu ? vprof : fprof);
    g.call(last, args.data(), n == 64 ? ~Gang::M(0) : (Gang::M(1) << n) - 1, out.data());
    for (int l = 0; l < n; l++)
      for (int i = 0; i < ow; i++) outs[(size_t)l * ow + i] = i < k ? out[(size_t)i * n + l] : 0;
    discarded = g.discarded;
    if (g.dt) g.dt->invocations += n, memcpy(laneCosts, g.laneCost, 4 * n);
  };
  int vw = std::max(1, (int)vin.size());
  Tmp vins((size_t)lanes * vw), vouts((size_t)lanes * VW);
  // a triangle's polygon as it's clipped: its vertices' words in 8 places of the polygon's (3, and 2 more for each plane)
  Tmp polyw((size_t)16 * VW);
  // a gang's fragments: their arguments, and results; or a quad's
  Tmp fins((size_t)lanes * fw), fouts((size_t)lanes * ow), qins((size_t)4 * fw), qouts((size_t)4 * ow);
  int pxs[64], pys[64];
  float pzs[64];
  for (int inst = 0; inst < instances; inst++) {
    Run vrun{vu};
    vrun.gs = &keep.vgs;
    for (int first = 0; first < count; first += lanes) {
      int n = std::min(lanes, count - first);
      for (int l = 0; l < n; l++) {
        int i = first + l;
        W* in = vins.data() + (size_t)l * vw;
        if (!vin.empty()) memcpy(in, vin.data(), 4 * vin.size());
        if (vertexIn >= 0) in[vat[vertexIn]] = (W)(i + firstV), in[vat[vertexIn] + 1] = (W)(inst + firstI);
        if (packedVerts) memcpy(in + vat[vertexOf], bufLive(verts)->p + (size_t)(i + firstV) * vertexWords * 4, 4 * vertexWords);
        else if (vertexOf >= 0) wordsOf(vu, as<List>(verts)->v()[i + firstV], vf.types[vertexOf], in + vat[vertexOf], [&] { return "vertices[" + std::to_string(i + firstV) + "]"; });
      }
      Gang::M none = 0;
      if (!keep.vertexCpu.run(vu, vins.data(), vw, n, vouts.data(), VW, none))
        gang(vu, vrun, vins.data(), vw, n, vouts.data(), VW, none);
      for (int l = 0; l < n; l++) {
        Vert& v = vx[first + l];
        memcpy(v.w, vouts.data() + (size_t)l * VW, 4 * VW);
        for (int k = 0; k < 4; k++) v.clip[k] = F(v.w[posAt + k]);
      }
    }
    int tris = strip ? std::max(0, count - 2) : count / 3;
    for (int t = 0; t < tris; t++) {
      int a = strip ? t : 3 * t, b = a + 1, c = a + 2;
      if (strip && (t & 1)) std::swap(a, b);  // (a strip's odd triangles keep its winding)
      // clipped to 0 <= z <= w: a polygon, its flat words the first vertex's
      Vert polys[2][8];
      int np = 3, cur = 0, slots = 0;
      auto place = [&](const Vert& v) {  // a vertex of the polygon, its words copied to a place of its own
        Vert m;
        memcpy(m.clip, v.clip, sizeof m.clip), m.w = polyw.data() + (size_t)slots++ * VW;
        memcpy(m.w, v.w, 4 * VW);
        return m;
      };
      polys[0][0] = place(vx[a]), polys[0][1] = place(vx[b]), polys[0][2] = place(vx[c]);
      for (int plane = 0; plane < 2 && np; plane++) {
        auto dist = [&](const Vert& v) { return plane == 0 ? (double)v.clip[2] : (double)v.clip[3] - v.clip[2]; };
        Vert* poly = polys[cur];
        Vert* out = polys[cur ^ 1];
        int no = 0;
        for (int i = 0; i < np; i++) {
          const Vert &p = poly[i], &q = poly[(i + 1) % np];
          double dp = dist(p), dq = dist(q);
          if (dp >= 0) out[no++] = p;
          if ((dp >= 0) != (dq >= 0)) {
            double s = dp / (dp - dq);
            Vert m = place(p);
            for (int k = 0; k < 4; k++) m.clip[k] = (float)(p.clip[k] + s * ((double)q.clip[k] - p.clip[k]));
            for (int k = 0; k < VW; k++)
              if ((mode[k] & 3) != 2) m.w[k] = B((float)(F(p.w[k]) + s * ((double)F(q.w[k]) - F(p.w[k]))));
            for (int k = 0; k < 4; k++) m.w[posAt + k] = B(m.clip[k]);
            out[no++] = m;
          }
        }
        cur ^= 1, np = no;
      }
      Vert* poly = polys[cur];
      for (int i = 0; i < np; i++) for (int k = 0; k < VW; k++) if ((mode[k] & 3) == 2) poly[i].w[k] = vx[a].w[k];
      for (int f = 1; f + 1 < np; f++) {
        const Vert* v[3] = {&poly[0], &poly[f], &poly[f + 1]};
        // the viewport: x and y snapped to 1/256 of a pixel, y down; z as it is
        long long X[3], Y[3];
        double Z[3], IW[3];
        for (int i = 0; i < 3; i++) {
          float w = v[i]->clip[3], nx = v[i]->clip[0] / w, ny = v[i]->clip[1] / w;
          X[i] = std::llround(((double)nx * 0.5 + 0.5) * W_ * 256), Y[i] = std::llround((0.5 - (double)ny * 0.5) * H_ * 256);
          Z[i] = (double)(v[i]->clip[2] / w), IW[i] = 1.0 / (double)w;
        }
        auto edge = [&](int i, int j, long long px, long long py) { return (X[j] - X[i]) * (py - Y[i]) - (Y[j] - Y[i]) * (px - X[i]); };
        long long area = edge(0, 1, X[2], Y[2]);
        if (area == 0) continue;
        bool front = area < 0;  // counter-clockwise as the GPU sees it (y up)
        int o0 = 0, o1 = 1, o2 = 2;
        if (area < 0) std::swap(o1, o2), area = -area;
        auto in = [&](int i, int j, long long px, long long py) {  // inside edge i -> j, or on it and it's a top or left edge
          long long e = edge(i, j, px, py), dx = X[j] - X[i], dy = Y[j] - Y[i];
          return e > 0 || (e == 0 && (dy < 0 || (dy == 0 && dx > 0)));
        };
        long long minX = std::min({X[0], X[1], X[2]}), maxX = std::max({X[0], X[1], X[2]});
        long long minY = std::min({Y[0], Y[1], Y[2]}), maxY = std::max({Y[0], Y[1], Y[2]});
        int x0 = (int)std::max(0LL, (minX - 128) / 256), x1 = (int)std::min((long long)W_ - 1, (maxX - 128 + 255) / 256);
        int y0 = (int)std::max(0LL, (minY - 128) / 256), y1 = (int)std::min((long long)H_ - 1, (maxY - 128 + 255) / 256);
        if (x0 > x1 || y0 > y1) continue;
        // a pixel's fragment arguments: its varyings and FragmentIn, from its barycentrics (helpers' too, outside)
        auto lane = [&](int x, int y, Lane& l, float& z) {
          long long px = (long long)x * 256 + 128, py = (long long)y * 256 + 128;
          double b[3];
          b[o0] = (double)edge(o1, o2, px, py) / area, b[o1] = (double)edge(o2, o0, px, py) / area, b[o2] = (double)edge(o0, o1, px, py) / area;
          double pw[3], sum = 0;
          for (int i = 0; i < 3; i++) pw[i] = b[i] * IW[i], sum += pw[i];
          W* lin = const_cast<W*>(l.in);
          if (!fin.empty()) memcpy(lin, fin.data(), 4 * fin.size());
          l.gs = &keep.fgs;
          z = (float)(b[0] * Z[0] + b[1] * Z[1] + b[2] * Z[2]);
          if (varyIn >= 0)
            for (int k = 0; k < words; k++) {
              W* w = lin + fat[varyIn] + k;
              if ((mode[k] & 3) == 2) *w = v[0]->w[k];
              else {
                double s = 0;
                for (int i = 0; i < 3; i++) s += ((mode[k] & 3) == 1 ? b[i] : pw[i] / sum) * F(v[i]->w[k]);
                *w = mode[k] & 4 ? roundHalf(B((float)s)) : B((float)s);
              }
            }
          if (fragIn >= 0) {
            W* w = lin + fat[fragIn];
            w[0] = B(x + 0.5f), w[1] = B(y + 0.5f), w[2] = B(z), w[3] = B((float)(b[0] * IW[0] + b[1] * IW[1] + b[2] * IW[2])), w[4] = front;
          }
        };
        auto covers = [&](int x, int y) {
          if (x < 0 || y < 0 || x >= W_ || y >= H_) return false;
          long long px = (long long)x * 256 + 128, py = (long long)y * 256 + 128;
          return in(o0, o1, px, py) && in(o1, o2, px, py) && in(o2, o0, px, py);
        };
        // its fragments in gangs (but in quads, where they take derivatives), each written once its gang has run, in
        // the order one at a time would: the pixels are the triangle's own, so only their order of setting storage differs
        Run frun{fu};
        frun.gs = &keep.fgs;
        int nb = 0;  // the fragments in the gang
        auto flush = [&] {
          if (!nb) return;
          Gang::M gone = 0;
          if (!keep.fragmentCpu.run(fu, fins.data(), fw, nb, fouts.data(), ow, gone))
            gang(fu, frun, fins.data(), fw, nb, fouts.data(), ow, gone);
          if (profiling)
            for (int l = 0; l < nb; l++) costs[(size_t)pys[l] * W_ + pxs[l]] += laneCosts[l], shaded[(size_t)pys[l] * W_ + pxs[l]]++;
          for (int l = 0; l < nb; l++) if (!(gone >> l & 1)) write(pxs[l], pys[l], pzs[l], fouts.data() + (size_t)l * ow);
          nb = 0;
        };
        for (int qy = y0 & ~1; qy <= y1; qy += 2)
          for (int qx = x0 & ~1; qx <= x1; qx += 2) {
            std::array<Lane, 4> ls;
            float zs[4];
            bool any = false;
            int live = 0;
            for (int l = 0; l < 4; l++) ls[l].live = covers(qx + (l & 1), qy + (l >> 1)), any = any || ls[l].live, live += ls[l].live;
            if (!any) continue;
            if (profiling) fdt->helpers += 4 - live;  // (a GPU shades in quads: those outside it run too, as helpers)
            if (quads) {
              for (int l = 0; l < 4; l++) {
                ls[l].in = qins.data() + (size_t)l * fw, ls[l].out = qouts.data() + (size_t)l * ow;
                lane(qx + (l & 1), qy + (l >> 1), ls[l], zs[l]);
              }
              Gang::M gone = 0;
              uint64_t inactive = 0;
              for (int l = 0; l < 4; ++l) if (!ls[l].live) inactive |= 1ull << l;
              if (keep.fragmentCpu.run(fu, qins.data(), fw, 4, qouts.data(), ow, gone, true, inactive)) {
                for (int l = 0; l < 4; ++l) ls[l].ran = ls[l].live && !(gone >> l & 1);
              } else quad(fu, ls);
              if (profiling)
                for (int l = 0; l < 4; l++)
                  if (ls[l].live) {
                    size_t p = (size_t)(qy + (l >> 1)) * W_ + qx + (l & 1);
                    costs[p] += (float)ls[l].cost, shaded[p]++, fdt->invocations++;
                  }
              for (int l = 0; l < 4; l++) if (ls[l].ran) write(qx + (l & 1), qy + (l >> 1), zs[l], ls[l].out);
              continue;
            }
            for (int l = 0; l < 4; l++) {
              if (!ls[l].live) continue;
              ls[l].in = fins.data() + (size_t)nb * fw;
              lane(qx + (l & 1), qy + (l >> 1), ls[l], zs[l]);
              pxs[nb] = qx + (l & 1), pys[nb] = qy + (l >> 1), pzs[nb] = zs[l], nb++;
              if (nb == lanes) flush();
            }
          }
        flush();
      }
    }
  }

  if (verbose && keep.vertexCpu.used) fprintf(stderr, "[wika] gpu CPU: drew with compiled %s\n", vf.name.c_str());
  if (verbose && keep.fragmentCpu.used) fprintf(stderr, "[wika] gpu CPU: drew with compiled %s\n", ff.name.c_str());
  if (verbose && keep.fragmentCpu.usedRaw) fprintf(stderr, "[wika] gpu CPU: drew with raw float entry for %s\n", ff.name.c_str());
  V pic = result();
  if (!profiling) return pic;
  // {vertex, fragment: each fn's report (detailReport), cost: f32s (each pixel's fragments' nodes, rows top first),
  //  shaded: u32s (each pixel's fragments: overdraw), fragments, helpers}
  volatile V held[2] = {pic};
  (void)held;
  Map* pm = make<Map>();
  held[1] = box(pm);
  mapPut(as<Map>(pic), "profile", box(pm));
  mapPut(pm, "vertex", detailReport(*vdt));
  mapPut(pm, "fragment", detailReport(*fdt));
  Buf* cb = newBuf('f', costs.size());
  mapPut(pm, "cost", box(cb));
  memcpy(cb->p, costs.data(), 4 * costs.size());
  Buf* sb = newBuf('u', shaded.size());
  mapPut(pm, "shaded", box(sb));
  memcpy(sb->p, shaded.data(), 4 * shaded.size());
  mapPut(pm, "fragments", box((double)fdt->invocations)), mapPut(pm, "helpers", box((double)fdt->helpers));
  return pic;
}

// ---- gpuDispatch: a compute fn's workgroups on the CPU, as the GPU runs them ----
// gpuDispatch(f, {workgroups: n or [x, y, z], groups, consts, immediates, subgroupSize}): the gpu compute fn f run for
// each invocation of each workgroup, given its ComputeIn (x, y, z: its place among them all; local: its index in its
// workgroup) and SubgroupIn (its subgroup's invocations: subgroupSize of them, 32 unless given, in the order of their
// local index). groups: its groups, in the pipeline's order (a list, as g.compute's groups) or by their type's name (a
// map); each workgroup's memory is its own, zeroed. A workgroup whose fns meet (a barrier, a subgroup's operation) runs as
// MeetingLane runs it; each meeting is in uniform control flow (WGSL's rule), so every invocation of a workgroup meets at
// the same ones, in the same order.
#if GPU_THREADS
// gpuDispatch's crew: threads started as a dispatch first wants them and kept, each waiting for the next (in
// wika-mt.wasm a thread is a web worker, which takes a while to start). One dispatch at a time has them.
struct GpuFailed { std::string code, msg; };
static TLS jmp_buf* crewBack;
static TLS GpuFailed* crewFailed;
static struct Crew {
  pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;  // held by the dispatch the crew works for
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t go = PTHREAD_COND_INITIALIZER, done = PTHREAD_COND_INITIALIZER;
  std::vector<uint64_t> born;  // each thread: the job it was started after (it takes the next)
  const FnRef<void(uint32_t)>* job = nullptr;
  uint32_t n = 0, left = 0;    // this job's parts (the caller's 0, thread i's i + 1); threads not yet done with theirs
  uint64_t gen = 0;            // the jobs given
} crew;
static void* crewMain(void* arg) {
  uint32_t me = (uint32_t)(uintptr_t)arg;
  pthread_mutex_lock(&crew.mu);
  uint64_t seen = crew.born[me];
  for (;;) {
    while (crew.gen == seen) pthread_cond_wait(&crew.go, &crew.mu);
    seen = crew.gen;  // (one it isn't in it may miss: the next can't come until those in it are done)
    if (me + 1 >= crew.n) continue;
    const auto* job = crew.job;
    pthread_mutex_unlock(&crew.mu);
    (*job)(me + 1);
    pthread_mutex_lock(&crew.mu);
    if (--crew.left == 0) pthread_cond_signal(&crew.done);
  }
}
// job(0) on this thread and job(1 .. n-1) on the crew's, returning when all are done; false (nothing run) if another
// dispatch has the crew
static bool crewRun(uint32_t n, FnRef<void(uint32_t)> job) {
  if (pthread_mutex_trylock(&crew.one)) return false;
  pthread_mutex_lock(&crew.mu);
  while (crew.born.size() + 1 < n) {
    crew.born.push_back(crew.gen);
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a), pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int e = pthread_create(&th, &a, crewMain, (void*)(uintptr_t)(crew.born.size() - 1));
    pthread_attr_destroy(&a);
    if (e) { crew.born.pop_back(); break; }
  }
  if (crew.born.size() + 1 < n) {  // (no more threads to be had: on its own thread)
    pthread_mutex_unlock(&crew.mu), pthread_mutex_unlock(&crew.one);
    return false;
  }
  crew.job = &job, crew.n = n, crew.left = n - 1, crew.gen++;
  pthread_cond_broadcast(&crew.go);
  pthread_mutex_unlock(&crew.mu);
  job(0);
  pthread_mutex_lock(&crew.mu);
  while (crew.left) pthread_cond_wait(&crew.done, &crew.mu);
  crew.job = nullptr;
  pthread_mutex_unlock(&crew.mu);
  pthread_mutex_unlock(&crew.one);
  return true;
}
static bool enterCompiledWorker(const VM* caller) {
  static TLS std::unique_ptr<VM> worker;
  if (!worker) {
#if __wasm__
    pthread_attr_t attrs;
    void* stack;
    size_t bytes;
    if (pthread_getattr_np(pthread_self(), &attrs)) return false;
    int err = pthread_attr_getstack(&attrs, &stack, &bytes);
    pthread_attr_destroy(&attrs);
    if (err || bytes <= (16 << 10)) return false;
#endif
    worker.reset(new VM);
    vm = worker.get();
    vm->poll = vm->txn = 0;
    vm->handler = nullptr;
    memcpy(vm->helpers, caller->helpers, sizeof vm->helpers);
#if __wasm__
    stackTop = (uintptr_t*)((char*)stack + bytes);
    vm->limit = (char*)stack + (16 << 10);
#else
    threadInit(), jitForked();
#endif
  } else vm = worker.get();
  vmSwitched();
  return true;
}
#endif

#if GPU_THREADS
// run(0 .. n-1), each part on a thread (the caller's the first); an error in one stops them all at their next part's
// start, and the first part's to fail is raised here
static void crewParts(uint32_t n, FnRef<void(uint32_t)> run) {
  std::vector<std::optional<GpuFailed>> failed(n);
  auto part = [&](uint32_t t) {
    scratchReset();
#if __wasm__  // (no C++ exceptions: back by longjmp, past the gang's destructors, whose memory an error leaks)
    jmp_buf back;
    GpuFailed f;
    crewBack = &back, crewFailed = &f;
    rtErrorTrap = [](const char* code, const char* msg) { *crewFailed = GpuFailed{code ? code : "", msg}, longjmp(*crewBack, 1); };
    if (!setjmp(back)) run(t);
    else failed[t] = f;
#else
    rtErrorTrap = [](const char* code, const char* msg) { throw GpuFailed{code ? code : "", msg}; };
    try {
      run(t);
    } catch (GpuFailed& f) {
      failed[t] = f;
    }
#endif
    rtErrorTrap = nullptr;
  };
  if (!crewRun(n, part))  // (the crew busy with another isolate's dispatch: these on this thread)
    for (uint32_t t = 0; t < n; t++) part(t);
  for (auto& f : failed)
    if (f) {
      std::string fmt = f->code.empty() ? "%s" : "@" + f->code + " %s";
      rtError(RA(), fmt.c_str(), f->msg.c_str());
    }
}
#endif

// a dispatch's setup, a thread's: kept from dispatch to dispatch (cleared, not freed)
struct DispatchOwn {  // what one of its threads runs with: its groups, and workgroup memory of its own (zeroed for each
                      // workgroup it runs); alone, each invocation's arguments and meetings
  std::vector<V> groups, cache;
  std::vector<std::pair<uint8_t*, size_t>> zero;
  std::vector<W> ins;
  std::vector<MeetingLane> lanes;
  MeetingResults met;
};
struct DispatchKeep {
  std::vector<V> groups;
  std::vector<W> in;
  std::vector<std::pair<int, int>> shared, given;
  std::vector<int> typeAt;
  std::vector<DispatchOwn> owns;
};
static int finishMeeting(const TypeLayout& layout, MeetingLane* lanes, MeetingResults& met, uint32_t size, uint32_t subgroup, int& mismatch) {
  int x = lanes[0].node;
  for (uint32_t l = 1; l < size; ++l) {
    if (lanes[l].node == x) continue;
    mismatch = x >= 0 ? x : lanes[l].node;
    return -1;
  }
  if (x < 0) return -1;
  const Node& n = layout.u.nodes[x];
  int k = n.a == B_SUBGROUP ? layout.words(n.ty) : 0;
  size_t at = met.w.size();
  met.at.push_back({at, k});
  met.w.resize(at + (size_t)k * size);
  if (k) {
    const W* args[128];
    for (uint32_t first = 0; first < size; first += subgroup) {
      uint32_t m = std::min(subgroup, size - first);
      for (uint32_t i = 0; i < m; ++i) args[i] = lanes[first + i].args.data();
      for (uint32_t i = 0; i < m; ++i) subgroupOp(layout, n, args, (int)m, (int)i, met.w.data() + at + (size_t)(first + i) * k);
    }
  }
  return x;
}
static void divergentMeeting(const Unit& u, int at) {
  const Fn& fn = u.fns.back();
  ERR("@gpu %s: the %s() at %s:%d runs in some of a workgroup's invocations and not others (WGSL meets there only in uniform control flow)",
      fn.name.c_str(), u.nodes[at].s.c_str(), fn.file.c_str(), u.nodes[at].line);
}
static V replayValue(CpuDispatchMeetings& ctx, MeetingLane& m) {
  if (m.read + 2 > m.reads.size()) {
    ctx.failure.node = ctx.nodes[m.passed];
    return 0;
  }
  V value = U64of(m.reads.data() + m.read);
  m.read += 2;
  return value;
}
static void rememberValue(MeetingLane& m, V value) {
  m.reads.push_back((W)value);
  m.reads.push_back((W)(value >> 32));
}
struct CpuDispatchResources {
  std::array<V, 2 * MAX_CPU_LEAVES> bindings{};
  std::array<V, CPU_CONFIG_LEAVES + MAX_CPU_LEAVES> config{};  // grid, unit pointer, and const and immediate values
  std::vector<size_t> shared;
  size_t words = 0;
};
static CpuDispatchMeetings::Failure compiledWorkgroups(const Unit& u, void* code, const CpuDispatchResources& resources,
                                                      uint64_t first, uint64_t end, uint32_t size, uint32_t subgroup) {
  if (first >= end) return {};
  CpuDispatchMeetings ctx{u, std::vector<MeetingLane>(size)};
  TypeLayout layout{u};
  std::vector<W> scratch(resources.words);
  auto bindings = resources.bindings;
  for (size_t i : resources.shared) bindings[2 * i] = (V)(uintptr_t)(scratch.data() + bindings[2 * i]);
  for (; first < end; first += size) {
    std::fill(scratch.begin(), scratch.end(), 0);
    ctx.met.clear();
    ctx.nodes.clear();
    for (MeetingLane& m : ctx.lanes) m.reads.clear();
    V frame[8] = {(V)(uintptr_t)bindings.data(), first + size, first, subgroup, (V)(uintptr_t)&ctx,
                  (V)(uintptr_t)resources.config.data()};
    for (;;) {
      for (MeetingLane& m : ctx.lanes) m.read = 0, m.passed = 0, m.node = -1, m.args.clear();
      vmEnter(code, frame);
      if (ctx.failure.node >= 0) return ctx.failure;
      for (const MeetingLane& m : ctx.lanes)
        if ((size_t)m.passed < ctx.nodes.size()) return {ctx.nodes[m.passed]};
      int node = finishMeeting(layout, ctx.lanes.data(), ctx.met, size, subgroup, ctx.failure.node);
      if (node < 0) break;
      ctx.nodes.push_back(node);
    }
    if (ctx.failure.node >= 0) return ctx.failure;
  }
  return {};
}
static bool usesOwnStorageElements(const Unit& u) {
  const Fn& fn = u.fns.back();
  for (const Node& n : u.nodes) {
    if (n.op != INDEX) continue;
    const Node& base = u.nodes[u.kid(n, 0)];
    if (base.op != FIELD || !isGroup(u.nodes[u.kid(base, 0)].ty)) continue;
    const Node& index = u.nodes[u.kid(n, 1)];
    if (index.op != FIELD || index.s != "x") return false;
    const Node& id = u.nodes[u.kid(index, 0)];
    if (id.op != LOCAL || id.a >= (int)fn.types.size() ||
        !isStruct(id.ty) || u.structs[id.ty - STRUCT].name != "ComputeIn") return false;
  }
  return true;
}
static bool readsBeforeOneStore(const Unit& u) {
  int stores = 0;
  for (const Node& n : u.nodes) {
    if (n.op == ASSIGN && ++stores > 1) return false;
    if (n.op == CALL || n.op == FOR || n.op == WHILE || isSync(n) ||
        (n.op == BUILTIN && (n.a == B_ATOMIC || isTextureOp(n.a)))) return false;
  }
  return stores == 1 && usesOwnStorageElements(u);
}
static bool compiledDispatch(const Unit& u, void* code, void* orderedCode, bool serial, uint64_t workgroups, uint32_t size,
                             uint32_t threads, uint32_t subgroup, uint32_t lanes,
                             const uint32_t* grid, const W* input, const std::vector<V>& groups,
                             const std::vector<std::pair<int, int>>& given,
                             CpuDispatchMeetings::Failure& orderedFailure, CpuOrderedProfile* profile = nullptr) {
  if (vm->txn || workgroups > UINT32_MAX / size) return false;
  uint64_t count = workgroups * size;
  std::vector<CpuDispatchBinding> bindings;
  if (!cpuDispatchBindings(u, bindings, serial || orderedCode)) return false;
  CpuDispatchResources resources;
  resources.config[0] = grid[0], resources.config[1] = grid[1], resources.config[2] = (V)(uintptr_t)&u;
  resources.config[3] = grid[1] == 1 && grid[2] == 1;
  const Fn& fn = u.fns.back();
  size_t nextArg = CPU_CONFIG_LEAVES;
  for (int i = 0; i < (int)fn.types.size(); ++i) {
    if (i != fn.immediate && !fn.consts[i]) continue;
    const W* words = input + fn.frame[i];
    cpuLeaves(u, fn.types[i], [&](int type) {
      resources.config[nextArg++] = cpuLeaf(type == F32 ? U32 : type, isWide(type) ? U64of(words) : *words);
      words += isWide(type) ? 2 : 1;
      return true;
    });
  }
  auto& values = resources.bindings;  // a uniform's leaves or a storage buffer's base and element count
  V uniformLeaves[MAX_CPU_LEAVES], *nextUniform = uniformLeaves;
  TypeLayout layout{u};
  bool boxedWrites = false, aggregateUniform = false, textures = false;
  struct Extent { uint64_t start, end; size_t binding; bool writes, array; };
  std::vector<Extent> extents;
  std::vector<size_t> snapshots;
  std::vector<std::pair<uint64_t, uint64_t>> imageReads;
  std::optional<bool> ownElements;
  bool canOrderBoxed = !profile && orderedCode && threads == 1 && cpuOrderedBoxedLists(u);
  // Data-dependent indices can alias other lanes of the same binding even
  // when none of the supplied views overlap.
  bool ordered = !code && orderedCode && threads == 1;
  auto addImage = [&](V value, int type) {
    Image image;
    if (!Run::readImage(value, type, image, [] { return std::string{}; }, false)) return false;
    for (int level = 0; level < image.nlevels; ++level) {
      uint64_t start = (uintptr_t)image.levels[level];
      uint64_t bytes = (uint64_t)image.width(level) * image.height(level) * image.texel;
      imageReads.push_back({start, start + bytes});
    }
    return true;
  };
  for (size_t i = 0; i < bindings.size(); ++i) {
    const auto& b = bindings[i];
    if (b.workgroupElements) {
      values[2 * i] = resources.words;
      values[2 * i + 1] = b.workgroupElements;
      size_t bytes = (size_t)b.workgroupElements * b.layout.stride;
      resources.words += (bytes + sizeof(W) - 1) / sizeof(W);
      resources.shared.push_back(i);
      continue;
    }
    auto group = std::find_if(given.begin(), given.end(), [&](const auto& g) { return g.second == b.group; });
    if (group == given.end()) return false;
    const Binding& binding = u.groups[b.group].bindings[b.field];
    V groupValue = groups[group->first], value = opt(groupValue, binding.name.c_str());
    if (cpuTextureBinding(binding)) {
      auto name = [] { return std::string{}; };
      if (cpuSamplerBinding(binding)) {
        Sampler sampler;
        if (!Run::readSampler(value, sampler, name, false)) return false;
      } else if (cpuTableBinding(binding)) {
        if (!is(value, K::List)) return false;
        List* list = as<List>(value);
        if (list->compact()) return false;
        for (V image : list->vals) if (image != NIL && !addImage(image, TEXTURE)) return false;
      } else if (!addImage(value, binding.ty)) return false;
      values[2 * i] = value;
      textures = true;
      continue;
    }
    if (b.uniform) values[2 * i] = (V)(uintptr_t)nextUniform;
    if (is(value, K::Buf)) {
      const Buf* buf = as<Buf>(value);
      if (buf->gone || buf->et == 'd' ||
          (binding.written && (buf->frozenView || (buf->typed & FROZEN)))) return false;
      uint64_t bytes = (uint64_t)buf->n * bufElem(buf->et), stride = b.layout.stride;
      uint64_t start = (uintptr_t)buf->p, extent = bytes, elements = 1;
      if (b.uniform || !isArray(binding.ty)) {
        extent = layout.sizeB(b.element);
        if (bytes < extent || (!b.uniform && (start & 3))) return false;
      } else {
        elements = bytes / stride;
        if ((start & 3) || elements > UINT32_MAX) return false;
        // A range kernel only writes at its own invocation index. An ordered
        // kernel with a dynamic target can reach elements beyond that range.
        if (!serial && code && binding.written) extent = std::min(bytes, count * stride);
      }
      uint64_t end = start + extent;
      for (const Extent& e : extents) {
        if ((!binding.written && !e.writes) || start >= e.end || e.start >= end) continue;
        bool array = !b.uniform && isArray(binding.ty);
        if (!serial && code && array && e.array && start == e.start && stride == (uint64_t)bindings[e.binding].layout.stride) {
          if (!ownElements.has_value()) ownElements = usesOwnStorageElements(u);
          if (*ownElements) continue;
        }
        if (serial || threads != 1) return false;
        if (b.uniform || bindings[e.binding].uniform) {
          size_t uniform = b.uniform ? i : e.binding;
          uint64_t address = b.uniform ? start : e.start;
          if (!orderedCode || !bindings[uniform].layout.stride || (address & 3)) return false;
          // The second uniform slot points to its live bytes when a store can change them.
          values[2 * uniform + 1] = address;
          ordered = true;
          continue;
        }
        if (orderedCode) {
          ordered = true;
          continue;
        }
        if (binding.written && e.writes) return false;
        if (snapshots.empty() && !readsBeforeOneStore(u)) return false;
        size_t read = binding.written ? e.binding : i;
        if (std::find(snapshots.begin(), snapshots.end(), read) == snapshots.end()) snapshots.push_back(read);
      }
      extents.push_back({start, end, i, binding.written, !b.uniform && isArray(binding.ty)});
      if (!b.uniform) {
        values[2 * i] = start;
        values[2 * i + 1] = elements;
      }
    } else if (!b.uniform) {
      bool array = isArray(binding.ty);
      if (!serial) {
        if (!canOrderBoxed || !array || !isInt(b.element)) return false;
        ordered = true;
      }
      if (array ? !is(value, K::List) : value == NIL) return false;
      uint64_t elements = array ? as<List>(value)->size() : 1;
      if (elements > UINT32_MAX) return false;
      values[2 * i] = array ? value : groupValue;
      values[2 * i + 1] = CPU_STORAGE_BOXED | elements;
      boxedWrites |= binding.written;
    } else {
      aggregateUniform |= is(value, K::Map) || is(value, K::List);
    }
    if (b.uniform && !(nextUniform = cpuUniform(u, value, b.element, nextUniform, b.layout.stride != 0))) return false;
  }
  // An ordinary storage record can share a map with a uniform or an image.
  if (boxedWrites && (aggregateUniform || textures)) return false;
  // A later lane must see the pixels from before an overlapping batch store.
  for (const Extent& extent : extents)
    if (extent.writes)
      for (auto [start, end] : imageReads)
        if (extent.start < end && start < extent.end) {
          if (!orderedCode || threads != 1) return false;
          ordered = true;
        }
  bool coordinates = cpuCoordinated(u, serial);
  if (serial) threads = 1;
  V table = (V)(uintptr_t)values.data();
  V config = (V)(uintptr_t)resources.config.data();
  V frame[8] = {table, count, count, subgroup, 0, config};
  auto runOrdered = [&] {
    CpuOrderedFault fault;
    frame[1] = frame[2] = count;
    frame[6] = (V)(uintptr_t)&fault;
    frame[7] = (V)(uintptr_t)profile;
    // Check ranges that still require preflight, such as storage reads in a
    // helper. A rejected range has made no writes.
    if (vmEnter(orderedCode, frame) == ABSENT) return false;
    // Stage the current store, followed by locals, loop bounds and match selectors.
    Tmp scratch(2 * cpuOrderedScratchColumns(u, cpuOrderedStoreLeaves(u)) * CPU_DISPATCH_LANES);
    frame[4] = (V)(uintptr_t)scratch.data();
    for (uint64_t first = 0; first < count; first += lanes) {
      frame[1] = std::min<uint64_t>(count, first + lanes);
      frame[2] = first;
      if (profile) profile->lanes = (uint32_t)(frame[1] - first);
      vmEnter(orderedCode, frame);
      if (fault.failure.node >= 0) {
        orderedFailure = fault.failure;
        if (verbose) fprintf(stderr, "[wika] gpu CPU: ordered batch stopped at %s\n",
                             fault.failure.invalidElement == ABSENT ? "a bounds error" : "an invalid storage element");
        return true;
      }
    }
    if (verbose) fprintf(stderr, "[wika] gpu CPU: %s ordered GPU batches\n", profile ? "profiled" : "ran");
    return true;
  };
  if (ordered) return runOrdered();
  if (!code) return false;
  // Check all ranges before any worker or workgroup can write.
  if ((coordinates || threads > 1 || !snapshots.empty()) && vmEnter(code, frame) == ABSENT) return false;
  if (!snapshots.empty()) {
    struct Copy { size_t binding; V base; std::vector<W> bytes; };
    std::vector<Copy> copies;
    for (size_t i : snapshots) copies.push_back({i, values[2 * i]});
    for (uint64_t first = 0; first < count; first += lanes) {
      uint64_t end = std::min<uint64_t>(count, first + lanes);
      for (Copy& copy : copies) {
        size_t i = copy.binding, stride = bindings[i].layout.stride;
        uint64_t length = values[2 * i + 1], at = std::min(first, length) * stride, stop = std::min(end, length) * stride;
        size_t bytes = (size_t)(stop - at);
        copy.bytes.resize((bytes + sizeof(W) - 1) / sizeof(W));
        if (bytes) memcpy(copy.bytes.data(), (const void*)(uintptr_t)(copy.base + at), bytes);
        // The range still indexes with global invocation IDs.
        values[2 * i] = (V)(uintptr_t)copy.bytes.data() - at;
      }
      frame[1] = end, frame[2] = first;
      vmEnter(code, frame);
    }
    if (verbose) fprintf(stderr, "[wika] gpu CPU: ran compiled batches over overlapping storage\n");
    return true;
  }
#if GPU_THREADS
  if (threads > 1) {
    std::vector<CpuDispatchMeetings::Failure> failed(threads);
    std::vector<uint8_t> deferred(threads);
    VM* caller = vm;
    auto run = [&](uint32_t t) {
      uint64_t first = size * (workgroups * t / threads), end = size * (workgroups * (t + 1) / threads);
      if (coordinates) failed[t] = compiledWorkgroups(u, code, resources, first, end, size, subgroup);
      else {
        V range[8] = {table, end, first, subgroup, 0, config};
        vmEnter(code, range);
      }
    };
    auto part = [&](uint32_t t) {
      if (t && !enterCompiledWorker(caller)) { deferred[t] = 1; return; }
      run(t);
      if (t) vm = nullptr;
    };
    if (crewRun(threads, part)) {
      uint32_t workers = threads;
      for (uint32_t t = 1; t < threads; ++t)
        if (deferred[t]) run(t), --workers;
      for (const auto& failure : failed) failure.raise(u);
      if (verbose) fprintf(stderr, "[wika] gpu CPU: ran %u compiled dispatch ranges on %u workers\n", threads, workers);
      return true;
    }
  }
#else
  if (threads > 1) return false;
#endif
  if (coordinates) {
    compiledWorkgroups(u, code, resources, 0, count, size, subgroup).raise(u);
    if (verbose) fprintf(stderr, "[wika] gpu CPU: ran compiled workgroups with meetings\n");
    return true;
  }
  frame[2] = 0;
  if (!serial) {
    if (vmEnter(code, frame) != ABSENT) return true;
    return orderedCode && threads == 1 && runOrdered();
  }
  CpuDispatchMeetings ctx{u};
  frame[4] = (V)(uintptr_t)&ctx;
  if (vmEnter(code, frame) == ABSENT) return false;
  ctx.failure.raise(u);
  if (verbose) fprintf(stderr, "[wika] gpu CPU: ran compiled serial dispatch\n");
  return true;
}
V n_gpuDispatch(V f, V o) {
  if (!is(f, K::Fn)) ERR("@argument gpuDispatch(f, o): f is a gpu compute fn, got %s", typeName(f));
  CpuEntries cpu;
  std::shared_ptr<const Unit> p = gpuUnitOf(as<::Fn>(f)->name, &cpu);
  if (!p || p->fns.back().stage != GPU_COMPUTE) ERR("@argument gpuDispatch(): f is a gpu compute fn, got %s", symName(as<::Fn>(f)->name).c_str());
  scratchReset();
  if (!is(o, K::Map)) ERR("@argument gpuDispatch(f, o): o is a map ({workgroups, groups, ...}), got %s", typeName(o));
  const Unit& u = *p;
  const Fn& fn = u.fns.back();
  auto whole = [&](V v, double lo, double hi, const char* what) {
    if (!isNum(v) || num(v) != std::floor(num(v)) || num(v) < lo || num(v) > hi) ERR("@argument gpuDispatch(): %s is a whole number from %g to %g, got %s", what, lo, hi, toStr(v, true).c_str());
    return (uint32_t)num(v);
  };
  uint32_t count[3] = {1, 1, 1};
  V wg = opt(o, "workgroups");
  if (is(wg, K::List)) {
    if (as<List>(wg)->size() < 1 || as<List>(wg)->size() > 3) ERR("@argument gpuDispatch(): workgroups is a number, or a list of 1 to 3");
    for (size_t i = 0; i < as<List>(wg)->size(); i++) count[i] = whole(as<List>(wg)->v()[i], 0, 65535, "each of workgroups");
  } else count[0] = whole(wg, 0, 65535, "workgroups");
  V sg = opt(o, "subgroupSize");
  uint32_t subgroup = sg == NIL ? 32 : whole(sg, 1, 128, "subgroupSize");
  if (subgroup & (subgroup - 1)) ERR("@argument gpuDispatch(): subgroupSize is a power of 2 (4 to 128 on a GPU), got %u", subgroup);

  V groups = opt(o, "groups"), consts = opt(o, "consts");
  std::shared_ptr<const std::vector<std::string>> names;
  if (!is(groups, K::Map) && groups != NIL) names = gpuGroupNames(&f, 1, consts);
  static const std::vector<std::string> none;
  const std::vector<std::string>& bound = names ? *names : none;
  List* held = nullptr;  // the groups made here (workgroup memory, each thread's), which the GC keeps (o keeps those given)
  volatile V keepHeld = NIL;
  (void)keepHeld;
  auto hold = [&](V v) {
    if (!held) held = make<List>(), keepHeld = box(held);
    held->v().push_back(v);
    return v;
  };
  auto groupOf = [&](int t) -> V {
    const char* name = tyName(u, t);
    if (is(groups, K::Map)) {
      V g = opt(groups, name);
      if (g == NIL) ERR("@argument gpuDispatch(): groups has no %s", name);
      return g;
    }
    for (size_t i = 0; i < bound.size(); i++)
      if (bound[i] == name) {
        if (!is(groups, K::List) || i >= as<List>(groups)->size()) ERR("@argument gpuDispatch(): groups is a list of %ld groups (as g.compute's), got %s", (long)bound.size(), toStr(groups, true).c_str());
        return as<List>(groups)->v()[i];
      }
    return hold(box(make<Map>()));  // (a group it doesn't use)
  };

  // its arguments' words, but for its workgroup memory and its built-ins (set for each workgroup, and invocation)
  static TLS DispatchKeep* keepOf;
  if (!keepOf) keepOf = new DispatchKeep;
  DispatchKeep& keep = *keepOf;
  Run r0{u};
  std::vector<V>& gs0 = keep.groups;  // r0's groups
  gs0.clear(), r0.gs = &gs0;
  std::vector<W>& in = keep.in;
  in.clear();
  int computeIn = -1, subgroupIn = -1;
  std::vector<std::pair<int, int>>& shared = keep.shared;  // each workgroup memory group: its word, its group
  std::vector<std::pair<int, int>>& given = keep.given;    // each group given: its place in gs0, its group
  shared.clear(), given.clear();
  for (size_t i = 0; i < fn.types.size(); i++) {
    int t = fn.types[i], at = (int)in.size();
    in.resize(at + r0.words(t));
    if (isGroup(t) && u.groups[t - GROUP].workgroup()) {
      shared.push_back({at, t - GROUP});
      in[at] = (W)gs0.size(), gs0.push_back(NIL);
    } else if (isGroup(t)) {
      V g = groupOf(t);
      if (!is(g, K::Map)) ERR("@argument gpuDispatch(): a group (%s) is a map of its resources, got %s", tyName(u, t), typeName(g));
      given.push_back({(int)gs0.size(), t - GROUP});
      in[at] = (W)gs0.size(), gs0.push_back(g);
    } else if ((int)i == fn.immediate) {
      V c = opt(o, "immediates");
      if (c == NIL) ERR("@argument gpuDispatch(): %s's %s is an immediate<%s>: give its value in immediates", fn.name.c_str(), fn.params[i].c_str(), tyName(u, t));
      wordsOf(u, c, t, in.data() + at, [] { return std::string("immediates"); });
    } else if (fn.consts[i]) {
      V c = is(consts, K::Map) ? opt(consts, fn.params[i].c_str()) : NIL;
      if (c == NIL) ERR("@argument gpuDispatch(): %s's %s is const: give its value in consts", fn.name.c_str(), fn.params[i].c_str());
      wordsOf(u, c, t, in.data() + at, [&] { return "consts." + fn.params[i]; });
    } else if (!strcmp(tyName(u, t), "SubgroupIn")) subgroupIn = at;
    else computeIn = at;
  }

  bool meets = std::any_of(u.nodes.begin(), u.nodes.end(), [](const Node& n) { return isSync(n); });
  uint32_t sx = fn.size[0], sy = fn.size[1], size = sx * sy * fn.size[2];
  V lv = opt(o, "lanes");
  uint32_t gang = lv == NIL ? CPU_DISPATCH_LANES : whole(lv, 1, CPU_DISPATCH_LANES, "lanes");
  uint64_t workgroups = (uint64_t)count[0] * count[1] * count[2];

  // Who runs the workgroups: one thread, or (threads, the cores by default) several, each a range of them. Several only
  // where their storage resources are bytes, set where they are (a wika value set would be a new one, which only this
  // thread may make), and where there's enough to do.
  V tv = opt(o, "threads");
  uint32_t threads = tv == NIL ? 0 : whole(tv, 1, 256, "threads");
#if GPU_THREADS
  if (threads == 0) {
#if __wasm__
    long cores = hostCores();
#else
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    threads = (uint32_t)std::clamp<uint64_t>(workgroups * size / 4096, 1, (uint64_t)std::clamp(cores, 1L, 64L));
  }
#else
  threads = 1;
#endif
  threads = (uint32_t)std::min<uint64_t>(threads, std::max<uint64_t>(workgroups, 1));
  auto compiled = [&] {
    if (gang <= 1) return false;
    CpuDispatchMeetings::Failure orderedFailure;
    void* range = count[1] == 1 && count[2] == 1 ? cpu.range : nullptr;
    if ((range || cpu.ordered) &&
        compiledDispatch(u, range, cpu.ordered, false, workgroups, size, threads, subgroup, gang,
                         count, in.data(), gs0, given, orderedFailure)) {
      orderedFailure.raise(u);
      return true;
    }
    return cpu.serial &&
        compiledDispatch(u, cpu.serial, nullptr, true, workgroups, size, threads, subgroup, gang,
                         count, in.data(), gs0, given, orderedFailure);
  };
  bool profiling = opt(o, "profile") == TRUE_;
  if (!profiling && profilePass < 0 && compiled()) return NIL;
#if GPU_THREADS
  for (auto [gi, t] : given)  // (a uniform's map or a texture's image is read by name, which may make a value too)
    for (const Binding& b : u.groups[t].bindings) {
      V v;
      bool method = false;
      if (fieldOf(gs0[gi], intern(b.name), &v, &method) && !method && !is(v, K::Buf)) threads = 1;
    }
#endif
  if (profiling) threads = 1;
  static TLS GpuDetail* cdt;
  if (profiling) {
    if (!cdt) cdt = new GpuDetail;
    cdt->reset(u), cdt->invocations = workgroups * size;
    if (cpu.profiled && gang > 1 && !vm->txn && profilePass < 0 && (!WASM || !__atomic_load_n(&vm->poll, __ATOMIC_RELAXED))) {
      CpuDispatchMeetings::Failure failure;
      bool ran;
      {
        CpuOrderedProfile profile{cdt};
        ran = compiledDispatch(u, nullptr, cpu.profiled, false, workgroups, size, 1, subgroup, gang,
                               count, in.data(), gs0, given, failure, &profile);
      }
      failure.raise(u);
      if (ran) return detailReport(*cdt);
    }
  }
  DetailScope detail(profiling ? cdt : nullptr, nullptr);

  // a thread's groups: the call's, and workgroup memory of its own (zeroed for each workgroup it runs)
  using Own = DispatchOwn;
  std::vector<int>& typeAt = keep.typeAt;  // each group's type
  typeAt.assign(gs0.size(), -1);
  for (auto [gi, t] : given) typeAt[gi] = t;
  for (auto [at, gi] : shared) typeAt[in[at]] = gi;
  if (keep.owns.size() < threads) keep.owns.resize(threads);
  Own* owns = keep.owns.data();
  for (uint32_t t = 0; t < threads; t++) {
    Own& w = owns[t];
    w.groups.assign(gs0.begin(), gs0.end()), w.zero.clear();
    for (auto [at, gi] : shared) {
      V m = hold(workgroupOf(r0, u.groups[gi], NIL));
      w.groups[in[at]] = m;
      for (const Binding& b : u.groups[gi].bindings) {
        V v;
        bool method = false;
        fieldOf(m, intern(b.name), &v, &method);
        Buf* bytes = as<Buf>(v);
        w.zero.push_back({bytes->p, bytes->n * bufElem(bytes->et)});
      }
    }
  }
  if (threads > 1)
    for (uint32_t t = 0; t < threads; t++) {  // each resource a node reads, found here
      Own& w = owns[t];
      w.cache.assign(w.groups.size() * u.nodes.size(), NIL);
      for (size_t x = 0; x < u.nodes.size(); x++) {
        const Node& n = u.nodes[x];
        if (n.op != FIELD || n.nk < 1 || !isGroup(r0.at(r0.kid(n, 0)).ty)) continue;
        for (size_t g = 0; g < w.groups.size(); g++) {
          V v;
          bool method = false;
          if (typeAt[g] == r0.at(r0.kid(n, 0)).ty - GROUP && fieldOf(w.groups[g], intern(n.s), &v, &method) && !method) w.cache[g * u.nodes.size() + x] = v;
        }
      }
    }
  auto fresh = [](Own& w) { for (auto [p, n] : w.zero) memset(p, 0, n); };

  // workgroups w0 .. w1, in gangs of invocations (across workgroups, but for one whose memory is its own); a workgroup a
  // gang where they meet (at barriers, subgroups' operations), all its invocations there at once
  GpuStats* prof = profilePass >= 0 ? profileGpu(&u, fn.file, fn.name, fn.line) : nullptr;
  auto gangs = [&](Own& w, uint64_t w0, uint64_t w1, bool threaded) {
    Run r{u};
    r.gs = &w.groups, r.threaded = threaded, r.cache = threaded ? &w.cache : nullptr;
    int last = (int)u.fns.size() - 1, aw = r.argWords(last);
    uint64_t total = w1 * size;
    for (uint64_t g0 = w0 * size; g0 < total;) {
      uint64_t wg = g0 / size, end = std::min<uint64_t>(total, g0 + gang);
      if (!shared.empty() || meets) {
        end = std::min<uint64_t>(end, (wg + 1) * size);
        if (g0 % size == 0) fresh(w);
      }
      int n = (int)(end - g0);
      Tmp args((size_t)std::max(1, aw) * n), out((size_t)n);
      for (int k = 0; k < n; k++) {
        uint64_t gi = g0 + k, wi = gi / size;
        uint32_t l = (uint32_t)(gi % size), wx = (uint32_t)(wi % count[0]), wy = (uint32_t)(wi / count[0] % count[1]), wz = (uint32_t)(wi / ((uint64_t)count[0] * count[1]));
        for (int i = 0; i < aw; i++) args[(size_t)i * n + k] = in[i];
        if (computeIn >= 0) {
          uint32_t lx = l % sx, ly = l / sx % sy, lz = l / (sx * sy);
          args[(size_t)computeIn * n + k] = wx * sx + lx, args[(size_t)(computeIn + 1) * n + k] = wy * sy + ly;
          args[(size_t)(computeIn + 2) * n + k] = wz * fn.size[2] + lz, args[(size_t)(computeIn + 3) * n + k] = l;
        }
        if (subgroupIn >= 0) args[(size_t)subgroupIn * n + k] = l % subgroup, args[(size_t)(subgroupIn + 1) * n + k] = subgroup;
      }
      Gang g(u, r, n, prof);
      if (meets) g.sub = (int)subgroup;
      g.call(last, args.data(), n == 64 ? ~Gang::M(0) : (Gang::M(1) << n) - 1, out.data());
      g0 = end;
    }
  };
  // or an invocation at a time: those of a workgroup whose invocations meet run again and again, each up to the next
  // meeting (MeetingLane)
  auto alone = [&](Own& w, uint64_t w0, uint64_t w1, bool threaded) {
    TypeLayout layout{u};
    size_t iw = std::max<size_t>(1, in.size());  // each invocation's arguments' words
    w.ins.resize((size_t)size * iw);
    for (uint32_t l = 0; l < size; l++) std::copy(in.begin(), in.end(), w.ins.begin() + l * iw);
    if (meets && w.lanes.size() < size) w.lanes.resize(size);
    MeetingResults& met = w.met;
    for (uint64_t wi = w0; wi < w1; wi++) {
      uint32_t wx = (uint32_t)(wi % count[0]), wy = (uint32_t)(wi / count[0] % count[1]), wz = (uint32_t)(wi / ((uint64_t)count[0] * count[1]));
      fresh(w);  // this workgroup's memory
      if (prof) prof->invocations.fetch_add(size, std::memory_order_relaxed), prof->alone.fetch_add(size, std::memory_order_relaxed);
      for (uint32_t l = 0; l < size; l++) {
        W* a = w.ins.data() + l * iw;
        if (computeIn >= 0) {
          uint32_t lx = l % sx, ly = l / sx % sy, lz = l / (sx * sy);
          a[computeIn] = wx * sx + lx, a[computeIn + 1] = wy * sy + ly, a[computeIn + 2] = wz * fn.size[2] + lz, a[computeIn + 3] = l;
        }
        if (subgroupIn >= 0) a[subgroupIn] = l % subgroup, a[subgroupIn + 1] = subgroup;
      }
      auto run = [&](uint32_t l, MeetingLane* m, const MeetingResults* met) {
        Run r{u};
        r.gs = &w.groups, r.meet = m, r.met = met, r.inv = (int)l, r.threaded = threaded, r.cache = threaded ? &w.cache : nullptr;
        W out[1];
        r.call((int)u.fns.size() - 1, w.ins.data() + l * iw, out);
      };
      if (!meets) {  // none meet: one after another
        for (uint32_t l = 0; l < size; l++) run(l, nullptr, nullptr);
        continue;
      }
      met.clear();
      MeetingLane* lanes = w.lanes.data();
      for (uint32_t l = 0; l < size; l++) lanes[l].reads.clear();
      for (;;) {
        for (uint32_t l = 0; l < size; l++) {
          MeetingLane& m = lanes[l];
          m.read = 0, m.passed = 0, m.node = -1, m.args.clear();
          run(l, &m, &met);
        }
        int mismatch = -1;
        if (finishMeeting(layout, lanes, met, size, subgroup, mismatch) < 0) {
          if (mismatch >= 0) divergentMeeting(u, mismatch);
          break;
        }
      }
    }
  };
  bool ganged = (!meets || size <= gang) && gang > 1;
  auto runs = [&](Own& w, uint64_t w0, uint64_t w1, bool threaded) { ganged ? gangs(w, w0, w1, threaded) : alone(w, w0, w1, threaded); };
  if (threads <= 1) {
    runs(owns[0], 0, workgroups, false);
    return profiling ? detailReport(*cdt) : NIL;
  }
#if GPU_THREADS
  // each thread a range of workgroups, in order
  crewParts(threads, [&](uint32_t t) { runs(owns[t], workgroups * t / threads, workgroups * (t + 1) / threads, true); });
#endif
  return NIL;
}

static uint64_t compiledMap(const Unit& u, void* code, void* bitsCode, float* data, const W* rest, int each,
                            uint64_t elements, uint64_t first, uint64_t end, bool& usedBits) {
  const Fn& fn = u.fns.back();
  bool expanded = cpuExpanded(u, fn);
  V args[MAX_CPU_LEAVES]{}, rawArgs[MAX_CPU_LEAVES]{};
  auto prepare = [&](V* into, bool raw) {
    const W* word = rest + each;
    V* next = into + each;
    for (size_t i = 1; i < fn.types.size(); ++i) {
      if (!cpuLeaves(u, fn.types[i], [&](int t) {
        if (((!raw && t == F32) || t == F16) && std::isnan(F(*word))) return false;
        *next++ = cpuLeaf(raw && t == F32 ? U32 : t, isWide(t) ? U64of(word) : *word);
        word += isWide(t) ? 2 : 1;
        return true;
      })) return false;
    }
    return true;
  };
  bool normal = code && prepare(args, false), raw = bitsCode && prepare(rawArgs, true);
  if (!normal && !raw) return first;
  W staged[4 * CPU_DISPATCH_LANES];
  auto stage = [&](void* entry, V* into, bool bits, const float* begin, int count) {
    V result[4];
    bool frameEntry = bits || expanded;
    V frame[8] = {(V)(uintptr_t)into, (V)(uintptr_t)result, 1, 0, 0, (V)(uintptr_t)&u};
    for (int lane = 0; lane < count; ++lane) {
      for (int c = 0; c < each; ++c) {
        float value = begin[lane * each + c];
        if (!bits && std::isnan(value)) return false;
        into[c] = bits ? B(value) : box((double)value);
      }
      V value = vmEnter(entry, frameEntry ? frame : into);
      if (value == ABSENT) return false;
      for (int c = 0; c < each; ++c) {
        V item = frameEntry ? result[c] : value;
        if (bits) staged[lane * each + c] = (W)item;
        else {
          float x = (float)num(item);
          if (std::isnan(x)) return false;
          staged[lane * each + c] = B(x);
        }
      }
    }
    return true;
  };
  for (; first < end; ++first) {
    uint64_t offset = first * CPU_DISPATCH_LANES;
    int count = (int)std::min<uint64_t>(CPU_DISPATCH_LANES, elements - offset);
    float* begin = data + offset * each;
    if (!normal || !stage(code, args, false, begin, count)) {
      if (!raw || !stage(bitsCode, rawArgs, true, begin, count)) return first;
      usedBits = true;
    }
    // Publish only complete batches so either retry sees the same inputs.
    memcpy(begin, staged, sizeof(W) * count * each);
  }
  return first;
}

// gpuMap(f, data, args, o): f, a gpu fn (x: T, ...): T, over data (an f32s, T's numbers an element) in place, in
// gangs on the CPU, and natively on the cores (o nil, or {threads: n}; by the work if not given); args are f's other
// parameters, the same for every element. What g.map does on a GPU, where f is exact the same bits (std/gpu's placement runs it here).
V n_gpuMap(V f, V data, V args, V o) {
  V threadsV = is(o, K::Map) ? opt(o, "threads") : NIL;
  if (!is(f, K::Fn)) ERR("@argument gpuMap(f, data, args): f is a gpu fn, got %s", typeName(f));
  CpuEntries cpu;
  std::shared_ptr<const Unit> p = gpuUnitOf(as<::Fn>(f)->name, &cpu);
  if (!p || p->fns.back().stage != GPU_PLAIN) ERR("@argument gpuMap(): f is a gpu fn (not an entry), got %s", symName(as<::Fn>(f)->name).c_str());
  if (!is(data, K::Buf) || bufLive(data)->et != 'f') ERR("@argument gpuMap(f, data, args): data is an f32s, got %s", typeName(data));
  if (!is(args, K::List)) ERR("@argument gpuMap(f, data, args): args is a list, got %s", typeName(args));
  const Unit& u = *p;
  const Fn& fn = u.fns.back();
  int last = (int)u.fns.size() - 1;
  scratchReset();
  Run r0{u};
  int each = fn.types.empty() ? 0 : r0.words(fn.types[0]), aw = r0.argWords(last);
  if (!cpuMapSignature(fn))
    ERR("@argument gpuMap(): f is a gpu fn (x: T, ...): T, T a num, vec2f or vec4f; %s isn't", fn.name.c_str());
  List* a = as<List>(args);
  if (a->size() + 1 != fn.types.size()) ERR("@argument gpuMap(): %s takes %ld arguments after x, got %ld", fn.name.c_str(), (long)fn.types.size() - 1, (long)a->size());
  static TLS std::vector<W>* restOf;  // the other arguments' words, every lane's (kept: crewParts' threads reset scratch)
  if (!restOf) restOf = new std::vector<W>;
  std::vector<W>& rest = *restOf;
  rest.assign(std::max(1, aw), 0);
  for (size_t i = 1, at = each; i < fn.types.size(); at += r0.words(fn.types[i]), i++) {
    if (isGroup(fn.types[i])) ERR("@argument gpuMap(): %s takes a group (%s): run it with gpuDispatch", fn.name.c_str(), fn.params[i].c_str());
    wordsOf(u, a->v()[i - 1], fn.types[i], rest.data() + at, [&] { return "argument " + fn.params[i] + " of " + fn.name; });
  }
  Buf* b = bufLive(data);
  float* x = (float*)b->p;
  uint64_t n = b->n / each, gangs = (n + 63) / 64;
  GpuStats* prof = profilePass >= 0 ? profileGpu(&u, fn.file, fn.name, fn.line) : nullptr;
  // The crew cannot run a Wika safepoint. Loop kernels use their dedicated entry.
  void* code = cpuHasLoops(u) ? cpu.map : cpu.call;
  bool useCode = (code || cpu.rawCall) && !cpu.effects && profilePass < 0 && (!WASM || !__atomic_load_n(&vm->poll, __ATOMIC_RELAXED));
#if GPU_THREADS
  const VM* caller = vm;
#endif
  auto run = [&](uint64_t g0, uint64_t g1) {  // gangs g0 .. g1
    if (useCode) {
#if GPU_THREADS
      bool worker = vm == nullptr && enterCompiledWorker(caller);
#endif
      if (vm) {
        bool usedBits = false;
        uint64_t next = compiledMap(u, code, cpu.rawCall, x, rest.data(), each, n, g0, g1, usedBits);
        if (verbose && next != g0) fprintf(stderr, "[wika] gpu CPU: ran compiled map batches for %s\n", fn.name.c_str());
        if (verbose && usedBits) fprintf(stderr, "[wika] gpu CPU: ran raw map batches for %s\n", fn.name.c_str());
        g0 = next;
      }
#if GPU_THREADS
      if (worker) vm = nullptr;
#endif
      if (g0 == g1) return;
    }
    Run r{u};
    Tmp in((size_t)std::max(1, aw) * 64), out((size_t)each * 64);
    for (uint64_t g = g0; g < g1; g++) {
      uint64_t e0 = g * 64;
      int L = (int)std::min<uint64_t>(64, n - e0);
      for (int l = 0; l < L; l++) {
        for (int c = 0; c < each; c++) in[(size_t)c * L + l] = B(x[(e0 + l) * each + c]);
        for (int i = each; i < aw; i++) in[(size_t)i * L + l] = rest[i];
      }
      {
        Gang gang(u, r, L, prof);
        gang.call(last, in.data(), L == 64 ? ~Gang::M(0) : (Gang::M(1) << L) - 1, out.data());
      }
      for (int l = 0; l < L; l++)
        for (int c = 0; c < each; c++) x[(e0 + l) * each + c] = F(out[(size_t)c * L + l]);
    }
  };
  uint32_t threads = 1;
#if GPU_THREADS
  if (threadsV != NIL) {
    if (!isNum(threadsV) || num(threadsV) < 1 || num(threadsV) > 256 || num(threadsV) != std::floor(num(threadsV))) ERR("@argument gpuMap(): threads is a whole number from 1 to 256");
    threads = (uint32_t)num(threadsV);
  } else {
#if __wasm__
    long cores = hostCores();
#else
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    threads = (uint32_t)std::clamp<uint64_t>(n * each / 4096, 1, (uint64_t)std::clamp(cores, 1L, 64L));
  }
  threads = (uint32_t)std::min<uint64_t>(threads, std::max<uint64_t>(gangs, 1));
  if (threads > 1) {
    crewParts(threads, [&](uint32_t t) { run(gangs * t / threads, gangs * (t + 1) / threads); });
    return NIL;
  }
#else
  (void)threadsV;
#endif
  run(0, gangs);
  return NIL;
}

// gpuPack(f, "G.r", value): the bytes a GPU reads for resource r of group type G (a type of f's file, or one it
// imports), which f takes or a gpu fn it calls does: value laid out as WGSL lays out r's type (a storage list: a list of
// its elements). gpuUnpack(f, "G.r", bytes): the value back. "immediate" in place of G.r: f's immediate<T>, a T.
struct Res { std::shared_ptr<const Unit> unit; int ty; bool list; };
Res resOf(V f, V name, const char* who) {
  if (!is(f, K::Fn)) ERR("@argument %s(f, \"G.r\", ...): f is a gpu fn, got %s", who, typeName(f));
  if (!is(name, K::Str)) ERR("@argument %s(f, \"G.r\", ...): G.r names a group type's resource, got %s", who, typeName(name));
  Res r{gpuUnitOf(as<::Fn>(f)->name), VOID, false};
  if (!r.unit) ERR("@argument %s(): %s is not a gpu fn", who, symName(as<::Fn>(f)->name).c_str());
  std::string_view s = as<Str>(name)->sv();
  if (s == "immediate") {  // its immediate<T>: a T
    const Fn& top = r.unit->fns.back();
    if (top.immediate < 0) ERR("@argument %s(): %s takes no immediate<T>", who, symName(as<::Fn>(f)->name).c_str());
    r.ty = top.types[top.immediate];
    return r;
  }
  size_t dot = s.find('.');
  std::string_view g = dot == std::string_view::npos ? "" : s.substr(0, dot), b = dot == std::string_view::npos ? s : s.substr(dot + 1);
  for (const Group& gr : r.unit->groups)
    for (const Binding& x : gr.bindings)
      if (gr.name == g && x.name == b) {
        r.ty = x.ty, r.list = isArray(x.ty) && r.unit->arrays[x.ty - ARRAY].n == 0;
        return r;
      }
  std::string have;
  for (const Group& gr : r.unit->groups)
    for (const Binding& x : gr.bindings) have += (have.empty() ? "" : ", ") + gr.name + "." + x.name;
  ERR("@argument %s(): %s takes no %.*s (it takes %s)", who, symName(as<::Fn>(f)->name).c_str(), (int)s.size(), s.data(), have.empty() ? "no groups" : have.c_str());
}
V n_gpuPack(V f, V name, V value) {
  Res res = resOf(f, name, "gpuPack");
  const Unit& u = *res.unit;
  TypeLayout r{u};
  int t = res.list ? u.arrays[res.ty - ARRAY].elem : res.ty;
  std::string_view what = as<Str>(name)->sv();
  size_t n = 1;
  if (res.list) {
    if (!is(value, K::List)) ERR("@argument gpuPack(): %.*s is a list of %s, got %s", (int)what.size(), what.data(), tyName(u, t), typeName(value));
    n = as<List>(value)->size();
  }
  size_t each = res.list ? r.strideB(t) : r.sizeB(t);
  Buf* out = newBuf('b', n * each);
  volatile V keep = box(out);
  (void)keep;
  scratchReset();
  Tmp w(std::max(1, r.words(t)));
  for (size_t i = 0; i < n; i++) {
    wordsOf(u, res.list ? as<List>(value)->v()[i] : value, t, w.data(), [&] { return std::string(what) + (res.list ? "[" + std::to_string(i) + "]" : ""); });
    r.bytes(t, out->p + i * each, w.data(), false);
  }
  return box(out);
}
V n_gpuUnpack(V f, V name, V buf) {
  Res res = resOf(f, name, "gpuUnpack");
  const Unit& u = *res.unit;
  TypeLayout r{u};
  int t = res.list ? u.arrays[res.ty - ARRAY].elem : res.ty;
  if (!is(buf, K::Buf) || as<Buf>(buf)->et == 'd') ERR("@argument gpuUnpack(): its bytes are an f32s, u32s, i32s or u8s, got %s", typeName(buf));
  Buf* b = bufLive(buf);
  size_t bytes = b->n * bufElem(b->et), each = res.list ? r.strideB(t) : r.sizeB(t);
  if (!res.list && bytes < each) ERR("@argument gpuUnpack(): %s is %ld bytes, and these are %ld", toStr(name).c_str(), (long)each, (long)bytes);
  scratchReset();
  Tmp w(std::max(1, r.words(t)));
  if (!res.list) return r.bytes(t, b->p, w.data(), true), valueOf(u, t, w.data());
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (size_t i = 0; i < bytes / each; i++) {
    r.bytes(t, b->p + i * each, w.data(), true);
    volatile V v = valueOf(u, t, w.data());
    l->v().push_back((V)v);
  }
  return box(l);
}
// workgroupBarrier(), storageBarrier(), subgroupAdd(x), ...: a gpu compute fn's (Run::sync runs them there). Called
// anywhere else, an invocation is alone: a workgroup and a subgroup of one.
V n_barrier() { return NIL; }
V n_same(V x) { return x; }
V n_same2(V x, V) { return x; }
V n_elect() { return TRUE_; }
V n_filled(V x, float v) {  // x's shape (a number, or a vector), each number v
  if (!is(x, K::Vec)) return box((double)v);
  int n = as<::Vec>(x)->n();
  float c[F32_LANES];
  std::fill_n(c, n, v);
  return newVec(c, n, as<::Vec>(x)->half());
}
V n_none(V x) { return n_filled(x, 0); }  // an exclusive add's, of none before it
V n_ones(V x) { return n_filled(x, 1); }  // an exclusive product's
}  // namespace
uint64_t cpuScalarConstant(const Unit& u, int index) {
  const Node& n = u.nodes[index];
  if (isWide(n.ty)) return n.bits;
  double d = n.op == GVAR ? u.tables[n.a].vals[0] : n.op == LIT ? n.n : Run{u}.fold(index);
  if (n.ty == BOOL) return boxb(d != 0);
  if (n.ty == U32) return (uint32_t)(int64_t)d;
  if (n.ty == I32) return (uint64_t)(int64_t)(int32_t)(int64_t)d;
  float f = n.op == LIT || n.op == GVAR ? lit(d) : (float)d;
  return box((double)(n.ty == F16 ? F(roundHalf(B(f))) : f));
}
uint64_t cpuTableConstant(const Table& t, size_t index) {
  double d = t.vals[index];
  if (t.elem == U32) return (uint32_t)(int64_t)d;
  if (t.elem == I32) return (uint64_t)(int64_t)(int32_t)(int64_t)d;
  return box((double)lit(d));
}
int byteSize(const Unit& u, int t) { return TypeLayout{u}.sizeB(t); }
int cpuPackedFieldOffset(const Unit& u, int t, int field) { return TypeLayout{u}.fieldB(t, field); }
bool cpuPackedLayout(const Unit& u, int type, CpuPackedLayout& out) {
  TypeLayout layout{u};
  auto leaf = [&](int t, int offset) {
    if (out.leaves.size() == MAX_CPU_LEAVES) return false;
    out.leaves.push_back({t, offset});
    out.hasHalf |= t == F16;
    return true;
  };
  auto visit = [&](auto&& self, int t, int offset) -> bool {
    if (isAtomic(t)) {
      out.hasAtomic = true;
      return leaf(atomicOf(t), offset);
    }
    if (t == F32 || t == F16 || isInt(t) || isWide(t)) return leaf(t, offset);
    if (isVec(t)) {
      int type = elemOf(t), bytes = layout.sizeB(type);
      for (int i = 0; i < size(t); ++i) if (!leaf(type, offset + bytes * i)) return false;
    } else if (isMat(t)) {
      int column = vecOf(F32, size(t)), stride = layout.strideB(column);
      for (int i = 0; i < size(t); ++i) if (!self(self, column, offset + i * stride)) return false;
    } else if (isStruct(t)) {
      int fieldOffset = 0;
      for (const auto& f : u.structs[t - STRUCT].fields) {
        fieldOffset = TypeLayout::roundUp(layout.alignB(f.second), fieldOffset);
        if (!self(self, f.second, offset + fieldOffset)) return false;
        fieldOffset += layout.sizeB(f.second);
      }
    } else return false;
    return true;
  };
  if (!visit(visit, type, 0)) return false;
  out.stride = layout.strideB(type);
  return out.stride > 0 && !out.leaves.empty();
}
void frames(Unit& u) {
  TypeLayout r{u};
  for (Fn& f : u.fns) {
    f.frame.clear(), f.argWords = 0;
    int o = 0;
    for (auto& s : f.slots) f.frame.push_back(o), o += r.words(s.ty);
    f.frame.push_back(o);
    for (int t : f.types) f.argWords += r.words(t);
  }
}
}  // namespace gpu

V rt_gpuValue(V* args, uint64_t mode) {
  const auto& u = *(const gpu::Unit*)(uintptr_t)args[0];
  bool indexed = mode & gpu::CPU_VALUE_INDEXED, writing = mode & gpu::CPU_VALUE_WRITE;
  bool rawF32 = mode & gpu::CPU_VALUE_F32_BITS;
  int leaf = mode & gpu::CPU_VALUE_FIELD ? (int)args[5] : -1;
  int type = (int)(uint32_t)mode, site = (int)(mode >> gpu::CPU_VALUE_SITE_SHIFT) - 1;
  bool strict = site >= 0;
  const auto* field = strict ? &u.nodes[indexed ? u.kid(u.nodes[site], 0) : site] : nullptr;
  auto name = [&] { return gpu::Run{u}.what(*field) + (indexed ? "[i]" : ""); };
  auto* ctx = strict ? (gpu::CpuDispatchMeetings*)(uintptr_t)args[3] : nullptr;
  int lane = strict ? (int)args[4] : 0;
  auto* meeting = ctx && !ctx->fragmentDiscarded ? &ctx->lanes[lane] : nullptr;
  bool replaying = meeting && (size_t)meeting->passed < ctx->met.size();
  int valueType = gpu::isAtomic(type) ? gpu::atomicOf(type) : type;
  if (writing && ctx && (replaying || ctx->fragmentMuted(lane) || ctx->failure.node >= 0)) return NIL;
  if (!writing && replaying) {
    if (leaf >= 0) {
      args[0] = gpu::replayValue(*ctx, *meeting);
      return (V)(uintptr_t)args;
    }
    V* out = args;
    gpu::cpuLeaves(u, valueType, [&](int) {
      *out++ = gpu::replayValue(*ctx, *meeting);
      return true;
    });
    return (V)(uintptr_t)args;
  }
  V group = args[1], value = group;
  List* list = nullptr;
  size_t at = (size_t)args[2];
  if (indexed) {
    list = as<List>(value);
    if (at >= list->size()) {
      if (strict) gpu::Run::indexFail(u.fns.back(), u.nodes[site], "index %ld of a storage list of %ld", at, list->size());
      return ABSENT;
    }
    value = list->compact() ? boxb(list->bits[at]) : list->vals[at];
  } else if (strict) value = gpu::Run::field(group, intern(field->s));
  if (writing) {
    gpu::W words[2 * gpu::MAX_CPU_LEAVES], *out = words;
    V* parts = args + 5;
    auto append = [&](int t, uint64_t bits) {
      if (gpu::isWide(t)) gpu::put64(out, bits), out += 2;
      else *out++ = (gpu::W)bits;
    };
    auto input = [&](int t, V v) -> uint64_t { return rawF32 ? (uint32_t)v : gpu::gpuLeaf(t, v); };
    if (leaf >= 0) {
      int atLeaf = 0;
      auto replace = [&](int t, uint64_t bits) { append(t, atLeaf++ == leaf ? input(t, parts[1]) : bits); };
      gpu::readLeaves(u, value, type, name, replace);
    } else gpu::cpuLeaves(u, valueType, [&](int t) {
      append(t, input(t, *parts++));
      return true;
    });
    volatile V updated = gpu::Run{u}.update(value, type, words);
    if (indexed) list->v()[at] = updated;
    else if (updated != value) mapPut(as<Map>(group), field->s, updated);
    return NIL;
  }
  V* out = args;
  int atLeaf = 0;
  auto write = [&](int t, uint64_t bits) {
    if (leaf >= 0 && atLeaf++ != leaf) return;
    V v = gpu::cpuLeaf(rawF32 ? gpu::U32 : t, bits);
    *out++ = v;
    if (meeting) gpu::rememberValue(*meeting, v);
  };
  if (!gpu::readLeaves(u, value, (int)(uint32_t)mode, name, write, strict)) return ABSENT;
  return (V)(uintptr_t)args;
}

V rt_gpuSync(V* args, uint64_t mode) {
  if (mode == gpu::CPU_PROFILE_FLUSH) {
    ((gpu::CpuOrderedProfile*)(uintptr_t)args[0])->flush();
    return NIL;
  }
  if ((mode >> 32) == gpu::CPU_PROFILE_NODE >> 32) {
    ((gpu::CpuOrderedProfile*)(uintptr_t)args[0])->trace((int)(uint32_t)mode, (int)args[1],
                                                        (int)args[2], (int)args[3]);
    return NIL;
  }
  if ((mode >> 32) == gpu::CPU_PROFILE_LOOP >> 32) {
    ((gpu::CpuOrderedProfile*)(uintptr_t)args[0])->loop((int)(uint32_t)mode, args[1], (gpu::CpuProfileLoop)args[2]);
    return NIL;
  }
  if (mode < gpu::CPU_SYNC_WRITE && (mode & gpu::CPU_SYNC_ORDERED_BOUNDS) == gpu::CPU_SYNC_ORDERED_BOUNDS) {
    auto& fault = *(gpu::CpuOrderedFault*)(uintptr_t)args[0];
    if (args[3] < fault.order) {
      fault.order = args[3];
      int function = (int)((mode & ~(gpu::CPU_SYNC_ORDERED_BOUNDS | gpu::CPU_SYNC_ORDERED_TYPE)) >> 32);
      fault.failure = {(int)(uint32_t)mode, function, (uint32_t)args[1], (uint32_t)args[2]};
      if (mode & gpu::CPU_SYNC_ORDERED_TYPE) {
        const List* list = as<List>(args[1]);
        size_t index = args[2];
        fault.failure.invalidElement = list->compact() ? boxb(list->bits[index]) : list->vals[index];
      }
    }
    return NIL;
  }
  if (mode >> 62 == 1) {
    int op = mode & 255, type = mode >> 8 & 255, operands = mode >> 16 & 255;
    int width = gpu::isVec(type) ? gpu::size(type) : 1, leaf = gpu::isVec(type) ? gpu::elemOf(type) : type;
    gpu::W in[5], out[4]{};
    for (int i = 0; i < width; ++i) in[i] = (gpu::W)gpu::gpuLeaf(leaf, args[i]);
    if (operands == 2) in[width] = (gpu::W)args[width];
    const gpu::W* input = in;
    gpu::subgroupValue(op, type, width, width, &input, 1, 0, out);
    for (int i = 0; i < width; ++i) args[i] = gpu::cpuLeaf(leaf, leaf == gpu::F16 ? gpu::roundHalf(out[i]) : out[i]);
    return (V)(uintptr_t)args;
  }
  auto& ctx = *(gpu::CpuDispatchMeetings*)(uintptr_t)args[0];
  if (mode < gpu::CPU_SYNC_WRITE && (mode & gpu::CPU_SYNC_BOUNDS)) {
    ctx.failure = {(int)(uint32_t)mode, (int)((mode ^ gpu::CPU_SYNC_BOUNDS) >> 32), (uint32_t)args[2], (uint32_t)args[3]};
    return NIL;
  }
  int lane = (int)args[1];
  if (mode == gpu::CPU_SYNC_WRITE && ctx.fragmentDiscarded) return !ctx.fragmentMuted(lane);
  gpu::MeetingLane& m = ctx.lanes[lane];
  bool replaying = m.passed < (int)ctx.met.size();
  if (mode == gpu::CPU_SYNC_WRITE) return !replaying && ctx.failure.node < 0;
  if (mode == gpu::CPU_SYNC_READ) {
    if (replaying) return gpu::replayValue(ctx, m);
    gpu::rememberValue(m, args[2]);
    return args[2];
  }
  if (ctx.failure.node >= 0) return ABSENT;
  const gpu::Node& n = ctx.unit.nodes[(int)mode];
  if (replaying) {
    size_t at = (size_t)m.passed++;
    if (ctx.nodes[at] != (int)mode) {
      ctx.failure.node = ctx.nodes[at];
      return ABSENT;
    }
    if (n.ty != gpu::VOID) {
      const gpu::W* known = ctx.met.of(at, lane);
      size_t a = 0;
      gpu::cpuLeaves(ctx.unit, n.ty, [&](int type) {
        gpu::W bits = *known++;
        args[a++] = gpu::cpuLeaf(type, type == gpu::F16 ? gpu::roundHalf(bits) : bits);
        return true;
      });
    }
    return (V)(uintptr_t)args;
  }
  m.node = (int)mode;
  size_t a = 2;
  for (int i = 0; i < n.nk; ++i)
    gpu::cpuLeaves(ctx.unit, ctx.unit.nodes[ctx.unit.kid(n, i)].ty, [&](int type) {
      m.args.push_back((gpu::W)gpu::gpuLeaf(type, args[a++]));
      return true;
    });
  return ABSENT;
}

V rt_gpuDerivative(V* args, uint64_t mode) {
  const auto* context = (const gpu::CpuQuadTrace*)(uintptr_t)args[0];
  int inputs = mode >> 32 & 255, results = mode >> 40 & 255;
  if (!context) {
    std::fill_n(args, results, box(0.0));
    return (V)(uintptr_t)args;
  }
  int lane = (int)args[1];
  gpu::QuadTrace& trace = context->traces[lane];
  size_t i = trace.nodes.size();
  trace.nodes.push_back((int)(uint32_t)mode);
  for (int k = 0; k < inputs; ++k) trace.w.push_back(gpu::B((float)num(args[2 + k])));
  trace.at.push_back((int)trace.w.size());
  if (i >= context->known.size()) return ABSENT;
  const gpu::W* known = context->known.of(i, lane);
  for (int k = 0; k < results; ++k) args[k] = gpu::cpuLeaf(gpu::F32, known[k]);
  return (V)(uintptr_t)args;
}

V rt_gpuTexture(V* args, uint64_t mode) {
  if (mode & gpu::TEXTURE_LOOKUP) {
    if (!is(args[0], K::List)) return ABSENT;
    List* images = as<List>(args[0]);
    if (args[1] >= images->size()) return NIL;
    size_t at = (size_t)args[1];
    return images->compact() ? boxb(images->bits[at]) : images->vals[at];
  }
  int site = (int)(mode >> 32) - 1;
  const auto* u = site >= 0 ? (const gpu::Unit*)(uintptr_t)args[gpu::TEXTURE_CONTEXT_SLOT] : nullptr;
  auto name = [&](int position) {
    const gpu::Node& n = u->nodes[u->kid(u->nodes[site], position)];
    if (n.op == gpu::INDEX)
      return gpu::Run{*u}.what(u->nodes[u->kid(n, 0)]) + "[" + std::to_string(args[gpu::TEXTURE_INDEX_SLOT]) + "]";
    return gpu::Run{*u}.what(n);
  };
  auto badIndex = [&](gpu::TextureBounds kind, uint32_t a, uint32_t b) {
    int fn = u ? (int)args[gpu::TEXTURE_FN_SLOT] : -1;
    if (mode & gpu::TEXTURE_ORDERED) {
      auto& fault = *(gpu::CpuOrderedFault*)(uintptr_t)args[gpu::TEXTURE_FAULT_SLOT];
      uint64_t order = args[gpu::TEXTURE_ORDER_SLOT];
      if (order < fault.order) {
        fault.order = order;
        fault.failure = {.node = site, .function = fn, .index = a, .length = b, .texture = kind};
      }
    } else if (u) gpu::Run::indexFail(u->fns[fn], u->nodes[site], gpu::textureBoundsMessage(kind), a, b);
    return ABSENT;
  };
  gpu::Image image;
  int type = mode & (1 << 16) ? gpu::UTEXTURE : gpu::TEXTURE;
  if (args[0] == NIL && mode & gpu::TEXTURE_TABLE_SLOT) image = gpu::Run::blankImage();
  else if (!gpu::Run::readImage(args[0], type, image, [&] { return name(0); }, u != nullptr)) return ABSENT;
  int op = mode & 255;
  if (op == gpu::B_TLEVELS) return image.nlevels;
  if (op == gpu::B_TSIZE) {
    if (args[1] >= (V)image.nlevels) return badIndex(gpu::TextureBounds::Level, args[1], image.nlevels);
    int level = (int)args[1];
    return mode & (1 << 8) ? image.height(level) : image.width(level);
  }
  float value[4];
  if (op == gpu::B_TLOAD) {
    if (args[3] >= (V)image.nlevels) return badIndex(gpu::TextureBounds::Level, args[3], image.nlevels);
    int level = (int)args[3];
    if (args[1] >= (V)image.width(level) || args[2] >= (V)image.height(level))
      return badIndex(gpu::TextureBounds::Texel, args[1], args[2]);
    int x = (int)args[1], y = (int)args[2];
    if (type == gpu::UTEXTURE) {
      u32 texel;
      memcpy(&texel, image.levels[level] + ((size_t)y * image.width(level) + x) * 4, 4);
      return texel;
    }
    gpu::Run::texel(image, level, x, y, value);
  } else {
    gpu::Sampler sampler;
    if (!gpu::Run::readSampler(args[1], sampler, [&] { return name(1); }, u != nullptr)) return ABSENT;
    auto f = [&](int i) { return (float)num(args[i]); };
    float lod = -INFINITY;
    if (op == gpu::B_TSAMPLE_LEVEL) lod = f(4);
    else if (op == gpu::B_TSAMPLE_GRAD || mode & gpu::QUAD_GRADIENT) {
      lod = gpu::Run::lod(image, f(4), f(5), f(6), f(7));
      if (op == gpu::B_TSAMPLE_BIAS) lod += f(8);
    }
    else if (op == gpu::B_TSAMPLE_BIAS) lod += f(4);
    gpu::Run::sampled(image, sampler, f(2), f(3), lod, value);
  }
  // The result occupies the helper's four argument slots until the next call.
  int leaf = mode & gpu::TEXTURE_FLOAT_BITS ? gpu::U32 : gpu::F32;
  for (int i = 0; i < 4; ++i) args[i] = gpu::cpuLeaf(leaf, gpu::B(value[i]));
  return (V)(uintptr_t)args;
}

V rt_gpumath(V a, V b, V c, V op) {
  if (op & gpu::MATH_F32_BITS)
    return gpu::Run::arithBits((int)(op & 255), c != 0, (u32)a, (u32)b);
  if (op & gpu::MATH_F32_BUILTIN_BITS)
    return gpu::Run::mathBits((int)(op & 255), (u32)a, (u32)b, (u32)c);
  if (op == gpu::MATH_TABLE) {
    const auto& u = *(const gpu::Unit*)(uintptr_t)a;
    return gpu::cpuTableConstant(u.tables[(size_t)b], (size_t)c);
  }
  if (op == gpu::MATH_LOAD_HALF || op == gpu::MATH_STORE_HALF) {
    auto* p = (uint8_t*)(uintptr_t)a + b;
    uint16_t bits;
    if (op == gpu::MATH_STORE_HALF) {
      bits = gpu::halfOf((float)num(c));
      memcpy(p, &bits, sizeof bits);
      return NIL;
    }
    memcpy(&bits, p, sizeof bits);
    return gpu::cpuLeaf(gpu::F16, gpu::B(gpu::half(bits)));
  }
  if (op & gpu::MATH_CONVERT) {
    int from = (int)(op >> 8 & 255), to = (int)(op >> 16 & 255);
    gpu::W input[2], output[2];
    if (gpu::isWide(from)) gpu::put64(input, a);
    else input[0] = gpu::B((float)num(a));
    gpu::conv64(to, from, input, output);
    return gpu::isWide(to) ? gpu::U64of(output) : box((double)gpu::F(output[0]));
  }
  if (op & gpu::MATH_I32) return (V)(int64_t)(int32_t)gpu::Run::mathI32(op & 255, (u32)a, (u32)b, (u32)c);
  if (op == gpu::B_BITS) return gpu::B((float)num(a));
  if (op == gpu::B_FROM_BITS) return gpu::cpuLeaf(gpu::F32, (u32)a);
  if (op == gpu::B_COUNT_ONES) return std::popcount((u32)a);
  if (op == gpu::B_LEADING_ZEROS) return std::countl_zero((u32)a);
  double value = gpu::Run::mathF32((int)op, (float)num(a), (float)num(b), (float)num(c));
  return std::isnan(value) ? 0x7ff8000000000000ull : box(value);
}

void gpuEvalInit() {
  // Images and samplers look up these fields per sample. The client and compiler
  // reserve the same ids before either starts parsing or running source.
  for (const char* field : {"width", "height", "format", "levels", "filter", "mag", "min",
                            "mipmap", "address", "addressU", "addressV", "lodMin", "lodMax"})
    intern(field);
  native<gpu::n_evidenceIn>("gpu@evidenceIn"), native<gpu::n_evidence>("gpu@evidence");
  native<gpu::n_gpuCall>("gpu@call"), native<gpu::n_gpuCall0>("gpu@call0"), native<gpu::n_gpuCall1>("gpu@call1"),
      native<gpu::n_gpuCall2>("gpu@call2"), native<gpu::n_gpuCall3>("gpu@call3"), native<gpu::n_gpuCall4>("gpu@call4"),
      native<gpu::n_gpuCall5>("gpu@call5"), native<gpu::n_gpuPack>("gpuPack"), native<gpu::n_gpuUnpack>("gpuUnpack");
#if !__x86_64__  // (a native's arguments come in registers: System V has six)
  native<gpu::n_gpuCall6>("gpu@call6"), native<gpu::n_gpuCall7>("gpu@call7");
#endif
  native<gpu::n_gpuQuad>("gpuQuad"), native<gpu::n_gpuDraw>("gpuDraw"), native<gpu::n_gpuDispatch>("gpuDispatch");
  native<gpu::n_gpuMap>("gpuMap");
  native<gpu::n_barrier>("workgroupBarrier"), native<gpu::n_barrier>("storageBarrier"), native<gpu::n_elect>("subgroupElect");
  for (const char* n : {"subgroupAdd", "subgroupMul", "subgroupMin", "subgroupMax", "subgroupAnd", "subgroupOr", "subgroupXor",
                        "subgroupInclusiveAdd", "subgroupInclusiveMul", "subgroupAll", "subgroupAny", "subgroupBroadcastFirst"})
    native(n, callable<gpu::n_same>(), 1);
  for (const char* n : {"subgroupBroadcast", "subgroupShuffle", "subgroupShuffleXor", "subgroupShuffleUp", "subgroupShuffleDown"})
    native(n, callable<gpu::n_same2>(), 2);
  native<gpu::n_none>("subgroupExclusiveAdd"), native<gpu::n_ones>("subgroupExclusiveMul");
}
