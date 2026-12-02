// gpu fn: a top-level function the CPU and the GPU both run. Its source is read here into its typed form (gpu_ir.h),
// from which come both its WGSL, which std/gpu runs on the GPU, and its run on the CPU (gpu_eval.cpp), in f32 as the
// GPU computes. The translation takes the part of fut that means the same on both: f32 numbers, u32 and i32 whole
// numbers, bools, vectors (vec2f, vec3f, vec4f), matrices (mat2x2f, mat3x3f, mat4x4f), structs (a `type Name = {field:
// type, ...}` of the file), locals, local lists ([a, b, c], or f32s(n) u32s(n) i32s(n) of zeros: WGSL's array<T, n>),
// if / while / for over a range / match on a u32 or i32 (a switch), calls of other gpu fns of its
// file and of files it imports (x.name), sqrt, floor, int, unpack4x8unorm, f32Bits f32FromBits countOneBits
// countLeadingZeros (a word's bits), std/math's functions (mix and smoothstep
// too), the vector methods, and gpu vars (constant numbers and tables of them) of its file and its imports. An import's
// types (x.Name) are structs too. Anything else is a compile error naming what to write instead.
//
// Each expression has a type here, as in WGSL. A whole-number literal takes the type of what it meets (2 is 2.0 beside
// an f32, 2u beside a u32, 2i beside an i32). u32s stay u32 through & | ^ << >> + * % (wrapping past 2^32); i32s stay
// i32 through those and - (wrapping, >> keeping the sign, % taking the divisor's sign as fut's does); / ** and anything
// mixed with an f32 compute in f32, and an i32 doesn't meet a u32. Where a u32 or i32 is wanted (its parameter, var,
// result, a bitwise operand, an index) an f32 is converted with u32() or i32(), which drop its fraction and stay
// within its range; between u32 and i32 the bits stay the same.
//
// Vectors, matrices and structs are values. A gpu fn changes a vector in place only by v.x = e and v[i] = e on a local
// one, and a local list by a[i] = e. WGSL copies an array where fut shares a list, so a list is never copied, passed
// or returned: only indexed and measured (a.len()). A file's functions and gpu vars are named stem_name in WGSL (its file's name), so two files' translations go
// in one shader; structs keep their names, so hand-written WGSL beside them can use them. wgsl([f, g]) joins several
// translations, declaring once what they share.
//
// A group (type G = {u: uniform<T>, s: storage<list<T>>}) is a parameter's type: its resources are module-scope vars,
// G_name, so a fn taking it drops the parameter and reads them, and a call passes nothing for it. bindGroups numbers
// the groups of the fns in one shader and declares the vars, read_write where a fn of the shader sets them.
//
// An entry point (gpu vertex fn, gpu fragment fn, gpu compute(n) fn) is translated as any gpu fn, and beside it goes
// a wrapper, stem_name_main, with the stage's attribute: it takes the WGSL built-ins (and a vertex fn's varyings, as
// Name_io with @location fields), builds the built-in struct (VertexIn, FragmentIn, ComputeIn) and calls it.
#include "numeric.h"
#include "compile.h"
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>
#include <set>
#include <mutex>

namespace gpu {
void flow(Unit& u, GpuInfo& info, int stage, const std::function<void(const std::string&, int, int, const std::string&)>& fail);  // (gpu_flow.cpp)
void frames(Unit& u);  // (gpu_eval.cpp)
namespace {
const char* const MATH[] = {"acos", "asin", "atan", "atan2", "ceil", "cos", "exp", "log", "log2", "pow", "sin", "tan",
                            "trunc", "abs", "min", "max", "clamp", "sign", "fract"};
const int MATH_ARITY[] = {1, 1, 1, 2, 1, 1, 1, 1, 1, 2, 1, 1, 1, 1, 2, 2, 3, 1, 1};
const Builtin MATH_OP[] = {B_ACOS, B_ASIN, B_ATAN, B_ATAN2, B_CEIL, B_COS, B_EXP, B_LOG, B_LOG2, B_POW, B_SIN, B_TAN,
                           B_TRUNC, B_ABS, B_MIN, B_MAX, B_CLAMP, B_SIGN, B_FRACT};

std::string lit(double n) {
  char b[40];
  snprintf(b, sizeof b, "%.9g", n);
  std::string s = b;
  if (s.find_first_of(".en") == std::string::npos) s += ".0";
  return s;
}
bool whole(double n) { return n == std::trunc(n) && std::fabs(n) < 9007199254740992.0; }
bool isU32(double n) { return numeric::fits(n, numeric::U32); }
bool isI32(double n) { return numeric::fits(n, numeric::I32); }
// a gpu fn's type as the numeric rules know it (numeric.h), and back
numeric::Kind kindOf(int t) {
  namespace n = numeric;
  return t == gpu::F32 ? n::F32 : t == gpu::F16 ? n::F16 : t == gpu::U32 ? n::U32 : t == gpu::I32 ? n::I32 : t == gpu::U64 ? n::U64
       : t == gpu::I64 ? n::I64 : t == gpu::WHOLE ? n::LIT : n::OTHER;
}
int tyOf(numeric::Kind k) {
  namespace n = numeric;
  return k == n::F16 ? gpu::F16 : k == n::U32 ? gpu::U32 : k == n::I32 ? gpu::I32 : k == n::U64 ? gpu::U64 : k == n::I64 ? gpu::I64 : gpu::F32;
}
numeric::Op opOf(int t) {
  namespace n = numeric;
  switch (t) {
    case '+': return n::ADD; case '-': return n::SUB; case '*': return n::MUL; case '/': return n::DIV; case '%': return n::MOD;
    case '&': return n::AND; case '|': return n::OR; case '^': return n::XOR; case T_SHL: return n::SHL; case T_SHR: return n::SHR;
    default: return n::CMP;
  }
}
std::string u32Lit(double n) {
  char b[24];
  snprintf(b, sizeof b, "%.0fu", n);
  return b;
}
std::string i32Lit(double n) {
  char b[24];
  snprintf(b, sizeof b, "%.0fi", n);
  return b;
}
std::string intLit(double n, int ty) { return ty == I32 ? i32Lit(n) : u32Lit(n); }
// x as the nearest f16 (ties to even): 11 significant bits, subnormal below 2^-14, past 65504 infinite
double toHalf(double x) {
  if (!std::isfinite(x) || x == 0) return x;
  int e;
  std::frexp(x, &e);
  int q = std::max(e - 11, -24);  // the exponent of its last bit
  double h = std::ldexp(std::nearbyint(std::ldexp(x, -q)), q);
  return std::fabs(h) > 65504 ? std::copysign(INFINITY, x) : h;
}
// fut's % takes the sign of the divisor; WGSL's on i32s, the dividend's
const char* const IMOD = "fn fut_imod(a: i32, b: i32) -> i32 {\n  let r = a % b;\n  return select(r, r + b, r != 0i && ((r < 0i) != (b < 0i)));\n}\n";
const char* const INT32_CAST = R"WGSL(fn fut_u32_f32(x: f32) -> u32 {
  if !(x > 0.0) { return 0u; }
  if x >= 4294967296.0 { return 4294967295u; }
  return u32(x);
}
fn fut_i32_f32(x: f32) -> i32 {
  if x != x { return 0i; }
  if x <= -2147483648.0 { return -2147483647i - 1i; }
  if x >= 2147483648.0 { return 2147483647i; }
  return i32(x);
}
)WGSL";

const char* const TY_NAMES[] = {"f32", "u32", "bool", "vec2f", "vec3f", "vec4f", "mat2x2f", "mat3x3f", "mat4x4f", "f32", "a table", "nothing", "i32", "texture_2d<f32>", "sampler", "a table of textures", "atomic<u32>", "atomic<i32>", "f16", "vec2h", "vec3h", "vec4h", "texture_2d<u32>", "u64", "i64", "atomic<u64>", "atomic<i64>"};
// a type as WGSL writes it: a 64-bit whole number a vec2u, its atomic two atomic<u32>s
const char* wgslTy(const Unit& u, int t) { return isWide(t) ? "vec2u" : t == ATOMIC_U64 || t == ATOMIC_I64 ? "array<atomic<u32>, 2>" : tyName(u, t); }
// 64-bit whole numbers, which WGSL hasn't: a vec2u (low, high), done in u32s. Division by 0 gives the dividend (and
// % 0 gives 0), as WGSL's u32's; an i64's / is toward zero, its % floored (fut's). A float's conversion: toward zero,
// within range; to a float, f32(high) * 2^32 + f32(low).
const char* const INT64 = "fn fut_add64(a: vec2u, b: vec2u) -> vec2u { let lo = a.x + b.x; return vec2u(lo, a.y + b.y + select(0u, 1u, lo < a.x)); }\n"
  "fn fut_sub64(a: vec2u, b: vec2u) -> vec2u { return vec2u(a.x - b.x, a.y - b.y - select(0u, 1u, a.x < b.x)); }\n"
  "fn fut_neg64(a: vec2u) -> vec2u { return fut_sub64(vec2u(0u), a); }\n"
  "fn fut_mul32(a: u32, b: u32) -> vec2u {\n"
  "  let a0 = a & 0xffffu; let a1 = a >> 16u; let b0 = b & 0xffffu; let b1 = b >> 16u;\n"
  "  let p00 = a0 * b0; let p01 = a0 * b1; let p10 = a1 * b0; let p11 = a1 * b1;\n"
  "  let mid = (p00 >> 16u) + (p01 & 0xffffu) + (p10 & 0xffffu);\n"
  "  return vec2u((p00 & 0xffffu) | (mid << 16u), p11 + (p01 >> 16u) + (p10 >> 16u) + (mid >> 16u));\n"
  "}\n"
  "fn fut_mul64(a: vec2u, b: vec2u) -> vec2u { let p = fut_mul32(a.x, b.x); return vec2u(p.x, p.y + a.x * b.y + a.y * b.x); }\n"
  "fn fut_eq64(a: vec2u, b: vec2u) -> bool { return a.x == b.x && a.y == b.y; }\n"
  "fn fut_u64_lt(a: vec2u, b: vec2u) -> bool { return a.y < b.y || (a.y == b.y && a.x < b.x); }\n"
  "fn fut_i64_lt(a: vec2u, b: vec2u) -> bool { return bitcast<i32>(a.y) < bitcast<i32>(b.y) || (a.y == b.y && a.x < b.x); }\n"
  "fn fut_shl64(a: vec2u, n: u32) -> vec2u {\n"
  "  let s = n & 63u;\n"
  "  if s == 0u { return a; }\n"
  "  if s < 32u { return vec2u(a.x << s, (a.y << s) | (a.x >> (32u - s))); }\n"
  "  return vec2u(0u, a.x << (s - 32u));\n"
  "}\n"
  "fn fut_u64_shr(a: vec2u, n: u32) -> vec2u {\n"
  "  let s = n & 63u;\n"
  "  if s == 0u { return a; }\n"
  "  if s < 32u { return vec2u((a.x >> s) | (a.y << (32u - s)), a.y >> s); }\n"
  "  return vec2u(a.y >> (s - 32u), 0u);\n"
  "}\n"
  "fn fut_i64_shr(a: vec2u, n: u32) -> vec2u {\n"
  "  let s = n & 63u; let h = bitcast<i32>(a.y);\n"
  "  if s == 0u { return a; }\n"
  "  if s < 32u { return vec2u((a.x >> s) | (a.y << (32u - s)), bitcast<u32>(h >> s)); }\n"
  "  return vec2u(bitcast<u32>(h >> (s - 32u)), bitcast<u32>(h >> 31u));\n"
  "}\n"
  "fn fut_u64_divmod(a: vec2u, b: vec2u) -> array<vec2u, 2> {\n"
  "  if b.x == 0u && b.y == 0u { return array<vec2u, 2>(a, vec2u(0u)); }\n"
  "  var q = vec2u(0u); var r = vec2u(0u);\n"
  "  for (var i = 63u; i < 64u; i -= 1u) {\n"
  "    let over = r.y >> 31u;\n"
  "    r = fut_shl64(r, 1u);\n"
  "    if i >= 32u { r.x = r.x | ((a.y >> (i - 32u)) & 1u); } else { r.x = r.x | ((a.x >> i) & 1u); }\n"
  "    if over != 0u || !fut_u64_lt(r, b) {\n"
  "      r = fut_sub64(r, b);\n"
  "      if i >= 32u { q.y = q.y | (1u << (i - 32u)); } else { q.x = q.x | (1u << i); }\n"
  "    }\n"
  "  }\n"
  "  return array<vec2u, 2>(q, r);\n"
  "}\n"
  "fn fut_u64_div(a: vec2u, b: vec2u) -> vec2u { return fut_u64_divmod(a, b)[0]; }\n"
  "fn fut_u64_mod(a: vec2u, b: vec2u) -> vec2u { return fut_u64_divmod(a, b)[1]; }\n"
  "fn fut_i64_abs(a: vec2u) -> vec2u { return select(a, fut_neg64(a), bitcast<i32>(a.y) < 0i); }\n"
  "fn fut_i64_div(a: vec2u, b: vec2u) -> vec2u {\n"
  "  if b.x == 0u && b.y == 0u { return a; }\n"
  "  let q = fut_u64_divmod(fut_i64_abs(a), fut_i64_abs(b))[0];\n"
  "  return select(q, fut_neg64(q), (bitcast<i32>(a.y) < 0i) != (bitcast<i32>(b.y) < 0i));\n"
  "}\n"
  "fn fut_i64_mod(a: vec2u, b: vec2u) -> vec2u {\n"
  "  if b.x == 0u && b.y == 0u { return vec2u(0u); }\n"
  "  let na = bitcast<i32>(a.y) < 0i;\n"
  "  var r = fut_u64_divmod(fut_i64_abs(a), fut_i64_abs(b))[1];\n"
  "  if na { r = fut_neg64(r); }\n"
  "  if (r.x != 0u || r.y != 0u) && na != (bitcast<i32>(b.y) < 0i) { r = fut_add64(r, b); }\n"
  "  return r;\n"
  "}\n"
  "fn fut_i64_i32(x: i32) -> vec2u { return vec2u(bitcast<u32>(x), select(0u, 0xffffffffu, x < 0i)); }\n"
  "fn fut_u64_f32(f: f32) -> vec2u {\n"
  "  if f != f || f <= 0.0 { return vec2u(0u); }\n"
  "  if f >= 18446744073709551616.0 { return vec2u(0xffffffffu); }\n"
  "  let t = trunc(f); let h = floor(t / 4294967296.0);\n"
  "  return vec2u(u32(t - h * 4294967296.0), u32(h));\n"
  "}\n"
  "fn fut_i64_f32(f: f32) -> vec2u {\n"
  "  if f != f { return vec2u(0u); }\n"
  "  if f >= 9223372036854775808.0 { return vec2u(0xffffffffu, 0x7fffffffu); }\n"
  "  if f <= -9223372036854775808.0 { return vec2u(0u, 0x80000000u); }\n"
  "  let t = trunc(f); let m = abs(t); let h = floor(m / 4294967296.0);\n"
  "  let v = vec2u(u32(m - h * 4294967296.0), u32(h));\n"
  "  return select(v, fut_neg64(v), t < 0.0);\n"
  "}\n"
  "fn fut_f32_u64(a: vec2u) -> f32 {\n"
  "  if a.y == 0u { return f32(a.x); }\n"
  "  let shift = 40u - countLeadingZeros(a.y); var top = fut_u64_shr(a, shift).x;\n"
  "  let tail = fut_sub64(a, fut_shl64(vec2u(top, 0u), shift));\n"
  "  let midpoint = fut_shl64(vec2u(1u, 0u), shift - 1u);\n"
  "  if fut_u64_lt(midpoint, tail) || (fut_eq64(tail, midpoint) && (top & 1u) != 0u) { top += 1u; }\n"
  "  return f32(top) * bitcast<f32>((127u + shift) << 23u);\n"
  "}\n"
  "fn fut_f32_i64(a: vec2u) -> f32 {\n"
  "  let magnitude = fut_f32_u64(fut_i64_abs(a));\n"
  "  return select(magnitude, -magnitude, bitcast<i32>(a.y) < 0i);\n"
  "}\n";


// A gpu var as its translation reads it: its place among the unit's tables, and its shape (no dims: a number).
struct TableRef { std::string name; int index = 0, elem = F32; std::vector<uint32_t> dims; };
struct E { int x = -1; int t = F32; double n = 0; const TableRef* tab = nullptr; size_t depth = 0; bool adapt = false; };  // x: its node; adapt: a for's counter over literal bounds, whole, which meets a u32 or i32 as a literal would
struct Sig { std::vector<int> params; std::vector<std::string> names; std::vector<uint8_t> consts, uniforms; int result = VOID, imm = -1; Tok immAt{}; Tok uniAt{}; };

using Key = std::pair<const GpuFile*, size_t>;  // a file's i-th gpu fn, gpu var or type
struct GpuCtx {  // what one translation (a gpu fn and what it uses, from its file and the files it imports) works from
  const GpuModule& module;
  const GpuFail& failed;
  Unit u;
  std::map<Key, Sig> sigs;
  std::map<Key, TableRef> tables;
  std::map<Key, int> structOf;  // a type decl -> its struct's (or group's) type
  std::vector<Key> busy;        // the types being read, so a struct can't hold itself
  int stage = 0;                // the gpu fn being translated: its stage (compile.h's GpuStage)
  int at = -1;                  // where the token just read starts (a byte of its file's source): a new node's place
  std::vector<GpuInfo::Note> nums;  // each `num` read as a type or conversion: f32 in a gpu fn, which `fut check --fix` writes
  // VertexIn, FragmentIn, ComputeIn: what an entry point is given (compile.h's gpuInputShape, as structs)
  int input(const std::string& name) {
    for (size_t i = 0; i < u.structs.size(); i++) if (u.structs[i].name == name) return STRUCT + (int)i;
    Struct st{name, {}};
    if (name == "VertexIn") st.fields = {{"index", U32}, {"instance", U32}};
    else if (name == "FragmentIn") st.fields = {{"coord", V4}, {"front", BOOL}};
    else if (name == "SubgroupIn") st.fields = {{"id", U32}, {"size", U32}};
    else st.fields = {{"x", U32}, {"y", U32}, {"z", U32}, {"local", U32}};
    u.structs.push_back(std::move(st));
    return STRUCT + (int)u.structs.size() - 1;
  }
  // CompareExchangeU32, CompareExchangeI32: an atomic's compareExchange's result, {old, exchanged}
  int exchange(int et) {
    std::string name = et == I32 ? "CompareExchangeI32" : "CompareExchangeU32";
    for (size_t i = 0; i < u.structs.size(); i++) if (u.structs[i].name == name) return STRUCT + (int)i;
    u.structs.push_back({name, {{"old", et}, {"exchanged", BOOL}}});
    return STRUCT + (int)u.structs.size() - 1;
  }
  bool holdsAtomic(int t) const {  // an atomic, or a struct or list holding one: never a value (WGSL's rule)
    if (isAtomic(t)) return true;
    if (isArray(t)) return holdsAtomic(u.arrays[t - ARRAY].elem);
    if (isStruct(t)) for (auto& [_, ft] : u.structs[t - STRUCT].fields) if (holdsAtomic(ft)) return true;
    return false;
  }
  const Sig& sig(Key k);
  const TableRef& table(Key k);
  int strukt(Key k, const GpuFile& at, const Tok& from);  // its type: STRUCT + i, or GROUP + i
  int node(uint8_t op, int ty, std::initializer_list<int> kids, int line, int a = 0, int b = 0, double n = 0, std::string s = {}) {
    return node(op, ty, std::vector<int>(kids), line, a, b, n, std::move(s));
  }
  int node(uint8_t op, int ty, const std::vector<int>& kids, int line, int a = 0, int b = 0, double n = 0, std::string s = {}) {
    Node d;
    d.op = op, d.ty = ty, d.a = a, d.b = b, d.n = n, d.s = std::move(s), d.line = line, d.at = at;
    d.k = (int)u.kids.size(), d.nk = (int)kids.size();
    u.kids.insert(u.kids.end(), kids.begin(), kids.end());
    u.nodes.push_back(std::move(d));
    return (int)u.nodes.size() - 1;
  }
};
std::string wgslName(const GpuFile& f, int sym) { return f.stem + "_" + symName(sym); }

struct Tr {
  GpuCtx& sh;
  const GpuFile& home;  // the file whose source this reads
  Lexer lx;
  Tok cur, prev;
  struct Local { int sym, t; bool typed; int slot; bool cst = false; bool adapt = false; };  // cst: a const parameter; adapt: E's
  std::vector<std::vector<Local>> scopes;
  std::vector<std::pair<Key, Tok>> deps;  // the gpu fns it calls, and where it first does
  std::vector<Slot> slots;
  int result = VOID, tmp = 0;
  int arms = 0;  // match arms open inside the innermost loop: WGSL's break there would leave only the switch
  std::vector<std::pair<int, Tok>> exchanges;  // compareExchanges not yet a var's value (WGSL names its result's type in a let)

  [[noreturn]] void fail(const Tok& t, const std::string& m) { sh.failed(home, t.p, t.line, m), abort(); }
  void next() {
    prev = cur, cur = lx.next();
    if (prev.t) sh.at = (int)(prev.p - home.src);
    if (cur.t == T_ERR) fail(cur, lx.err);
  }
  void start(const GpuFnSrc& s) { lx.p = s.p, lx.line = s.line, lx.err = nullptr, next(); }
  bool at(int t) { return cur.t == t; }
  bool atKw(int k) { return cur.t == T_ID && cur.sym == k; }
  bool accept(int t) { return at(t) ? (next(), true) : false; }
  Tok peek() { Lexer s = lx; return s.next(); }
  void expect(int t) {
    if (!accept(t)) fail(cur, std::string("expected '") + (char)t + "'");
  }
  int ident() {
    if (!at(T_ID) || cur.sym < NKW) fail(cur, "expected a name");
    return next(), prev.sym;
  }
  Local* local(int s) {
    for (auto sc = scopes.rbegin(); sc != scopes.rend(); ++sc)
      for (auto& l : *sc) if (l.sym == s) return &l;
    return nullptr;
  }
  static std::string L(int s) { return "l_" + symName(s); }
  std::string tyName(int t) { return gpu::tyName(sh.u, t); }
  int slot(int s, int t) { return slots.push_back({L(s), t}), (int)slots.size() - 1; }
  int ln() { return prev.line; }
  template <class... A> int mk(uint8_t op, int ty, std::initializer_list<int> kids, A... a) { return sh.node(op, ty, kids, ln(), a...); }
  int mkLit(double n, int ty, bool paren = false) { return sh.node(LIT, ty, {}, ln(), paren, 0, n); }
  static constexpr int POSITIVE_INTEGER = 1, NEGATIVE_INTEGER = 2;
  E numberLiteral(const Tok& t, bool negative = false) {
    double value = negative ? -t.n : t.n;
    int ty = whole(value) ? WHOLE : F32;
    int at = mkLit(value, ty, negative);
    if (ty == WHOLE) return {at, ty, value};
    if (auto exact = numeric::integerLiteral({t.p, (size_t)t.len})) {
      sh.u.nodes[at].b = negative ? NEGATIVE_INTEGER : POSITIVE_INTEGER;
      sh.u.nodes[at].bits = *exact;
    }
    return {at, ty};
  }
  bool exactInteger(const E& e) const {
    const Node& n = sh.u.nodes[e.x];
    return n.op == LIT && n.b;
  }
  int mkLocal(const Local& l) { return sh.node(LOCAL, l.t, {}, ln(), l.slot); }

  // The file an import names (import "./x.fut" as x), if it has gpu fns, gpu vars or types.
  const std::string* alias(int s) {
    if (!home.aliases) return nullptr;
    auto it = home.aliases->find(s);
    return it == home.aliases->end() ? nullptr : &it->second;
  }
  const GpuFile* imported(int s) {
    const std::string* m = alias(s);
    return m ? sh.module(*m) : nullptr;
  }

  // `num` where a gpu fn means f32: a note, gpu-num, at the word (fut check --fix renames it)
  void numNote(const Tok& t) {
    GpuInfo::Note n;
    n.file = home.path, n.at = (int)(t.p - home.src), n.line = t.line, n.code = "gpu-num", n.severity = 3;
    n.message = "num is f32 in a gpu fn: write f32 (fut check --fix renames it)";
    for (auto& o : sh.nums) if (o.file == n.file && o.at == n.at) return;
    sh.nums.push_back(std::move(n));
  }

  int type() {
    Tok t = cur;
    int s = ident();
    const std::string& n = symName(s);
    if (at('.') && !cur.nl && peek().t == T_ID) {  // x.Name: a type of an imported file
      const GpuFile* g = imported(s);
      if (!g) fail(t, "a gpu fn's types are its file's and those of files it imports (import \"./x.fut\" as x), and " + n + " is not such an import");
      next();
      Tok f = cur;
      int ts = ident();
      for (size_t i = 0; i < g->types.size(); i++)
        if (g->types[i].sym == ts) return sh.strukt({g, i}, home, f);
      fail(f, n + " has no type " + symName(ts));
    }
    if (at('?') || at('|')) fail(cur, "a gpu fn's types are f32, u32, i32, bool, vectors, matrices and the file's structs (no ? or |)");
    if (n == "atomic" && at('<') && !cur.nl) {  // atomic<u32>, atomic<i32>: a storage buffer's or workgroup memory's, set by its methods
      next();
      Tok et = cur;
      int e = type();
      if (e != U32 && e != I32 && !isWide(e)) fail(et, "an atomic holds a u32, an i32, a u64 or an i64 (atomic<u32>), not " + tyName(e));
      closeAngle();
      return e == I32 ? ATOMIC_I32 : e == U64 ? ATOMIC_U64 : e == I64 ? ATOMIC_I64 : ATOMIC_U32;
    }
    if (n == "num" || n == "f32") return n == "num" ? numNote(t) : void(), F32;
    if (n == "f16") return F16;
    if (n == "vec2h" || n == "vec3h" || n == "vec4h") return V2H + (n[3] - '2');
    if (n == "u32") return U32;
    if (n == "i32") return I32;
    if (n == "u64") return U64;
    if (n == "i64") return I64;
    if (n == "bool") return BOOL;
    if (n == "vec2f" || n == "vec3f" || n == "vec4f") return V2 + (n[3] - '2');
    if (n == "mat2x2f" || n == "mat3x3f" || n == "mat4x4f") return M2 + (n[3] - '2');
    for (size_t i = 0; i < home.types.size(); i++)
      if (home.types[i].sym == s) return sh.strukt({&home, i}, home, t);
    if (gpuInputShape(n)) return sh.input(n);
    fail(t, "a gpu fn's types are f32, u32, i32, f16, bool, vec2f/3f/4f, vec2h/3h/4h, mat2x2f/3x3f/4x4f and types of {fields} (the file's, or x.Name of an import), not " + n);
  }

  // e as a want: a whole literal becomes any kind of number, and the kinds of number become each other (see the top)
  bool flit(const E& e) { return e.t == F32 && sh.u.nodes[e.x].op == LIT; }  // an f32 literal (which an f16 makes an f16)
  int half(double n, bool paren, const Tok& t) {  // an f16 literal
    double h = toHalf(n);
    if (std::isinf(h)) fail(t, lit(n) + " is past an f16's range (65504 at most)");
    return mkLit(h, F16, paren);
  }
  int to(const E& e, int want, const Tok& t) {
    if (e.t == want && want != TABLE) return e.x;
    if (e.adapt && (isInt(want) || isWide(want) || want == F16)) return mk(CONV, want, {e.x});  // (a counter: whole)
    if (e.t == WHOLE && sh.u.nodes[e.x].op == SELECT && want != WHOLE) {  // c ? 1 : 0: each side a literal of what it meets
      int c = sh.u.kid(sh.u.nodes[e.x], 0), a = sh.u.kid(sh.u.nodes[e.x], 1), b = sh.u.kid(sh.u.nodes[e.x], 2);
      auto side = [&](int x) { const Node& n = sh.u.nodes[x]; return E{x, WHOLE, n.op == LIT ? n.n : NAN}; };
      int ax = to(side(a), want, t), bx = to(side(b), want, t);
      return mk(SELECT, want, {c, ax, bx});
    }
    if (want == F32 && e.t == WHOLE) return mkLit(e.n, F32);
    if (want == F16 && (e.t == WHOLE || flit(e))) return half(sh.u.nodes[e.x].n, sh.u.nodes[e.x].a, t);
    if (isVec(want) && isVec(e.t) && size(want) == size(e.t))  // between vec2f and vec2h ...: each component converted
      return sh.node(BUILTIN, want, {e.x}, ln(), (int)B_VEC, 0, 0, tyName(want));
    if (want == U32 && e.t == WHOLE) {
      if (!isU32(e.n)) fail(t, lit(e.n) + " is not a u32 (a whole number from 0 to 4294967295)");
      return mkLit(e.n, U32);
    }
    if (want == I32 && e.t == WHOLE) {
      if (!isI32(e.n)) fail(t, std::to_string((long long)e.n) + " is not an i32 (a whole number from -2147483648 to 2147483647)");
      return mkLit(e.n, I32);
    }
    if (isWide(want) && (e.t == WHOLE || exactInteger(e))) {
      const Node& n = sh.u.nodes[e.x];
      bool negative = e.t == WHOLE ? e.n < 0 : n.b == NEGATIVE_INTEGER;
      uint64_t magnitude = e.t == WHOLE ? (uint64_t)std::fabs(e.n) : n.bits;
      if (want == U64 ? negative : negative ? magnitude > (1ull << 63) : magnitude >> 63)
        fail(t, (negative ? "-" : "") + std::to_string(magnitude) +
            (want == U64 ? " is not a u64 (a whole number from 0 to 2^64 - 1)" : " is not an i64 (a whole number from -2^63 to 2^63 - 1)"));
      int at = mkLit(n.n, want);
      sh.u.nodes[at].bits = negative ? 0 - magnitude : magnitude;
      return at;
    }
    if (isWide(want) || isWide(e.t)) {  // between them and u32s, i32s and f32s (not f16s)
      int o = isWide(want) ? e.t : want;
      if (o == F32 || isInt(o) || isWide(o)) return mk(CONV, want, {e.x});
      fail(t, "expected " + tyName(want) + ", got " + tyName(e.t) + (o == F16 ? " (a u64 or i64 meets f16s by way of an f32)" : ""));
    }
    if (isInt(want)) {  // a quotient of whole numbers, wanted whole: their whole division (as u32(a / b) in fut), not an f32's
      const Node& n = sh.u.nodes[e.x];
      if (n.op == BIN && n.s == "/" && n.ty == F32) {
        int k[2];
        for (int i = 0; i < 2; i++) {
          const Node& x = sh.u.nodes[sh.u.kid(n, i)];
          if (x.op == CONV && sh.u.nodes[sh.u.kid(x, 0)].ty == want) k[i] = sh.u.kid(x, 0);
          else if (x.op == LIT && x.ty == F32 && x.n == std::floor(x.n) && (want == U32 ? isU32(x.n) : isI32(x.n))) k[i] = mkLit(x.n, want);
          else k[i] = -1;
        }
        if (k[0] >= 0 && k[1] >= 0 && sh.u.nodes[k[0]].op + sh.u.nodes[k[1]].op != 2 * LIT) return mk(BIN, want, {k[0], k[1]}, (int)'/', 0, 0.0, std::string("/"));
      }
    }
    if ((want == F32 || want == F16 || isInt(want)) && (e.t == F32 || e.t == F16 || isInt(e.t))) return mk(CONV, want, {e.x});
    if (e.t == TABLE) fail(t, e.tab->name + " is a table: index it (" + e.tab->name + "[i])");
    fail(t, "expected " + (want == WHOLE ? std::string("a number") : tyName(want)) + ", got " + tyName(e.t));
  }
  void num(const E& e, const Tok& t) {  // a scalar, as arithmetic takes it
    if (!isScalar(e.t) && !isWide(e.t)) to(e, F32, t);
  }
  // The kind of number two scalars meet in: f16 if either is (and the other is no f32 but a literal), else f32 if either
  // is, else i32 or u32 if either is (not both), else f32.
  int kind(const E& l, const E& r, const Tok& op) {
    auto operand = [&](const E& e, const E& other) {
      return numeric::Operand{kindOf(e.adapt || (isWide(other.t) && exactInteger(e)) ? WHOLE : e.t), flit(e)};
    };
    numeric::Meet m = numeric::meet(operand(l, r), operand(r, l));
    if (m.clash == numeric::WIDE_MIX) {
      int w = isWide(l.t) ? l.t : r.t, o = isWide(l.t) ? r.t : l.t;
      fail(op, "a " + tyName(w) + " and a " + tyName(o) + " don't mix: make one the other's kind (var k: " + tyName(w) + " = x)");
    }
    if (m.clash == numeric::SIGN_MIX) fail(op, "an i32 and a u32 don't mix: make one the other's kind (var k: i32 = u)");
    if (m.clash == numeric::FLOAT_MIX) {
      int i = isInt(l.t) ? l.t : r.t;
      fail(op, std::string("@mix ") + (i == U32 ? "a u32" : "an i32") + " and an f32 don't mix: convert one (f32(k), or " + tyName(i) + "(x), which truncates)");
    }
    return tyOf(m.k);
  }

  // ---- statements ----
  int block() {
    expect('{');
    scopes.emplace_back();
    std::vector<int> ss;
    while (!accept('}')) {
      if (at(T_EOF)) fail(cur, "expected '}'");
      if (int s = stmt(); s >= 0) ss.push_back(s);
      if (!exchanges.empty()) fail(exchanges[0].second, "compareExchange() is a var's value: var r = a.compareExchange(cmp, v), then r.old and r.exchanged");
    }
    scopes.pop_back();
    return sh.node(BLOCK, VOID, ss, ln());
  }
  int loopBody() {
    int outer = arms;
    arms = 0;
    int b = block();
    arms = outer;
    return b;
  }
  int cond() {
    Tok t = cur;
    E c = expr();
    if (c.t != BOOL) fail(t, "a gpu fn's conditions are bools, not " + tyName(c.t) + ": compare (x != 0)");
    return c.x;
  }
  // match k { 0 { } 1, 2 { } 4..8 { } else { } }: WGSL's switch, on a u32, each range listed out as its cases
  int match() {
    next();
    Tok st = cur;
    E v = expr();
    if (v.t != U32 && v.t != I32 && v.t != WHOLE)
      fail(st, "a gpu fn matches a u32 or an i32 (WGSL's switch), not " + tyName(v.t) + (v.t == F32 ? ": declare it u32 (var k: u32 = ...)" : ""));
    int vt = v.t == I32 ? I32 : U32;
    std::vector<int> kids{to(v, vt, st)};
    expect('{');
    std::vector<double> seen;
    bool otherwise = false;
    while (!accept('}')) {
      if (at(T_EOF)) fail(cur, "expected '}'");
      if (atKw(K_else)) {
        next(), arms++;
        int b = block();
        arms--, otherwise = true;
        kids.push_back(sh.node(ARM, VOID, {b}, ln(), 0, -1));
        if (!accept('}')) fail(cur, "the else arm is the last arm of a match: expected '}'");
        break;
      }
      int first = (int)sh.u.vals.size();
      do {
        Tok where = cur;
        auto number = [&] {
          bool neg = accept('-');
          if (!at(T_NUM)) fail(cur, "a gpu fn's match has arms of numbers (1), several (1, 2) and ranges (1..4), then else");
          next();
          return neg ? -prev.n : prev.n;
        };
        double a = number(), b = a + 1;
        if (accept(T_DOTDOT)) b = number();
        if (vt == U32 && (!isU32(a) || !isU32(b - 1) || b <= a))
          fail(where, "a u32 matches whole numbers from 0 to 4294967295, and a range a..b holds a up to, not including, b");
        if (vt == I32 && (!isI32(a) || !isI32(b - 1) || b <= a))
          fail(where, "an i32 matches whole numbers from -2147483648 to 2147483647, and a range a..b holds a up to, not including, b");
        if (b - a > 256) fail(where, "a range in a gpu fn's match holds at most 256 numbers: WGSL lists each as a case");
        for (double x = a; x < b; x++) {
          if (std::find(seen.begin(), seen.end(), x) != seen.end()) fail(where, "an earlier arm of this match already holds " + intLit(x, vt));
          seen.push_back(x), sh.u.vals.push_back(x);
        }
      } while (accept(','));
      int count = (int)sh.u.vals.size() - first;
      arms++;
      int b = block();
      arms--;
      kids.push_back(sh.node(ARM, VOID, {b}, ln(), first, count));
    }
    return sh.node(SWITCH, VOID, kids, st.line, 0, otherwise);
  }
  // f32s(n), u32s(n), i32s(n): n zeros
  bool zerosAt() {
    if (!at(T_ID) || local(cur.sym) || peek().t != '(') return false;
    const std::string& n = symName(cur.sym);
    return n == "f32s" || n == "u32s" || n == "i32s";
  }
  int arrayOf(int elem, uint32_t n) {
    auto& as = sh.u.arrays;
    for (size_t i = 0; i < as.size(); i++) if (as[i].elem == elem && as[i].n == n) return ARRAY + (int)i;
    as.push_back({elem, n, "array<" + std::string(wgslTy(sh.u, elem)) + (n ? ", " + std::to_string(n) : std::string()) + ">"});
    return ARRAY + (int)as.size() - 1;
  }
  // A local list: [a, b, c] (of elem, if given) or n zeros
  E array(int elem, const Tok& t) {
    const uint32_t MAX = 65536;
    if (zerosAt()) {
      const std::string fn = symName(cur.sym);
      int et = fn == "f32s" ? F32 : fn == "u32s" ? U32 : I32;
      if (elem >= 0 && elem != et) fail(cur, "this var is a list<" + tyName(elem) + ">, and " + fn + "() makes " + tyName(et) + "s");
      next(), next();
      Tok nt = cur;
      if (!accept(T_NUM) || !whole(prev.n) || prev.n < 1 || prev.n > MAX) fail(nt, fn + "() in a gpu fn takes how many, a whole number from 1 to " + std::to_string(MAX) + ", written out");
      double n = prev.n;
      expect(')');
      int ty = arrayOf(et, (uint32_t)n);
      return {sh.node(ARRAY_, ty, {}, t.line), ty};
    }
    if (!accept('[')) fail(cur, "a list var's value is a list, [a, b, c], or f32s(n), u32s(n) or i32s(n) of zeros");
    std::vector<std::pair<E, Tok>> es;
    while (!accept(']')) {
      if (at(T_EOF)) fail(cur, "expected ']'");
      Tok at0 = cur;
      es.push_back({value(elem), at0});
      if (!accept(',') && !at(']')) fail(cur, "expected ',' or ']'");
    }
    if (es.empty()) fail(t, "a gpu fn's list has something in it: f32s(n) for n zeros");
    if (es.size() > MAX) fail(t, "a gpu fn's list holds at most " + std::to_string(MAX));
    int et = elem;
    if (et < 0) {  // the first element's type (a whole number's f32), or the kind the numbers meet in
      et = es[0].first.t == WHOLE ? F32 : es[0].first.t;
      if (isScalar(et)) for (auto& [e, at0] : es) if (isScalar(e.t)) et = kind({-1, et}, e, at0);
    }
    if (et == TABLE || et == VOID || isArray(et) || isGroup(et) || sh.holdsAtomic(et)) fail(es[0].second, "a gpu fn's list holds numbers, bools, vectors, matrices or structs");
    std::vector<int> xs;
    for (auto& [e, at0] : es) xs.push_back(to(e, et, at0));
    int ty = arrayOf(et, (uint32_t)es.size());
    return {sh.node(ARRAY_, ty, xs, t.line), ty};
  }
  static int compound(int op) { return op == T_ADDEQ ? '+' : op == T_SUBEQ ? '-' : op == T_MULEQ ? '*' : '/'; }
  int stmt() {
    Tok t = cur;
    if (accept(';')) return -1;  // as on the CPU, a ; separates statements on one line
    if (atKw(K_var)) {
      next();
      Tok n = cur;
      int s = ident();
      int ty = -1, elem = -1;
      bool uni = false;  // var x: uniform<T> = e: e, and what it is set to after, the same for every invocation
      if (accept(':')) {
        if (at(T_ID) && symName(cur.sym) == "uniform" && peek().t == '<') {
          next(), next(), uni = true;
          if (at(T_ID) && symName(cur.sym) == "list" && peek().t == '<') fail(cur, "uniform<T> holds a number, a vector, a matrix or a struct, not a list: declare the list plainly");
          ty = type();
          closeAngle();
        } else if (at(T_ID) && symName(cur.sym) == "list" && peek().t == '<') {  // var a: list<T> = [...]
          next(), next();
          elem = type();
          if (!accept('>')) fail(cur, "expected '>': a gpu fn's list holds numbers, bools, vectors, matrices or structs");
        } else ty = type();
      }
      if (!accept('=')) fail(n, "a var in a gpu fn needs a value: var " + symName(s) + " = ...");
      Tok vt = cur;
      if (elem >= 0 || at('[') || zerosAt()) {  // a list: WGSL's array<T, n>
        E e = array(elem, vt);
        int sl = slot(s, e.t);
        scopes.back().push_back({s, e.t, true, sl});
        return sh.node(VAR, e.t, {e.x}, t.line, sl);
      }
      if (ty >= 0 && sh.holdsAtomic(ty)) fail(vt, tyName(ty) + " holds atomics, which are a storage buffer's or workgroup memory's, never a local's");
      E e = value(ty);
      if (!exchanges.empty() && exchanges.back().first == e.x) exchanges.pop_back();
      bool typed = ty >= 0;
      if (!typed) ty = e.t == WHOLE ? F32 : e.t;
      if (ty == TABLE) fail(vt, e.tab->name + " is a table: a local holds one of its numbers (" + e.tab->name + "[i])");
      if (ty == VOID) fail(vt, "this gpu fn returns nothing: a var needs a value");
      if (isGroup(ty)) fail(vt, groupUse(ty));
      if (isResource(ty)) fail(vt, resourceUse(e.x));
      int v = to(e, ty, vt);
      int sl = slot(s, ty);
      slots[sl].uniform = uni;
      scopes.back().push_back({s, ty, typed, sl});
      return sh.node(VAR, ty, {v}, t.line, sl);
    }
    if (atKw(K_if)) {
      next();
      std::vector<int> kids{cond()};
      kids.push_back(block());
      bool otherwise = false;
      while (atKw(K_else)) {
        next();
        if (!atKw(K_if)) { kids.push_back(block()), otherwise = true; break; }
        next();
        kids.push_back(cond());
        kids.push_back(block());
      }
      return sh.node(IF, VOID, kids, t.line, 0, otherwise);
    }
    if (atKw(K_while)) {
      next();
      int c = cond();
      return sh.node(WHILE, VOID, {c, loopBody()}, t.line);
    }
    if (atKw(K_for)) {
      next();
      int s = ident();
      if (!atKw(K_in)) fail(cur, "expected 'in'");
      next();
      Tok at0 = cur;
      E ea = expr();
      if (!accept(T_DOTDOT)) fail(cur, "a gpu fn loops over a range: for i in a..b");
      Tok at1 = cur;
      E eb = expr();
      // the counter's type: its bounds' (a u32 or an i32 if either is), else f32
      int ct = isInt(ea.t) || isInt(eb.t) ? (num(ea, at0), num(eb, at1), kind(ea, eb, at1)) : F32;
      int a = to(ea, ct, at0), b = to(eb, ct, at1), end = tmp++;
      int sl = slot(s, ct);
      scopes.push_back({{s, ct, true, sl, false, ea.t == WHOLE && eb.t == WHOLE}});
      int body = loopBody();
      scopes.pop_back();
      return sh.node(FOR, ct, {a, b, body}, t.line, sl, end);  // (ty: the counter's)
    }
    if (atKw(K_return)) {
      next();
      bool value = !(at('}') || cur.nl || at(T_EOF));
      if (value && result == VOID) fail(t, "this gpu fn returns nothing: give it a result type to return a value");
      if (!value && result != VOID) fail(t, "this gpu fn returns " + tyName(result) + ": return a value");
      if (!value) return sh.node(RETURN, VOID, {}, t.line);
      Tok vt = cur;
      int v = to(this->value(result), result, vt);
      return sh.node(RETURN, VOID, {v}, t.line);
    }
    if (at(T_ID) && symName(cur.sym) == "discard" && !local(cur.sym)) {  // no pixel: a fragment's, as in WGSL
      if (sh.stage == GPU_VERTEX || sh.stage == GPU_COMPUTE)
        fail(t, std::string("discard is a fragment's: this is a gpu ") + (sh.stage == GPU_VERTEX ? "vertex" : "compute") + " fn");
      next();
      return sh.node(DISCARD, VOID, {}, t.line);
    }
    if (atKw(K_break) || atKw(K_continue)) {
      if (arms) fail(t, std::string("a gpu fn's match arm doesn't ") + (cur.sym == K_break ? "break" : "continue") +
                            " its loop (in WGSL's switch it would leave the match): set a flag, and test it after the match");
      next();
      return sh.node(prev.sym == K_break ? BREAK : CONTINUE, VOID, {}, t.line);
    }
    if (at(T_ID) && cur.sym >= NKW && symName(cur.sym) == "match" && !local(cur.sym)) {
      Tok n = peek();
      if (!n.nl && n.t != '=' && n.t != '.' && n.t != T_EOF && n.t != '{' && !(n.t >= T_ADDEQ && n.t <= T_DIVEQ)) return match();
    }
    if (at(T_ID) && cur.sym >= NKW) {
      Tok n = peek();
      int op = n.t;
      auto assigns = [](int o) { return o == '=' || (o >= T_ADDEQ && o <= T_DIVEQ); };
      if (Local* g = local(cur.sym); g && isGroup(g->t) && n.t == '.') return storageSet(t);
      if (assigns(op)) {
        int s = ident();
        Local* l = local(s);
        if (!l) {
          for (auto& v : home.vars) if (v.sym == s) fail(t, symName(s) + " is a gpu var: it never changes");
          fail(t, "a gpu fn assigns only its parameters and locals, not " + symName(s));
        }
        if (isGroup(l->t)) fail(t, groupUse(l->t));
        if (l->cst) fail(t, symName(s) + " is const: its value is fixed when the shader is made (put it in a var to change it)");
        Local lv = *l;
        Tok o = cur;
        next();
        Tok vt = cur;
        E v = value(op == '=' ? lv.t : -1);
        if (op != '=') v = binop(compound(op), {mkLocal(lv), lv.t}, v, o);
        if (lv.t == U32 && !lv.typed && v.t == F32)
          fail(vt, symName(s) + " holds a u32 (its first value was one), and this is an f32: declare it var " + symName(s) +
                       ": f32 to hold fractions, or var " + symName(s) + ": u32 to keep whole numbers");
        int x = to(v, lv.t, vt);
        return sh.node(ASSIGN, VOID, {mkLocal(lv), x}, t.line);
      }
      if (n.t == '.') {  // v.x = e: one component of a local vector
        Lexer s = lx;
        s.next();
        Tok f = s.next(), a = s.next();
        if (assigns(a.t)) {
          int vs = ident();
          Local* l = local(vs);
          if (!l) fail(t, "a gpu fn changes components only of its own vectors: " + symName(vs) + " isn't a parameter or local");
          if (isStruct(l->t)) fail(t, "a gpu fn's structs don't change in place: make a new one (" + symName(vs) + " = {...})");
          if (!isVec(l->t)) fail(t, symName(vs) + " is " + tyName(l->t) + ": only a vector's components can be set");
          Local lv = *l;
          next();
          int fs = ident();
          const std::string& fn = symName(fs);
          if (fn.size() != 1 || std::string("xyzw").find(fn[0]) >= (size_t)size(lv.t))
            fail(f, "a " + tyName(lv.t) + " sets one of its components, " + std::string("xyzw").substr(0, size(lv.t)) + ", not " + fn);
          Tok o = cur;
          next();
          Tok vt = cur;
          E v = expr();
          int et = elemOf(lv.t);
          auto comp = [&] { return mk(SWIZZLE, et, {mkLocal(lv)}, 0, 0, 0.0, fn); };
          if (a.t != '=') v = binop(compound(a.t), {comp(), et}, v, o);
          if (isVec(v.t)) fail(vt, "a component is a number, not " + tyName(v.t));
          int x = to(v, et, vt);
          return sh.node(ASSIGN, VOID, {comp(), x}, t.line);
        }
      }
      if (n.t == '[') {  // v[i] = e: one component of a local vector, by index; a[i] = e: an element of a local list
        for (auto& v : home.vars) if (v.sym == cur.sym) fail(t, symName(v.sym) + " is a gpu var: it never changes");
        int vs = ident();
        Local* l = local(vs);
        if (!l) fail(t, "a gpu fn changes components only of its own vectors: " + symName(vs) + " isn't a parameter or local");
        if (isArray(l->t)) {
          Local lv = *l;
          int et = sh.u.arrays[lv.t - ARRAY].elem;
          next();
          Tok it = cur;
          E i = expr();
          pureIndex(i.x, it);
          expect(']');
          Tok o = cur;
          if (at('.') || at('[')) fail(o, "a gpu fn sets a list's whole element (" + symName(vs) + "[i] = e), not a part of it");
          if (!assigns(o.t)) fail(o, "expected '=': a gpu fn's statement a[i] sets an element (a[i] = e)");
          next();
          Tok vt = cur;
          E v = value(o.t == '=' ? et : -1);
          int ix = to(i, U32, it);
          auto elt = [&] { return mk(INDEX, et, {mkLocal(lv), ix}); };
          if (o.t != '=') v = binop(compound(o.t), {elt(), et}, v, o);
          int x = to(v, et, vt);
          return sh.node(ASSIGN, VOID, {elt(), x}, t.line);
        }
        if (!isVec(l->t) && !isMat(l->t)) fail(t, "a gpu fn sets by index on vectors, matrices and lists, and " + symName(vs) + " is " + tyName(l->t));
        Local lv = *l;
        int et = isMat(lv.t) ? V2 + size(lv.t) - 2 : elemOf(lv.t);
        next();
        Tok it = cur;
        E i = expr();
        pureIndex(i.x, it);
        expect(']');
        Tok o = cur;
        if (!assigns(o.t)) fail(o, "expected an assignment to the indexed value (v[i] = e)");
        next();
        Tok vt = cur;
        E v = value(o.t == '=' ? et : -1);
        int ix = to(i, U32, it);
        auto comp = [&] { return mk(INDEX, et, {mkLocal(lv), ix}); };
        if (o.t != '=') v = binop(compound(o.t), {comp(), et}, v, o);
        if (isVec(lv.t) && isVec(v.t)) fail(vt, "a component is a number, not " + tyName(v.t));
        int x = to(v, et, vt);
        return sh.node(ASSIGN, VOID, {comp(), x}, t.line);
      }
    }
    if (at(T_ID) && cur.sym >= NKW && (peek().t == '(' || peek().t == '.')) {  // a gpu fn's call, its result (if any) unused
      Tok first = cur;
      E e = postfix();
      Node& c = sh.u.nodes[e.x];
      if (first.line == c.line) c.at = (int)(first.p - home.src);  // (where it starts)
      if (c.op == CALL || atomicCall(e.x) || (c.op == BUILTIN && c.a == B_BARRIER)) return e.x;
    }
    fail(t, "a gpu fn's statements are var, assignment, a call, if, match, while, for, return, break and continue");
  }
  bool atomicCall(int x) {  // an atomic's method (but compareExchange, a var's value)
    const Node& n = sh.u.nodes[x];
    return n.op == BUILTIN && n.a == B_ATOMIC && n.b != A_COMPARE_EXCHANGE;
  }
  bool calls(int x) {  // does x call a gpu fn (which may set storage)?
    const Node& n = sh.u.nodes[x];
    if (n.op == CALL) return true;
    for (int i = 0; i < n.nk; i++) if (calls(sh.u.kid(n, i))) return true;
    return false;
  }
  void pureIndex(int x, const Tok& t) {  // an assignment's place is found once, as WGSL's is: no calls in finding it
    if (calls(x)) fail(t, "an assignment's index calls no gpu fn (it may set storage, and the place is found once): put it in a var first (var i = f(...))");
  }
  std::string resourceUse(int x) {
    const Node& n = sh.u.nodes[x];
    std::string what = n.op == FIELD ? n.s : "it";
    if (n.ty == TEXTURES) return what + " is a table of textures: a gpu fn reads one by its index with its methods (" + what + "[i].sample(s, uv), ...), and doesn't copy it";
    return n.ty == TEXTURE || n.ty == UTEXTURE ? what + " is a texture: a gpu fn reads it with its methods (" + what + ".sample(s, uv), " + what + ".load(x, y, level), ...), and doesn't copy it"
                           : what + " is a sampler: a texture's sample methods take it (t.sample(" + what + ", uv)), and nothing else does";
  }
  std::string groupUse(int t) {
    return tyName(t) + " is a group of resources: a gpu fn reads them (g.name) and passes the group on, and doesn't copy it";
  }
  // g.name[i].f = e: a part of a storage buffer, of a group the fn takes
  int storageSet(const Tok& t) {
    E target = postfix();
    Tok o = cur;
    if (atomicCall(target.x) && !(o.t == '=' || (o.t >= T_ADDEQ && o.t <= T_DIVEQ))) return target.x;
    if (!(o.t == '=' || (o.t >= T_ADDEQ && o.t <= T_DIVEQ)))
      fail(o, "expected '=': a gpu fn's statement " + symName(t.sym) + ".name sets a storage buffer, or a part of one (g.name[i] = e)");
    pureIndex(target.x, t);
    int x = target.x;
    for (;;) {  // down to the resource: through fields, indexes and one component
      const Node& n = sh.u.nodes[x];
      if (n.op == FIELD && isGroup(sh.u.nodes[sh.u.kid(n, 0)].ty)) break;
      if (n.op == SWIZZLE && n.s.size() > 1) fail(t, "a gpu fn sets one component of a vector at a time (v.x = e), not ." + n.s);
      if (n.op != FIELD && n.op != INDEX && n.op != SWIZZLE) fail(t, "a gpu fn sets a storage buffer, or a field, element or component of it");
      x = sh.u.kid(n, 0);
    }
    const Node& res = sh.u.nodes[x];
    Group& g = sh.u.groups[sh.u.nodes[sh.u.kid(res, 0)].ty - GROUP];
    Binding& b = g.bindings[res.a];
    if (b.space == UNIFORM) fail(t, g.name + "." + b.name + " is a uniform: the GPU only reads it (write it from the CPU, or make it storage<T>)");
    if (sh.stage == GPU_VERTEX) fail(t, "a gpu vertex fn reads storage buffers, and doesn't set them (WebGPU's rule): this sets " + g.name + "." + b.name);
    b.written = true;
    next();
    Tok vt = cur;
    E v = value(o.t == '=' ? target.t : -1);
    if (o.t != '=') v = binop(compound(o.t), target, v, o);
    int val = to(v, target.t, vt);
    return sh.node(ASSIGN, VOID, {target.x, val}, t.line);
  }

  // ---- expressions: fut's precedence ----
  E binop(int t, const E& l, const E& r, const Tok& op) {
    auto o = [&] { return t < 256 ? std::string(1, (char)t) : std::string(two[t - T_EQ]); };
    auto bin = [&](int ty, int a, int b, bool floored = false) { return E{mk(BIN, ty, {a, b}, t, (int)floored, 0.0, o()), ty}; };
    if (t == T_AND || t == T_OR) {
      if (l.t != BOOL || r.t != BOOL) fail(op, o() + " in a gpu fn joins bools, got " + tyName(l.t) + " and " + tyName(r.t));
      return bin(BOOL, l.x, r.x);
    }
    if (t == T_EQ || t == T_NE || t == '<' || t == T_LE || t == '>' || t == T_GE) {
      if (l.t == BOOL || r.t == BOOL) {
        if (l.t != r.t || (t != T_EQ && t != T_NE)) fail(op, "a bool compares only with == and != to a bool");
        return bin(BOOL, l.x, r.x);
      }
      if (isVec(l.t) || isVec(r.t)) fail(op, "a gpu fn compares numbers, not vectors: compare their fields (v.x " + o() + " w.x)");
      num(l, op), num(r, op);
      int ty = kind(l, r, op);
      int a = to(l, ty, op), b = to(r, ty, op);
      return bin(BOOL, a, b);
    }
    if (t == '|' || t == '^' || t == '&' || t == T_SHL || t == T_SHR) {
      bool lw = isScalar(l.t) || isWide(l.t), rw = isScalar(r.t) || isWide(r.t);
      if (!lw || !rw) fail(op, o() + " in a gpu fn takes u32s or i32s, not " + tyName(lw ? r.t : l.t));
      bool shift = t == T_SHL || t == T_SHR;
      if (shift && isWide(r.t)) fail(op, "a shift's count is a u32, not " + tyName(r.t));
      if (shift && isWide(l.t)) {  // a 64-bit number's, by 0 to 63
        if (r.t == WHOLE && !(r.n >= 0 && r.n < numeric::shiftLimit(kindOf(l.t)))) fail(op, "a " + tyName(l.t) + " shifts by 0 to 63, not " + std::to_string((long long)r.n));
        return bin(l.t, l.x, to(r, U32, op));
      }
      if (!shift && (isWide(l.t) || isWide(r.t))) {
        int ty = kind(l, r, op);
        return bin(ty, to(l, ty, op), to(r, ty, op));
      }
      if (shift && r.t == WHOLE && !(r.n >= 0 && r.n < numeric::shiftLimit(numeric::U32))) fail(op, "a whole number shifts by 0 to 31, not " + std::to_string((long long)r.n));
      // i32s stay i32 (>> keeping the sign); a shift's count is a u32
      int ty = tyOf(numeric::bits(opOf(t), kindOf(l.t), kindOf(r.t)));
      if (!shift && ty == I32 && (l.t == U32 || r.t == U32)) kind(l, r, op);  // (an i32 and a u32: an error)
      int a = to(l, ty, op), b = to(r, shift ? U32 : ty, op);
      return bin(ty, a, b);
    }
    if (isMat(l.t) || isMat(r.t)) {  // m * v, v * m, m * m, m * k
      if (t != '*') fail(op, "a gpu fn multiplies matrices (m * v, v * m, m * m, m * k), and doesn't " + o() + " them");
      int n = size(isMat(l.t) ? l.t : r.t);
      if (isMat(l.t) && isMat(r.t)) {
        if (l.t != r.t) fail(op, "* on matrices of different sizes: " + tyName(l.t) + " and " + tyName(r.t));
        return bin(l.t, l.x, r.x);
      }
      const E& o2 = isMat(l.t) ? r : l;
      if (isHalf(o2.t)) fail(op, "a matrix is f32s: * on a " + tyName(o2.t) + " takes a vec" + std::to_string(n) + "f or a number (vec" + std::to_string(n) + "f(v) converts it)");
      if (isVec(o2.t)) {
        if (size(o2.t) != n) fail(op, "* on a " + tyName(isMat(l.t) ? l.t : r.t) + " and a " + tyName(o2.t) + ": a vector of " + std::to_string(n));
        return bin(V2 + n - 2, l.x, r.x);
      }
      num(o2, op);
      int a = isMat(l.t) ? l.x : to(l, F32, op), b = isMat(r.t) ? r.x : to(r, F32, op);
      return bin(M2 + n - 2, a, b);
    }
    if (isVec(l.t) || isVec(r.t)) {
      if (isVec(l.t) && isVec(r.t) && size(l.t) != size(r.t)) fail(op, o() + " on vectors of different sizes: " + tyName(l.t) + " and " + tyName(r.t));
      if (isVec(l.t) && isVec(r.t) && l.t != r.t) fail(op, o() + " on a " + tyName(l.t) + " and a " + tyName(r.t) + ": convert one (" + tyName(l.t) + "(v))");
      if (!isVec(l.t)) num(l, op);
      if (!isVec(r.t)) num(r, op);
      int vt = isVec(l.t) ? l.t : r.t, et = elemOf(vt);
      int a = isVec(l.t) ? l.x : to(l, et, op), b = isVec(r.t) ? r.x : to(r, et, op);
      return bin(vt, a, b, t == '%');  // fut's %: the sign of the divisor
    }
    num(l, op), num(r, op);
    int ty = tyOf(numeric::arith(opOf(t), kindOf(kind(l, r, op))));
    int a = to(l, ty, op), b = to(r, ty, op);
    return bin(ty, a, b, t == '%' && numeric::floored(kindOf(ty)));
  }
  // An expression where a want is expected: a struct's {field: value, ...} needs to know which struct it makes.
  E value(int want) { return isStruct(want) && at('{') ? structLit(want) : expr(); }
  E structLit(int ty) {
    const Struct st = sh.u.structs[ty - STRUCT];
    Tok t = cur;
    if (sh.holdsAtomic(ty)) fail(t, st.name + " holds atomics, which are a storage buffer's or workgroup memory's: a gpu fn doesn't make one");
    expect('{');
    std::vector<int> vals(st.fields.size(), -1);
    while (!accept('}')) {
      if (at(T_EOF)) fail(cur, "expected '}'");
      Tok k = cur;
      if (!at(T_ID)) fail(cur, "expected a field of " + st.name);
      next();
      const std::string& kn = symName(prev.sym);
      size_t i = 0;
      while (i < st.fields.size() && st.fields[i].first != kn) i++;
      if (i == st.fields.size()) fail(k, st.name + " has no field " + kn);
      if (vals[i] >= 0) fail(k, kn + " is given twice");
      expect(':');
      Tok vt = cur;
      vals[i] = to(value(st.fields[i].second), st.fields[i].second, vt);
      accept(',');
    }
    for (size_t i = 0; i < vals.size(); i++)
      if (vals[i] < 0) fail(t, st.name + " needs every field: " + st.fields[i].first + " is missing");
    return {sh.node(STRUCT_, ty, vals, t.line, ty - STRUCT), ty};
  }
  E expr(int minp = 1) {
    Tok first = cur;
    E l = expr1(minp);
    if (l.x >= 0 && first.line == sh.u.nodes[l.x].line && sh.u.nodes[l.x].at > first.p - home.src) sh.u.nodes[l.x].at = (int)(first.p - home.src);  // (where it starts)
    return l;
  }
  E expr1(int minp) {
    E l = unary();
    for (int t, p; (p = prec(t = cur.t)) && p >= minp && !(t == '-' && cur.nl);) {
      Tok op = cur;
      next();
      if (t == '?') {
        if (l.t != BOOL) fail(op, "?: in a gpu fn chooses by a bool, not " + tyName(l.t));
        Tok at = cur;
        E a = expr();
        expect(':');
        E b = expr();
        int ty = a.t;
        if (a.t == WHOLE && b.t == WHOLE) {  // two whole literals: they take the kind of what they meet, as one would
          l = {mk(SELECT, WHOLE, {l.x, a.x, b.x}), WHOLE, NAN};
          continue;
        }
        if (isGroup(a.t) || isGroup(b.t)) fail(at, groupUse(isGroup(a.t) ? a.t : b.t));
        if (isMat(a.t) || isMat(b.t) || isStruct(a.t) || isStruct(b.t))
          fail(at, "?: in a gpu fn chooses between numbers, bools and vectors (WGSL's select): use if for " + tyName(isMat(a.t) || isStruct(a.t) ? a.t : b.t));
        if (a.t != b.t || a.t == WHOLE) {
          if (isVec(a.t) || isVec(b.t) || a.t == BOOL || b.t == BOOL) fail(at, "?: in a gpu fn chooses between values of one type, got " + tyName(a.t) + " and " + tyName(b.t));
          num(a, at), num(b, at);
          ty = kind(a, b, at);
        }
        int bx = to(b, ty, at), ax = to(a, ty, at);
        l = {mk(SELECT, ty, {l.x, ax, bx}), ty};
        continue;
      }
      E r = expr(p == 3 || p == 4 ? 5 : p + 1);
      l = binop(t, l, r, op);
    }
    return l;
  }
  E unary() {
    Tok t = cur;
    if (accept('-')) {
      if (at(T_NUM) && peek().t != T_POW) {
        next();
        return numberLiteral(prev, true);
      }
      E u = unary();
      if (u.t == WHOLE) return {mkLit(-u.n, WHOLE, true), WHOLE, -u.n};
      if (exactInteger(u)) {
        const Node& n = sh.u.nodes[u.x];
        uint64_t magnitude = n.bits;
        int sign = n.b == NEGATIVE_INTEGER ? POSITIVE_INTEGER : NEGATIVE_INTEGER;
        int at = mkLit(-n.n, F32, true);
        sh.u.nodes[at].b = sign;
        sh.u.nodes[at].bits = magnitude;
        return {at, F32};
      }
      if (isVec(u.t) || u.t == I32 || u.t == F16 || isWide(u.t)) return {mk(NEG, u.t, {u.x}), u.t};
      num(u, t);
      return {mk(NEG, F32, {to(u, F32, t)}), F32};
    }
    if (accept('!')) {
      E u = unary();
      if (u.t != BOOL) fail(t, "! in a gpu fn takes a bool, not " + tyName(u.t));
      return {mk(NOT, BOOL, {u.x}), BOOL};
    }
    E v = postfix();
    if (!accept(T_POW)) return v;
    Tok o = prev;
    E e = unary();
    if (isVec(v.t) || isVec(e.t)) {
      if (v.t != e.t) fail(o, "** on a vector takes a vector of its size");
      return {mk(BUILTIN, v.t, {v.x, e.x}, (int)B_POW, 0, 0.0, "pow"), v.t};
    }
    num(v, o), num(e, o);
    if (isWide(v.t) || isWide(e.t)) fail(o, "** takes floats, not a " + tyName(isWide(v.t) ? v.t : e.t));
    int ft = kind(v, e, o) == F16 ? F16 : F32;
    int a = to(v, ft, o);
    if (e.t == WHOLE && e.n >= 2 && e.n <= 4) {  // x ** 2: x * x, defined for a negative x too (WGSL's pow isn't)
      int p = a;
      for (int i = 1; i < e.n; i++) p = mk(BIN, ft, {p, a}, (int)'*', 0, 0.0, std::string("*"));
      return {p, ft};
    }
    int b = to(e, ft, o);
    return {mk(BUILTIN, ft, {a, b}, (int)B_POW, 0, 0.0, "pow"), ft};
  }
  std::vector<std::pair<E, Tok>> args() {  // after '('
    std::vector<std::pair<E, Tok>> a;
    if (accept(')')) return a;
    do {
      Tok t = cur;
      a.push_back({expr(), t});
    } while (accept(','));
    expect(')');
    return a;
  }
  void arity(const Tok& t, const std::string& f, size_t got, size_t n) {
    if (got != n) fail(t, f + "() takes " + std::to_string(n) + (n == 1 ? " argument" : " arguments") + ", got " + std::to_string(got));
  }
  // numbers to f32, or vectors of one size: what sqrt, floor and std/math take (a vector elementwise)
  std::pair<std::vector<int>, int> numeric(const std::string& n, const std::vector<std::pair<E, Tok>>& a) {
    int vt = -1;
    for (auto& [e, t] : a) if (isVec(e.t)) vt = e.t;
    for (auto& [e, t] : a)
      if (isWide(e.t)) fail(t, n + "() takes floats (or i32s), not a " + tyName(e.t) + (n == "min" || n == "max" ? ": compare them (a < b ? a : b)" : ""));
    if (vt < 0 && (n == "abs" || n == "min" || n == "max" || n == "clamp" || n == "sign")) {  // on i32s, i32 (WGSL's own)
      bool i = false, other = false;
      for (auto& [e, t] : a) i |= e.t == I32, other |= e.t != I32 && e.t != WHOLE;
      if (i && !other) {
        std::vector<int> xs;
        for (auto& [e, t] : a) xs.push_back(to(e, I32, t));
        return {xs, I32};
      }
    }
    int et = F32;  // numbers: f16 if one is (and no other is an f32 but a literal), else f32
    if (vt < 0) {
      bool h = false, f = false;
      for (auto& [e, t] : a) h = h || e.t == F16, f = f || (e.t == F32 && !flit(e));
      if (h && !f) et = F16;
    }
    std::vector<int> xs;
    for (auto& [e, t] : a) {
      if (vt >= 0 && e.t != vt) fail(t, n + "() on vectors takes vectors of one type, got " + tyName(vt) + " and " + tyName(e.t));
      if (vt < 0) num(e, t);
      xs.push_back(vt >= 0 ? e.x : to(e, et, t));
    }
    return {xs, vt >= 0 ? vt : et};
  }
  E builtin(Builtin b, const std::string& name, int ty, const std::vector<int>& xs) { return {sh.node(BUILTIN, ty, xs, ln(), (int)b, 0, 0, name), ty}; }
  E postfix() {
    Tok t = cur;
    E v;
    if (accept(T_NUM)) v = numberLiteral(prev);
    else if (accept('(')) v = expr(), expect(')');
    else if (atKw(K_true) || atKw(K_false)) next(), v = {mkLit(prev.sym == K_true, BOOL), BOOL};
    else if (at(T_ID) && cur.sym >= NKW) next(), v = named(t);
    else if (at(T_STR)) fail(t, "a gpu fn has no strings");
    else if (at('[')) fail(t, "a gpu fn makes a list only as a var's value (var a = [1, 2, 3], or f32s(n), u32s(n), i32s(n) of zeros): use vec2f, vec3f or vec4f, or a gpu var for a table");
    else if (at('{')) fail(t, "a gpu fn makes a struct where its type is known: return {...}, var p: Name = {...}, or an argument");
    else if (atKw(K_fn)) fail(t, "a gpu fn has no lambdas");
    else if (atKw(K_nil)) fail(t, "a gpu fn has no nil");
    else fail(t, "expected a value");
    for (;;) {
      if (at('[') && !cur.nl) {
        Tok bt = cur;
        if (v.t != TABLE && v.t != TEXTURES && !isVec(v.t) && !isMat(v.t) && !isArray(v.t))
          fail(bt, "a gpu fn indexes its gpu vars, lists, vectors and matrices, not " + tyName(v.t));
        next();
        Tok it = cur;
        E i = expr();
        expect(']');
        int ix = to(i, U32, it);
        if (v.t == TEXTURES) {  // a table's texture: its index, a u32
          if (!at('.')) fail(bt, "a table's texture is read with its methods: " + sh.u.nodes[v.x].s + "[i].sample(s, uv), [i].load(x, y, level), ...");
          v = {mk(INDEX, TEXTURE, {v.x, ix}), TEXTURE};
          continue;
        }
        if (v.t == TABLE) {
          int ty = v.depth + 1 == v.tab->dims.size() ? v.tab->elem : TABLE;
          v.x = mk(INDEX, ty, {v.x, ix});
          if (++v.depth == v.tab->dims.size()) v.t = v.tab->elem, v.tab = nullptr;
        } else {
          int ty = isArray(v.t) ? sh.u.arrays[v.t - ARRAY].elem : isMat(v.t) ? V2 + size(v.t) - 2 : elemOf(v.t);
          v = {mk(INDEX, ty, {v.x, ix}), ty};
        }
        continue;
      }
      if (!at('.')) break;
      next();
      Tok f = cur;
      int s = ident();
      const std::string& n = symName(s);
      if (isGroup(v.t)) {
        Group& g = sh.u.groups[v.t - GROUP];
        size_t i = 0;
        while (i < g.bindings.size() && g.bindings[i].name != n) i++;
        if (i == g.bindings.size()) fail(f, g.name + " has no resource " + n);
        if (at('(') && !cur.nl) fail(f, "a group has resources, not methods");
        int ty = g.bindings[i].ty;
        g.bindings[i].used = true;
        if (sh.holdsAtomic(ty)) g.bindings[i].written = true;  // (WGSL's atomics are read_write storage's)
        v = {mk(FIELD, ty, {v.x}, (int)i, 0, 0.0, n), ty};
        continue;
      }
      if (v.t == TEXTURE || v.t == UTEXTURE) {
        v = textureCall(v, f, n);
        continue;
      }
      if (v.t == SAMPLER) fail(f, resourceUse(v.x));
      if (isAtomic(v.t)) {
        v = atomicMethod(v, f, n);
        continue;
      }
      if (isArray(v.t)) {
        const Array& ar = sh.u.arrays[v.t - ARRAY];
        if (n != "len" || !at('(') || cur.nl) fail(f, "a gpu fn's list has len(), and elements by index (a[i]), not ." + n);
        next(), expect(')');
        if (!ar.n) v = {mk(BUILTIN, U32, {v.x}, (int)B_LENGTH, 0, 0.0, std::string("arrayLength")), U32};  // a storage list's
        else v = {mkLit(ar.n, WHOLE), WHOLE, (double)ar.n};
        continue;
      }
      if (isStruct(v.t)) {
        const Struct& st = sh.u.structs[v.t - STRUCT];
        size_t i = 0;
        while (i < st.fields.size() && st.fields[i].first != n) i++;
        if (i == st.fields.size()) fail(f, st.name + " has no field " + n);
        if (at('(') && !cur.nl) fail(f, "a gpu fn's struct has fields, not methods");
        if (entry == GPU_FRAGMENT && n == "position" && varyings(v.t))
          fail(f, "a fragment's position isn't the vertex's (the GPU gives it the pixel's): read FragmentIn's coord");
        int ty = st.fields[i].second;
        v = {mk(FIELD, ty, {v.x}, (int)i, 0, 0.0, n), ty};
        continue;
      }
      if (!isVec(v.t)) fail(f, "a gpu fn's " + tyName(v.t) + " has no ." + n + (isMat(v.t) ? ": index a matrix's columns, m[i]" : ": only vectors and structs have fields"));
      if (at('(') && !cur.nl) {
        next();
        auto a = args();
        size_t want = n == "length" || n == "normalize" ? 0 : n == "dot" || n == "cross" || n == "distance" ? 1 : 9;
        if (want == 9) fail(f, "a gpu fn's vectors have the methods length(), dot(v), distance(v), normalize() and cross(v), not " + n + "()");
        arity(f, n, a.size(), want);
        if (want == 1 && a[0].first.t != v.t) fail(a[0].second, n + "() takes a " + tyName(v.t) + ", got " + tyName(a[0].first.t));
        if (n == "cross" && size(v.t) != 3) fail(f, "cross() is for vec3f and vec3h");
        int ty = n == "normalize" || n == "cross" ? v.t : elemOf(v.t);
        v = {want ? mk(METHOD, ty, {v.x, a[0].first.x}, 0, 0, 0.0, n) : mk(METHOD, ty, {v.x}, 0, 0, 0.0, n), ty};
        continue;
      }
      if (n.size() > 4 || n.find_first_not_of("xyzw") != std::string::npos) {
        if (n.size() > 4 || n.find_first_not_of("rgba") != std::string::npos) fail(f, "a vector's fields are x y z w (or r g b a), and swizzles of them like xy, not " + n);
      }
      for (char c : n) {
        size_t k = std::string("xyzw").find(c);
        if (k == std::string::npos) k = std::string("rgba").find(c);
        if ((int)k >= size(v.t)) fail(f, "a " + tyName(v.t) + " has no ." + std::string(1, c));
      }
      int ty = n.size() == 1 ? elemOf(v.t) : vecOf(elemOf(v.t), (int)n.size());
      v = {mk(SWIZZLE, ty, {v.x}, 0, 0, 0.0, n), ty};
    }
    if (at('(') && !cur.nl) fail(cur, "a gpu fn calls functions by name");
    if (sh.holdsAtomic(v.t)) {
      std::string a = sh.u.nodes[v.x].op == FIELD ? sh.u.nodes[v.x].s : "it";
      if (isAtomic(v.t)) fail(t, a + " is an " + tyName(v.t) + ": read and set it with its methods (load(), store(v), add(v), sub(v), max(v), min(v), and(v), or(v), xor(v), exchange(v), compareExchange(cmp, v))");
      fail(t, a + " is a " + tyName(v.t) + ", which holds atomics: read its fields (WGSL never copies an atomic)");
    }
    if (isArray(v.t)) {  // (WGSL copies an array where fut shares a list: neither happens)
      std::string a = symName(t.sym);
      if (sh.u.nodes[v.x].op == FIELD) a += "." + sh.u.nodes[v.x].s;
      fail(t, a + " is a list: a gpu fn reads " + (sh.u.nodes[v.x].op == FIELD ? "and sets " : "") + "its elements (" + a + "[i]) and its len(), and doesn't copy, pass or return it");
    }
    return v;
  }
  // t.name(...), a texture's method: what it reads (textures.md)
  E textureCall(const E& t, const Tok& f, const std::string& n) {
    static const char* const names[] = {"sample", "sampleLevel", "sampleBias", "sampleGrad", "load", "width", "height", "levels"};
    int m = 0;
    while (m < 8 && n != names[m]) m++;
    if (m == 8 || !at('(') || cur.nl)
      fail(f, "a texture's methods are sample(s, uv), sampleLevel(s, uv, level), sampleBias(s, uv, bias), sampleGrad(s, uv, ddx, ddy), load(x, y, level), width(level), height(level) and levels(), not " + n);
    next();
    auto a = args();
    static const size_t want[] = {2, 3, 3, 4, 3, 1, 1, 0};
    arity(f, n, a.size(), want[m]);
    if ((m == 0 || m == 2) && (sh.stage == GPU_VERTEX || sh.stage == GPU_COMPUTE))
      fail(f, n + "() picks its level from neighbouring pixels, which only a fragment has: use sampleLevel(s, uv, 0)");
    std::vector<int> xs{t.x};
    if (t.t == UTEXTURE && m < 4) fail(f, "a texture2d<u32> holds whole numbers, which don't filter: read it with load(x, y, level)");
    if (m < 4) {
      if (a[0].first.t != SAMPLER) fail(a[0].second, n + "() takes a sampler first (a group's), got " + tyName(a[0].first.t));
      xs.push_back(a[0].first.x);
      for (size_t i = 1; i < a.size(); i++) {
        auto& [e, at] = a[i];
        bool vec = i == 1 || m == 3;
        if (vec && e.t != V2) fail(at, n + "()'s " + (i == 1 ? "uv" : i == 2 ? "ddx" : "ddy") + " is a vec2f, got " + tyName(e.t));
        if (!vec) num(e, at);
        xs.push_back(vec ? e.x : to(e, F32, at));
      }
      static const Builtin ops[] = {B_TSAMPLE, B_TSAMPLE_LEVEL, B_TSAMPLE_BIAS, B_TSAMPLE_GRAD};
      static const char* const wgsl[] = {"textureSample", "textureSampleLevel", "textureSampleBias", "textureSampleGrad"};
      return {sh.node(BUILTIN, V4, xs, ln(), ops[m], 0, 0, wgsl[m]), V4};
    }
    for (auto& [e, at] : a) num(e, at), xs.push_back(to(e, U32, at));
    if (m == 4) {
      int r = t.t == UTEXTURE ? U32 : V4;  // (a texture2d<u32>'s: its texel's first channel, r32uint's one)
      return {sh.node(BUILTIN, r, xs, ln(), B_TLOAD, 0, 0, "textureLoad"), r};
    }
    if (m == 7) return {sh.node(BUILTIN, U32, xs, ln(), B_TLEVELS, 0, 0, "textureNumLevels"), U32};
    return {sh.node(BUILTIN, U32, xs, ln(), B_TSIZE, m - 5, 0, "textureDimensions"), U32};
  }
  // a.name(...), an atomic's method: WGSL's atomicLoad, atomicAdd, ... on it, where it is (a storage buffer's, or workgroup memory's)
  E atomicMethod(const E& a, const Tok& f, const std::string& n) {
    static const char* const names[] = {"load", "store", "add", "sub", "max", "min", "and", "or", "xor", "exchange", "compareExchange"};
    static const char* const wgsl[] = {"atomicLoad", "atomicStore", "atomicAdd", "atomicSub", "atomicMax", "atomicMin", "atomicAnd", "atomicOr", "atomicXor", "atomicExchange", "atomicCompareExchangeWeak"};
    int m = 0;
    while (m < 11 && n != names[m]) m++;
    if (m == 11 || !at('(') || cur.nl)
      fail(f, "an atomic's methods are load(), store(v), add(v), sub(v), max(v), min(v), and(v), or(v), xor(v), exchange(v) and compareExchange(cmp, v), not " + n);
    pureIndex(a.x, f);
    for (int x = a.x;;) {  // where it is: a storage buffer, which WebGPU's vertex fns don't set
      const Node& p = sh.u.nodes[x];
      if (p.op == FIELD && isGroup(sh.u.nodes[sh.u.kid(p, 0)].ty)) {
        const Group& g = sh.u.groups[sh.u.nodes[sh.u.kid(p, 0)].ty - GROUP];
        if (sh.stage == GPU_VERTEX) fail(f, "a gpu vertex fn doesn't use atomics (they are read_write storage's, which WebGPU's vertex fns don't take): " + g.name + "." + g.bindings[p.a].name);
        break;
      }
      x = sh.u.kid(p, 0);
    }
    next();
    auto args = this->args();
    size_t want = m == A_LOAD ? 0 : m == A_COMPARE_EXCHANGE ? 2 : 1;
    arity(f, n, args.size(), want);
    int et = atomicOf(a.t);
    if (isWide(et) && (m == A_MAX || m == A_MIN || m == A_EXCHANGE || m == A_COMPARE_EXCHANGE))
      fail(f, "an atomic<" + tyName(et) + "> (two atomic<u32>s on the GPU) has load(), store(v), add(v), sub(v), and(v), or(v) and xor(v), not " + n +
                  "(): for the most of 64-bit values, take the most of their high halves in one pass, then of the low halves of those whose high half is it in another");
    std::vector<int> xs{a.x};
    for (auto& [e, at] : args) num(e, at), xs.push_back(to(e, et, at));
    int ty = m == A_STORE ? VOID : m == A_COMPARE_EXCHANGE ? sh.exchange(et) : isWide(et) && m != A_LOAD ? VOID : et;  // (a 64-bit one's changes return nothing)
    int x = sh.node(BUILTIN, ty, xs, ln(), B_ATOMIC, m, 0, wgsl[m]);
    if (m == A_COMPARE_EXCHANGE) exchanges.push_back({x, f});
    return {x, ty};
  }
  // subgroupAdd(x), ...: a subgroup's operation, across the invocations of a compute fn's subgroup that run it
  E subgroup(const Tok& t, const std::string& n, std::vector<std::pair<E, Tok>>& a) {
    static const char* const names[] = {"subgroupAdd", "subgroupMul", "subgroupMin", "subgroupMax", "subgroupAnd", "subgroupOr", "subgroupXor",
                                        "subgroupExclusiveAdd", "subgroupInclusiveAdd", "subgroupExclusiveMul", "subgroupInclusiveMul", "subgroupAll",
                                        "subgroupAny", "subgroupElect", "subgroupBroadcast", "subgroupBroadcastFirst", "subgroupShuffle",
                                        "subgroupShuffleXor", "subgroupShuffleUp", "subgroupShuffleDown"};
    int m = 0;
    while (m < 20 && n != names[m]) m++;
    if (m == 20) fail(t, n + " is not a subgroup's operation: subgroupAdd Mul Min Max And Or Xor, ExclusiveAdd InclusiveAdd ExclusiveMul InclusiveMul, All Any Elect, Broadcast BroadcastFirst, Shuffle ShuffleXor ShuffleUp ShuffleDown");
    if (sh.stage == GPU_VERTEX || sh.stage == GPU_FRAGMENT)
      fail(t, n + "() is a compute fn's here (the CPU runs a compute fn's subgroups together, and a fragment's quads alone): this is a gpu " + (sh.stage == GPU_VERTEX ? "vertex" : "fragment") + " fn");
    arity(t, n, a.size(), m == S_ELECT ? 0 : m == S_BROADCAST || m >= S_SHUFFLE ? 2 : 1);
    std::vector<int> xs;
    int ty = BOOL;
    if (m == S_ALL || m == S_ANY) {
      if (a[0].first.t != BOOL) fail(a[0].second, n + "() takes a bool, got " + tyName(a[0].first.t));
      xs.push_back(a[0].first.x);
    } else if (m != S_ELECT) {
      auto& [x, xt] = a[0];
      bool bits = m == S_AND || m == S_OR || m == S_XOR;
      ty = x.t == WHOLE ? (bits ? U32 : F32) : x.t;
      if (bits ? !isInt(ty) : !(ty == F32 || ty == F16 || isInt(ty) || isVec(ty)))
        fail(xt, n + "() takes " + (bits ? "a u32 or an i32" : "a number or a vector") + ", got " + tyName(x.t));
      xs.push_back(to(x, ty, xt));
      if (a.size() > 1) num(a[1].first, a[1].second), xs.push_back(to(a[1].first, U32, a[1].second));
    }
    return {sh.node(BUILTIN, ty, xs, ln(), B_SUBGROUP, m, 0, n), ty};
  }
  // A call of a gpu fn (k), past its '('. n: its name as written.
  E callGpu(Key k, const Tok& t, const std::string& n) {
    if (std::none_of(deps.begin(), deps.end(), [&](auto& d) { return d.first == k; })) deps.push_back({k, t});
    const Sig g = sh.sig(k);
    std::vector<int> a;
    size_t i = 0;
    if (!accept(')')) {
      do {
        Tok at = cur;
        if (i >= g.params.size()) arity(t, n, i + 1, g.params.size());
        a.push_back(to(value(g.params[i]), g.params[i], at));
        if (g.consts[i] && !constant(a.back()))
          fail(at, n + "'s " + g.names[i] + " is const: pass a value known when the shader is made (literals, const parameters and gpu var numbers, with ! - + * & | ^ << >>, comparisons, && || and ?:)");
        i++;
      } while (accept(','));
      expect(')');
    }
    arity(t, n, i, g.params.size());
    return {sh.node(CALL, g.result, a, t.line, 0, 0, 0, wgslName(*k.first, k.first->fns[k.second].sym)), g.result};
  }
  // known when the shader is made: what wgsl.cpp's specialize works out (Spec::known)
  bool constant(int x) {
    const Node& n = sh.u.nodes[x];
    if (n.op == LIT) return true;
    if (n.op == GVAR) return n.ty != TABLE;
    if (n.op == LOCAL) {
      for (auto& sc : scopes) for (auto& l : sc) if (l.slot == n.a) return l.cst;
      return false;
    }
    if (n.op == BIN) {
      static const char* const ok[] = {"&&", "||", "==", "!=", "<", "<=", ">", ">=", "+", "-", "*", "&", "|", "^", "<<", ">>"};
      if (std::none_of(std::begin(ok), std::end(ok), [&](const char* o) { return n.s == o; })) return false;
      if ((n.s == "&" || n.s == "|" || n.s == "^" || n.s == "<<" || n.s == ">>") && !isInt(n.ty)) return false;
    } else if (n.op != NOT && n.op != NEG && n.op != SELECT && n.op != CONV) return false;
    for (int i = 0; i < n.nk; i++) if (!constant(sh.u.kid(n, i))) return false;
    return true;
  }
  E named(const Tok& t) {  // a name, just read
    int s = t.sym;
    const std::string& n = symName(s);
    bool call = at('(') && !cur.nl;
    if (Local* l = local(s)) {
      if (call) fail(t, n + " is a local: a gpu fn calls functions by name");
      E e{mkLocal(*l), l->t};
      return e.adapt = l->adapt, e;
    }
    if (call) {
      next();
      for (size_t i = 0; i < home.fns.size(); i++)
        if (home.fns[i].sym == s) return callGpu({&home, i}, t, n);
      auto a = args();
      if (n.size() == 5 && n.compare(0, 3, "vec") == 0 && n[3] >= '2' && n[3] <= '4' && (n[4] == 'f' || n[4] == 'h')) {
        // vec2f ... vec4h: a number for each component, one for all, or numbers and vectors (each converted to its kind)
        int k = n[3] - '0', got = 0, et = n[4] == 'h' ? F16 : F32;
        std::vector<int> xs;
        for (auto& [e, at] : a) {
          if (isVec(e.t)) xs.push_back(elemOf(e.t) == et || a.size() == 1 ? e.x : to(e, vecOf(et, size(e.t)), at)), got += size(e.t);
          else num(e, at), xs.push_back(to(e, et, at)), got++;
        }
        if (got != k && !(a.size() == 1 && got == 1))
          fail(t, n + "() takes one number for every component, or numbers and vectors of " + std::to_string(k) + " components in all, got " + std::to_string(got));
        return builtin(B_VEC, n, vecOf(et, k), xs);
      }
      if (n == "f16") {  // a number as a half: rounded to the nearest
        arity(t, n, a.size(), 1);
        auto& [e, at] = a[0];
        if (!isScalar(e.t)) fail(at, "f16() takes a number, got " + tyName(e.t) + (isVec(e.t) ? " (vec" + std::to_string(size(e.t)) + "h(v) converts a vector)" : ""));
        return {to(e, F16, at), F16};
      }
      if (n == "unpack4x8unorm") {
        arity(t, n, a.size(), 1);
        return builtin(B_UNPACK, n, V4, {to(a[0].first, U32, a[0].second)});
      }
      if (n == "f32FromBits" || n == "f32Bits" || n == "countOneBits" || n == "countLeadingZeros") {  // a word's bits
        arity(t, n, a.size(), 1);
        auto& [e, at] = a[0];
        if (n == "f32Bits") {
          if (!(e.t == F32 || e.t == WHOLE)) fail(at, "f32Bits() takes an f32, got " + tyName(e.t));
          return builtin(B_BITS, "bitcast<u32>", U32, {to(e, F32, at)});
        }
        if (!(e.t == U32 || e.t == WHOLE)) fail(at, n + "() takes a u32, got " + tyName(e.t));
        int x = to(e, U32, at);
        if (n == "f32FromBits") return builtin(B_FROM_BITS, "bitcast<f32>", F32, {x});
        return builtin(n == "countOneBits" ? B_COUNT_ONES : B_LEADING_ZEROS, n, U32, {x});
      }
      if (n == "mat2x2f" || n == "mat3x3f" || n == "mat4x4f") {
        int k = n[3] - '0';
        arity(t, n, a.size(), (size_t)k);
        std::vector<int> xs;
        for (auto& [e, at] : a) {
          if (e.t != V2 + k - 2) fail(at, n + "() takes its columns, each a vec" + std::to_string(k) + "f, not " + tyName(e.t));
          xs.push_back(e.x);
        }
        return builtin(B_MAT, n, M2 + k - 2, xs);
      }
      if (n == "workgroupBarrier" || n == "storageBarrier") {  // a compute fn's: its workgroup's invocations meet there
        if (sh.stage == GPU_VERTEX || sh.stage == GPU_FRAGMENT)
          fail(t, n + "() is a compute fn's (its workgroup's invocations wait for each other there): this is a gpu " + (sh.stage == GPU_VERTEX ? "vertex" : "fragment") + " fn");
        arity(t, n, a.size(), 0);
        return {sh.node(BUILTIN, VOID, {}, ln(), B_BARRIER, n == "storageBarrier", 0, n), VOID};
      }
      if (n.compare(0, 8, "subgroup") == 0) return subgroup(t, n, a);
      if (n == "u32" || n == "i32" || n == "u64" || n == "i64" || n == "num" || n == "f32") {
        arity(t, n, a.size(), 1);
        if (n == "num") numNote(t);
        int want = n == "u32" ? U32 : n == "i32" ? I32 : n == "u64" ? U64 : n == "i64" ? I64 : F32;
        num(a[0].first, a[0].second);
        return {to(a[0].first, want, a[0].second), want};
      }
      if (n == "sqrt" || n == "floor" || n == "int") {
        arity(t, n, a.size(), 1);
        auto [xs, ty] = numeric(n, a);
        return builtin(n == "sqrt" ? B_SQRT : n == "floor" ? B_FLOOR : B_TRUNC, n == "int" ? "trunc" : n, ty, xs);
      }
      fail(t, n + " is not a gpu fn of this file: a gpu fn calls gpu fns (its file's, or x.name of an import), sqrt, floor, int, f16, vec2f/3f/4f, vec2h/3h/4h, mat2x2f/3x3f/4x4f, unpack4x8unorm, f32Bits, f32FromBits, countOneBits, countLeadingZeros and std/math's functions");
    }
    if (at('.') && peek().t == T_ID) {  // a module's member
      const std::string* m = alias(s);
      if (m) {
        next();
        Tok f = cur;
        int fs = ident();
        const std::string& fn = symName(fs);
        if (const GpuFile* g = sh.module(*m)) {  // an imported file's gpu fn or gpu var
          if (at('(') && !cur.nl) {
            next();
            for (size_t i = 0; i < g->fns.size(); i++)
              if (g->fns[i].sym == fs) return callGpu({g, i}, f, n + "." + fn);
            fail(f, n + "." + fn + " is not a gpu fn: a gpu fn calls only gpu fns, of its file and of files it imports");
          }
          for (size_t i = 0; i < g->vars.size(); i++)
            if (g->vars[i].sym == fs) return gvar({g, i});
          fail(f, n + "." + fn + " is not a gpu var: a gpu fn reads only its parameters, locals and gpu vars");
        }
        if (*m != "math") fail(t, n + " has no gpu fns or gpu vars: a gpu fn calls gpu fns of its file, of files it imports and std/math's functions");
        if (*m == "math" && !(at('(') && !cur.nl)) {
          if (fn == "pi") return {mkLit(M_PI, F32), F32};
          if (fn == "e") return {mkLit(M_E, F32), F32};
        }
        if (*m == "math" && at('(') && !cur.nl) {
          next();
          auto a = args();
          if (fn == "mix") {  // a and b numbers or vectors of one size; t a number, or a vector of theirs
            arity(f, fn, a.size(), 3);
            auto& [x, xt] = a[0];
            auto& [y, yt] = a[1];
            auto& [k, kt] = a[2];
            int ty = isVec(x.t) ? x.t : kind(x, y, xt) == F16 && kind(x, k, xt) == F16 ? F16 : F32;
            if ((isVec(x.t) || isVec(y.t)) && x.t != y.t) fail(yt, "mix() blends values of one type, got " + tyName(x.t) + " and " + tyName(y.t));
            if (isVec(k.t) && k.t != ty) fail(kt, "mix()'s t is a number or a " + tyName(ty) + ", got " + tyName(k.t));
            auto arg = [&](const E& e, const Tok& at) { return isVec(e.t) ? e.x : (num(e, at), to(e, elemOf(ty), at)); };
            int ax = arg(x, xt), bx = arg(y, yt), kx = arg(k, kt);
            return builtin(B_MIX, "mix", ty, {ax, bx, kx});
          }
          if (fn == "smoothstep") {
            arity(f, fn, a.size(), 3);
            std::vector<int> xs;
            for (auto& [e, at] : a)
              if (!isScalar(e.t)) fail(at, "smoothstep() takes numbers, got " + tyName(e.t));
            int ty = kind(a[0].first, a[1].first, a[0].second) == F16 && kind(a[0].first, a[2].first, a[0].second) == F16 ? F16 : F32;
            for (auto& [e, at] : a) xs.push_back(to(e, ty, at));
            return builtin(B_SMOOTHSTEP, "smoothstep", ty, xs);
          }
          for (int d = 0; d < 9; d++) {  // dpdx dpdy fwidth, each plain, Fine and Coarse: a fragment's derivatives
            std::string dn = std::string(d / 3 == 0 ? "dpdx" : d / 3 == 1 ? "dpdy" : "fwidth") + (d % 3 == 1 ? "Fine" : d % 3 == 2 ? "Coarse" : "");
            if (fn != dn) continue;
            if (sh.stage == GPU_VERTEX || sh.stage == GPU_COMPUTE)
              fail(f, "math." + fn + "() is a fragment's (it compares neighbouring pixels): this is a gpu " + (sh.stage == GPU_VERTEX ? "vertex" : "compute") + " fn");
            arity(f, fn, a.size(), 1);
            auto [xs, ty] = numeric(fn, a);
            if (isHalf(ty)) fail(f, "math." + fn + "() takes f32s (WGSL has no f16 derivatives), got " + tyName(ty));
            return {sh.node(BUILTIN, ty, xs, ln(), B_DPDX + d / 3, d % 3, 0, fn), ty};
          }
          for (size_t i = 0; i < sizeof MATH / sizeof *MATH; i++)
            if (fn == MATH[i]) {
              arity(f, fn, a.size(), (size_t)MATH_ARITY[i]);
              auto [xs, ty] = numeric(fn, a);
              return builtin(MATH_OP[i], fn, ty, xs);
            }
        }
        fail(f, "a gpu fn calls std/math's " + std::string("acos asin atan atan2 ceil cos exp log log2 pow sin tan trunc abs min max clamp sign fract mix smoothstep, and in a fragment's dpdx dpdy fwidth (each also Fine and Coarse)") +
                    " and reads math.pi and math.e, not " + *m + "." + fn);
      }
    }
    for (size_t i = 0; i < home.vars.size(); i++)
      if (home.vars[i].sym == s) return gvar({&home, i});
    fail(t, "a gpu fn reads only its parameters, locals and gpu vars: pass " + n + " in as a parameter, or declare it gpu var");
  }
  E gvar(Key k) {
    const TableRef& g = sh.table(k);
    if (g.dims.empty()) return {mk(GVAR, g.elem, {}, g.index), g.elem};
    return {mk(GVAR, TABLE, {}, g.index), TABLE, 0, &g};
  }

  // ---- a function's header, and the whole function, its parameters its first slots ----
  Sig header(std::vector<int>* syms = nullptr) {
    expect(T_ID);  // fn
    ident();
    expect('(');
    Sig g;
    if (!accept(')')) {
      do {
        Tok p = cur;
        int x = ident();
        if (gpuGuessTypes && !at(':')) {  // fut map --gpu, of a plain fn: an untyped parameter as a num
          if (at('=') || at('?')) fail(cur, "its parameter " + symName(x) + " is optional: a gpu fn's are all given");
          g.params.push_back(F32), g.names.push_back(symName(x)), g.consts.push_back(0), g.uniforms.push_back(0);
          if (syms) syms->push_back(x);
          continue;
        }
        if (!accept(':')) fail(p, "give each parameter of a gpu fn a type: " + symName(x) + ": f32");
        Tok pt = cur;
        bool cst = at(T_ID) && symName(cur.sym) == "const" && peek().t == '<';  // const<T>: fixed when the shader is made
        bool imm = at(T_ID) && symName(cur.sym) == "immediate" && peek().t == '<';  // immediate<T>: set with each draw
        bool uni = at(T_ID) && symName(cur.sym) == "uniform" && peek().t == '<';  // uniform<T>: the same for every invocation
        if (cst || imm || uni) next(), next();
        Tok tt = cur;
        g.params.push_back(type()), g.names.push_back(symName(x)), g.consts.push_back(cst), g.uniforms.push_back(uni);
        if (uni) {
          closeAngle();
          if (g.uniAt.t == 0) g.uniAt = pt;
          if (isGroup(g.params.back())) fail(tt, "a group is a parameter as it is: its uniform<T>s are its resources' types (type G = {u: uniform<T>})");
        }
        if (imm) {
          closeAngle();
          if (g.imm >= 0) fail(pt, "a gpu fn takes one immediate<T>: put its values in one struct");
          g.imm = (int)g.params.size() - 1, g.immAt = pt;
          int it = g.params.back();
          bool ok = it == F32 || it == U32 || it == I32 || isVec(it) || isMat(it) || isStruct(it);
          if (isStruct(it))
            for (auto& [_, ft] : sh.u.structs[it - STRUCT].fields) ok = ok && (ft == F32 || ft == U32 || ft == I32 || isVec(ft) || isMat(ft));
          if (!ok) fail(tt, "an immediate<T> is a number, vector or matrix, or a struct of them, not " + tyName(it));
        }
        if (cst) {
          closeAngle();
          int ct = g.params.back();
          if (ct != BOOL && ct != U32 && ct != I32 && ct != F32) fail(tt, "a const parameter is a bool, u32, i32 or f32, not " + tyName(ct));
        }
        if (sh.holdsAtomic(g.params.back())) fail(tt, tyName(g.params.back()) + (isAtomic(g.params.back()) ? " is" : " holds atomics, which are") + " a storage buffer's or workgroup memory's, never a parameter (pass its group)");
        if (isGroup(g.params.back()) && std::count(g.params.begin(), g.params.end(), g.params.back()) > 1)
          fail(pt, "a gpu fn takes a group once: both would be the shader's one " + tyName(g.params.back()));
        if (syms) syms->push_back(x);
      } while (accept(','));
      expect(')');
    }
    if (gpuGuessTypes && !at(':')) {  // a plain fn's result: a num if it returns a value
      Lexer s = lx;
      int depth = 0;
      for (Tok t = cur; t.t != T_EOF; t = s.next()) {
        if (t.t == '{') depth++;
        else if (t.t == '}' && --depth <= 0) break;
        else if (t.t == T_ID && t.sym == K_return && depth > 0) {
          Tok v = s.next();
          if (v.t != '}' && !v.nl && v.t != T_EOF) { g.result = F32; break; }
        }
      }
    }
    if (accept(':')) {
      Tok rt = cur;
      g.result = type();
      if (isGroup(g.result)) fail(rt, groupUse(g.result));
      if (sh.holdsAtomic(g.result)) fail(rt, tyName(g.result) + " holds atomics, which are a storage buffer's or workgroup memory's: a gpu fn doesn't return one");
    }
    return g;
  }
  Fn function(const GpuFnSrc& f) {
    start(f);
    int nameAt = -1;
    {
      Lexer s = lx;
      for (Tok t = cur; t.t && t.t != '('; t = s.next()) if (t.t == T_ID && t.sym >= NKW) nameAt = (int)(t.p - home.src);
    }
    std::vector<int> ps;
    Sig g = header(&ps);
    result = g.result;
    for (int d = 0; !(d == 0 && at('{')); next()) {  // effects, contracts
      if (at(T_EOF)) fail(cur, "expected '{'");
      d += nesting(cur);
    }
    Fn fn;
    fn.name = symName(f.sym), fn.entry = wgslName(home, f.sym), fn.file = home.path;
    fn.params = g.names, fn.types = g.params, fn.consts = g.consts, fn.uniforms = g.uniforms, fn.result = result, fn.immediate = g.imm;
    fn.stage = entry = f.stage, fn.line = f.line, fn.at = nameAt;
    if (entry && g.uniAt.t) fail(g.uniAt, "uniform<T> is a gpu fn's parameter, which its callers give the same for every invocation: an entry point's values are its stage's (its immediates and consts are uniform already)");
    if (g.imm >= 0 && !entry) fail(g.immAt, "immediate<T> is an entry point's parameter (a gpu vertex, fragment or compute fn's): a gpu fn it calls takes a T");
    for (int i = 0; i < 3; i++) fn.size[i] = f.size[i];
    if (entry) checkEntry(fn);
    scopes.emplace_back();
    for (size_t i = 0; i < ps.size(); i++) {
      scopes.back().push_back({ps[i], g.params[i], true, slot(ps[i], g.params[i]), g.consts[i] != 0});
      slots.back().uniform = g.uniforms[i];
    }
    fn.body = block();
    if (result != VOID && !returns(fn.body))
      fail(prev, "this gpu fn returns " + tyName(result) + ", and can reach its end without returning: WGSL needs a return on every path");
    fn.slots = std::move(slots);
    return fn;
  }

  // ---- an entry point: what it takes and returns, each a stage's ----
  int entry = 0;  // the fn being read is an entry point of this stage
  bool varyings(int t) {  // a struct with position: vec4f, which a vertex entry returns and a fragment entry takes
    if (!isStruct(t)) return false;
    for (auto& [n, ft] : sh.u.structs[t - STRUCT].fields) if (n == "position" && ft == V4) return true;
    return false;
  }
  bool input(int t, const char* name) { return isStruct(t) && sh.u.structs[t - STRUCT].name == name; }
  bool attributes(int t) {  // a struct of numbers and vectors (not a built-in's): what vertex buffers give a vertex
    if (!isStruct(t) || input(t, "VertexIn") || input(t, "FragmentIn") || input(t, "ComputeIn") || input(t, "SubgroupIn")) return false;
    for (auto& [_, ft] : sh.u.structs[t - STRUCT].fields)
      if (ft != F32 && ft != U32 && ft != I32 && !(isVec(ft) && !isHalf(ft))) return false;
    return true;
  }
  void checkEntry(const Fn& f) {
    Tok at0 = cur;
    const char* stage = entry == GPU_VERTEX ? "vertex" : entry == GPU_FRAGMENT ? "fragment" : "compute";
    auto bad = [&](const std::string& m) { fail(at0, std::string("a gpu ") + stage + " fn " + m); };
    int seen = 0;
    for (size_t i = 0; i < f.types.size(); i++) {
      int t = f.types[i];
      const std::string& p = f.params[i];
      if (isGroup(t) && sh.u.groups[t - GROUP].workgroup() && entry != GPU_COMPUTE)
        bad("doesn't take workgroup memory (" + p + ": " + tyName(t) + "): its invocations don't share it as a compute fn's workgroup does");
      if (isGroup(t) || f.consts[i] || (int)i == f.immediate) continue;  // its resources (a pipeline's group); a value wgslFor binds; immediates
      bool attrs = entry == GPU_VERTEX && attributes(t);  // a vertex's values from vertex buffers
      bool ok = entry == GPU_VERTEX ? input(t, "VertexIn") || attrs : entry == GPU_COMPUTE ? input(t, "ComputeIn") || input(t, "SubgroupIn")
              : input(t, "FragmentIn") || varyings(t);
      if (!ok) {
        if (entry == GPU_VERTEX && isStruct(t)) bad("takes its vertex's values (from vertex buffers) as a struct of numbers and vectors: " + p + ": " + tyName(t) + " isn't one");
        bad("takes " + std::string(entry == GPU_VERTEX ? "VertexIn, a struct of its vertex's values," : entry == GPU_COMPUTE ? "ComputeIn, SubgroupIn" : "FragmentIn and the vertex's result, a struct with position: vec4f") + " and groups of resources, not " + p + ": " + tyName(t));
      }
      int kind = varyings(t) || attrs ? 1 : input(t, "SubgroupIn") ? 2 : 0;
      if (seen & (1 << kind)) bad("takes " + std::string(attrs ? "one struct of its vertex's values" : varyings(t) ? "the vertex's result" : tyName(t) + " once"));
      seen |= 1 << kind;
    }
    if (entry == GPU_COMPUTE && f.result != VOID) bad("returns nothing: it writes what it computes to a buffer");
    if (entry == GPU_VERTEX) {
      if (!varyings(f.result)) bad("returns a struct with position: vec4f (where the vertex goes) and what the fragments get, not " + tyName(f.result));
      int n = 0;
      for (auto& [fn, ft] : sh.u.structs[f.result - STRUCT].fields) {
        if (fn == "position") continue;
        if (ft == BOOL) bad("returns what its fragments get, numbers and vectors: " + fn + " is a bool (make it a u32)");
        if (!isScalar(ft) && !isVec(ft)) bad("returns what its fragments get, numbers and vectors: " + fn + " is " + tyName(ft));
        n++;
      }
      if (n > 15) bad("passes its fragments at most 15 values besides position");
    }
    if (entry == GPU_FRAGMENT) {
      int r = f.result;
      if (r != V4 && r != U32 && !isStruct(r)) bad("returns its pixel's color, a vec4f (or a u32, for an r32uint target), or a struct of colors (and depth: f32), not " + tyName(r));
      if (isStruct(r)) {
        int colors = 0;
        for (auto& [fn, ft] : sh.u.structs[r - STRUCT].fields) {
          if (fn == "depth" && ft == F32) continue;
          if (ft != V4 && ft != U32) bad("returns colors, each a vec4f or a u32 (an r32uint target's), and depth: f32: " + fn + " is " + tyName(ft));
          colors++;
        }
        if (colors > 8) bad("returns at most 8 colors");
      }
    }
  }

  // Whether statement x always returns, as WGSL judges it: a loop may always end (its condition fails, or it breaks).
  bool returns(int x) {
    const Node& n = sh.u.nodes[x];
    auto k = [&](int i) { return sh.u.kid(n, i); };
    switch (n.op) {
      case RETURN: return true;
      case BLOCK:
        for (int i = 0; i < n.nk; i++) if (returns(k(i))) return true;
        return false;
      case IF: {
        if (!n.b) return false;
        int conds = (n.nk - 1) / 2;
        for (int i = 0; i < conds; i++) if (!returns(k(2 * i + 1))) return false;
        return returns(k(n.nk - 1));
      }
      case SWITCH:
        if (!n.b) return false;
        for (int i = 1; i < n.nk; i++) if (!returns(sh.u.kid(sh.u.nodes[k(i)], 0))) return false;
        return true;
    }
    return false;
  }

  // ---- a struct: type Name = {field: type, ...}; or a group of resources, {name: uniform<T> | storage<T>, ...} ----
  void closeAngle() {  // the '>' ending storage<...>; in storage<list<T>>, '>>' is two of them
    if (at(T_SHR)) cur.t = '>', cur.p++;
    else if (!accept('>')) fail(cur, "expected '>'");
  }
  // what a uniform or storage buffer can't hold ("" if it can: numbers, vectors, matrices, and structs and lists of them)
  std::string unshareable(int t) {
    if (isStruct(t)) {
      for (auto& [n, ft] : sh.u.structs[t - STRUCT].fields)
        if (std::string m = unshareable(ft); !m.empty()) return tyName(t) + "'s " + n + (m[0] == 'a' ? " is " : ": ") + m;
      return "";
    }
    if (isArray(t)) return unshareable(sh.u.arrays[t - ARRAY].elem);
    if (t == BOOL) return "a bool (use a u32)";
    return isGroup(t) || t == VOID || t == TABLE ? tyName(t) : "";
  }
  // A resource's type, past uniform< or storage<: T, or (storage) list<T>, a list of no fixed size
  int resource(bool storage, const std::string& field) {
    Tok t = cur;
    int ty;
    if (storage && at(T_ID) && symName(cur.sym) == "list" && peek().t == '<') {
      next(), next();
      int elem = type();
      closeAngle();
      if (isArray(elem)) fail(t, "a storage list holds numbers, vectors, matrices or structs");
      ty = arrayOf(elem, 0);
    } else ty = type();
    closeAngle();
    if (!storage && isStruct(ty))
      for (auto& [n, ft] : sh.u.structs[ty - STRUCT].fields)
        if (isStruct(ft)) fail(t, field + ": a uniform's struct holds numbers, vectors and matrices (WGSL aligns a struct in a uniform to 16 bytes, which its storage layout doesn't): " + tyName(ty) + "'s " + n + " is a struct");
    if (std::string m = unshareable(ty); !m.empty())
      fail(t, field + ": a " + (storage ? "storage buffer" : "uniform") + " holds numbers, vectors, matrices and structs of them: " + (m[0] == 'a' ? "this is " : "") + m);
    if (!storage && sh.holdsAtomic(ty)) fail(t, field + ": a uniform holds no atomics (the GPU only reads it): make it storage<T>");
    return ty;
  }
  Struct strukt(const GpuFnSrc& d, Group& group) {
    start(d);
    next();  // type
    Struct st;
    st.name = symName(ident());
    expect('=');
    Tok t = cur;
    if (!accept('{')) fail(t, "a gpu fn's struct is a type of {fields}: type " + st.name + " = {x: f32, ...}");
    Tok first;
    while (!accept('}')) {
      if (at(T_EOF)) fail(cur, "expected '}'");
      Tok f = cur;
      int s = ident();
      for (auto& [n, _] : st.fields) if (n == symName(s)) fail(f, symName(s) + " is listed twice");
      expect(':');
      bool image = at(T_ID) && (symName(cur.sym) == "texture2d" || symName(cur.sym) == "sampler");
      bool table = at(T_ID) && symName(cur.sym) == "table" && peek().t == '<';
      bool shared = at(T_ID) && symName(cur.sym) == "workgroup" && peek().t == '<';
      bool res = image || table || shared || (at(T_ID) && (symName(cur.sym) == "uniform" || symName(cur.sym) == "storage") && peek().t == '<');
      if (st.fields.empty()) first = f;
      else if (res != !group.bindings.empty())
        fail(res ? f : first, "a type is a struct of values or a group of resources (uniform<T>, storage<T>, texture2d, sampler, table<texture2d, n>): " + st.name + " has both");
      if (res && !group.bindings.empty() && shared != group.workgroup())
        fail(f, "a group of workgroup memory holds only workgroup<T>s (a compute fn's, never bound): " + st.name + " has resources too");
      if (shared) {  // workgroup<T>, workgroup<list<T>, n>: memory a compute fn's workgroup shares
        Binding b;
        next(), next();
        Tok tt = cur;
        b.name = symName(s), b.space = WORKGROUP;
        if (at(T_ID) && symName(cur.sym) == "list" && peek().t == '<') {
          next(), next();
          int elem = type();
          closeAngle();
          if (isArray(elem)) fail(tt, "workgroup memory's list holds numbers, vectors, matrices or structs");
          if (!accept(',') || !at(T_NUM) || !whole(cur.n) || cur.n < 1 || cur.n > 65536)
            fail(cur, "workgroup memory's list has a size, written out: workgroup<list<f32>, 64>");
          b.ty = arrayOf(elem, (uint32_t)cur.n);
          next();
        } else b.ty = type();
        closeAngle();
        if (b.ty == VOID || b.ty == TABLE || isGroup(b.ty) || isResource(b.ty) || b.ty == BOOL)
          fail(tt, "workgroup memory holds numbers, vectors, matrices, atomics and structs of them, or a list of those (workgroup<list<f32>, 64>), not " + tyName(b.ty));
        b.id = st.name + "_" + b.name;
        group.bindings.push_back(b);
        st.fields.push_back({b.name, b.ty});
        accept(',');
        continue;
      }
      if (table) {  // table<texture2d, n>, table<texture2d<unfilterable>, n>: n textures, read by index
        Binding b;
        next(), next();
        Tok tt = cur;
        if (!at(T_ID) || symName(cur.sym) != "texture2d") fail(tt, "a table holds textures: table<texture2d, n> or table<texture2d<unfilterable>, n>");
        next();
        b.name = symName(s), b.ty = TEXTURES, b.space = TABLE_FLOAT;
        if (at('<') && !cur.nl) {
          next();
          if (!at(T_ID) || symName(cur.sym) != "unfilterable") fail(cur, "a table's textures are texture2d, or texture2d<unfilterable>");
          next();
          if (at(T_SHR)) fail(cur, "a table has a size: table<texture2d<unfilterable>, n>");
          expect('>');
          b.space = TABLE_UNFILTERABLE;
        }
        if (!accept(',') || !at(T_NUM) || !whole(cur.n) || cur.n < 1 || cur.n > 1024)
          fail(cur, "a table has a size, the most textures it holds, from 1 to 1024: table<texture2d, 16>");
        b.n = (uint32_t)cur.n;
        next();
        closeAngle();
        for (auto& o : group.bindings)
          if (o.ty == TEXTURES) fail(f, "a group has one table of textures (a pipeline's is the device's one table): " + st.name + " has " + o.name);
        b.id = st.name + "_" + b.name;
        group.bindings.push_back(b);
        st.fields.push_back({b.name, b.ty});
        accept(',');
        continue;
      }
      if (image) {  // texture2d, texture2d<unfilterable>; sampler, sampler<nonfiltering>
        Binding b;
        bool tex = symName(cur.sym) == "texture2d";
        next();
        b.name = symName(s), b.ty = tex ? TEXTURE : SAMPLER, b.space = tex ? TEX_FLOAT : SAMPLER_FILTERING;
        if (at('<') && !cur.nl) {
          next();
          Tok kt = cur;
          std::string k = at(T_ID) ? symName(cur.sym) : "";
          if (tex && k == "unfilterable") b.space = TEX_UNFILTERABLE;
          else if (tex && k == "u32") b.space = TEX_UINT, b.ty = UTEXTURE;
          else if (!tex && k == "nonfiltering") b.space = SAMPLER_NONFILTERING;
          else fail(kt, tex ? "a texture2d is filterable, or texture2d<unfilterable> (read with load() or a nonfiltering sampler), or texture2d<u32> (whole numbers, read with load())" : "a sampler filters, or is sampler<nonfiltering>");
          next();
          closeAngle();
        }
        b.id = st.name + "_" + b.name;
        group.bindings.push_back(b);
        st.fields.push_back({b.name, b.ty});
        accept(',');
        continue;
      }
      if (res) {
        bool storage = symName(cur.sym) == "storage";
        next(), next();
        Binding b;
        b.name = symName(s), b.space = storage ? STORAGE : UNIFORM, b.ty = resource(storage, b.name);
        b.id = st.name + "_" + b.name;
        group.bindings.push_back(b);
        st.fields.push_back({b.name, b.ty});
        accept(',');
        continue;
      }
      // linear<T>, flat<T>, centroid<T>, sample<T>, invariant<vec4f>: how it passes between stages (T on the CPU)
      std::string interp, sampling;
      bool invariant = false;
      int wraps = 0;
      for (;;) {
        if (!at(T_ID) || peek().t != '<') break;
        const std::string w = symName(cur.sym);
        Tok wt = cur;
        if (w == "linear" || w == "flat" || w == "perspective") {
          if (!interp.empty()) fail(wt, symName(s) + " is " + interp + " already");
          interp = w;
        } else if (w == "centroid" || w == "sample") {
          if (!sampling.empty()) fail(wt, symName(s) + " is " + sampling + " already");
          sampling = w;
        } else if (w == "invariant") invariant = true;
        else break;
        next(), next(), wraps++;
      }
      Tok ftk = cur;
      int ft = type();
      for (int i = 0; i < wraps; i++) closeAngle();
      if (ft == VOID || ft == TABLE || isGroup(ft)) fail(f, "a struct's fields are numbers, bools, vectors, matrices and structs");
      std::string attr;
      if (wraps) {
        if (!isScalar(ft) && !isVec(ft)) fail(ftk, "linear, flat, centroid, sample and invariant are for numbers and vectors passed between stages, not " + tyName(ft));
        if (invariant && (symName(s) != "position" || ft != V4)) fail(f, "invariant is position's (a vec4f): the same computation gives the same position in each pipeline");
        if (symName(s) == "position" && (!interp.empty() || !sampling.empty())) fail(ftk, "position isn't blended: the GPU puts each pixel's there (it can be invariant<vec4f>)");
        if (isInt(ft) && !interp.empty() && interp != "flat") fail(ftk, "a " + tyName(ft) + " isn't blended: it passes flat");
        if (interp == "flat" && !sampling.empty()) fail(ftk, "a flat value isn't sampled: " + sampling + " is for blended ones");
        if (isInt(ft) && !sampling.empty()) fail(ftk, "a " + tyName(ft) + " isn't blended: " + sampling + " is for numbers and vectors of f32");
        if (invariant) attr = "@invariant";
        if (!interp.empty() || !sampling.empty())
          attr += std::string(attr.empty() ? "" : " ") + "@interpolate(" + (interp.empty() ? "perspective" : interp) + (sampling.empty() ? "" : ", " + sampling) + ")";
      }
      st.fields.push_back({symName(s), ft});
      st.attrs.resize(st.fields.size());
      st.attrs.back() = attr;
      accept(',');
    }
    if (st.fields.empty()) fail(t, "a struct has fields");
    st.attrs.resize(st.fields.size());
    group.name = st.name;
    return st;
  }

  // ---- a gpu var: var NAME [: num | u32 | list<...>] = a number, or a list of them, or of such lists ----
  Table table(const GpuFnSrc& v) {
    start(v);
    next();  // var
    Table g;
    int name = ident();
    g.name = symName(name);
    size_t want = 0;
    bool typed = accept(':');
    if (typed) {
      int closes = 0;
      for (;;) {
        Tok t = cur;
        int s = ident();
        const std::string& n = symName(s);
        if (n == "list" && at('<')) { next(), want++; continue; }
        if (n == "num" || n == "f32") g.elem = F32, n == "num" ? numNote(t) : void();
        else if (n == "u32") g.elem = U32;
        else if (n == "i32") g.elem = I32;
        else fail(t, "a gpu var's type is f32, u32, i32, or a list<> of them, not " + n);
        break;
      }
      while (closes < (int)want) {
        if (accept('>')) closes++;
        else if (accept(T_SHR)) closes += 2;
        else fail(cur, "expected '>'");
      }
      if (closes != (int)want) fail(prev, "expected '>'");
    }
    if (!accept('=')) fail(cur, "a gpu var needs a value: gpu var " + g.name + " = ...");
    std::vector<Tok> where;
    Tok t = cur;
    leaves(g.vals, g.dims, 0, where);
    if (typed && g.dims.size() != want) fail(t, "gpu var " + g.name + " is " + (want ? "a list" : "a number") + " nested " + std::to_string(want) + " deep, but its value is nested " + std::to_string(g.dims.size()));
    if (!cur.nl && !at(T_EOF)) fail(cur, "a gpu var's value is a number, or a list of them (or of such lists), written out");
    for (size_t i = 0; i < g.vals.size(); i++)
      if (g.elem == U32 && !isU32(g.vals[i])) fail(where[i], lit(g.vals[i]) + " is not a u32 (a whole number from 0 to 4294967295)");
      else if (g.elem == I32 && !isI32(g.vals[i])) fail(where[i], lit(g.vals[i]) + " is not an i32 (a whole number from -2147483648 to 2147483647)");
    g.id = wgslName(home, name);
    return g;
  }
  // A number, or a list of these, all lists at one depth of one length: vals in order, dims each depth's length.
  void leaves(std::vector<double>& vals, std::vector<uint32_t>& dims, size_t depth, std::vector<Tok>& where) {
    Tok t = cur;
    if (accept('[')) {
      uint32_t n = 0;
      while (!accept(']')) {
        if (at(T_EOF)) fail(cur, "expected ']'");
        leaves(vals, dims, depth + 1, where), n++;
        if (!accept(',') && !at(']')) fail(cur, "expected ',' or ']'");
      }
      if (n == 0) fail(t, "a gpu var's lists have something in them");
      if (dims.size() <= depth) dims.resize(depth + 1, 0);
      if (dims[depth] && dims[depth] != n) fail(t, "a gpu var's lists at one depth are one length: this has " + std::to_string(n) + ", another " + std::to_string(dims[depth]));
      dims[depth] = n;
      return;
    }
    bool neg = accept('-');
    if (!accept(T_NUM)) fail(cur, "a gpu var's value is a number, or a list of them (or of such lists), written out");
    if (leafDepth < 0) leafDepth = (int)depth;
    if (leafDepth != (int)depth) fail(t, "a gpu var's lists hold numbers or lists, the same at every depth");
    vals.push_back(neg ? -prev.n : prev.n), where.push_back(t);
  }
  int leafDepth = -1;
};

const Sig& GpuCtx::sig(Key k) {
  if (auto it = sigs.find(k); it != sigs.end()) return it->second;
  Tr t{*this, *k.first};
  t.start(k.first->fns[k.second]);
  Sig g = t.header();
  return sigs[k] = g;
}
const TableRef& GpuCtx::table(Key k) {
  if (auto it = tables.find(k); it != tables.end()) return it->second;
  Tr t{*this, *k.first};
  Table g = t.table(k.first->vars[k.second]);
  TableRef r{g.name, (int)u.tables.size(), g.elem, g.dims};
  u.tables.push_back(std::move(g));
  return tables[k] = std::move(r);
}
int GpuCtx::strukt(Key k, const GpuFile& at, const Tok& from) {
  if (auto it = structOf.find(k); it != structOf.end()) return it->second;
  if (std::find(busy.begin(), busy.end(), k) != busy.end())
    failed(at, from.p, from.line, "a struct can't hold itself, directly or through others"), abort();
  busy.push_back(k);
  Tr t{*this, *k.first};
  Group g;
  Struct st = t.strukt(k.first->types[k.second], g);
  busy.pop_back();
  for (auto& o : u.structs)  // WGSL has one struct of a name, and structs keep theirs
    if (o.name == st.name)
      failed(at, from.p, from.line, "two files' structs are named " + st.name + ", and a shader holds one struct of a name: rename one"), abort();
  for (auto& o : u.groups)
    if (o.name == st.name)
      failed(at, from.p, from.line, "two files' groups are named " + st.name + ", and a shader holds one group of a name: rename one"), abort();
  if (!g.bindings.empty()) {  // a group: its resources are the shader's, named Group_name
    u.groups.push_back(std::move(g));
    return structOf[k] = GROUP + (int)u.groups.size() - 1;
  }
  u.structs.push_back(std::move(st));
  return structOf[k] = STRUCT + (int)u.structs.size() - 1;
}

// ---- WGSL, from a unit ----
// a texture method on a table's texture, as its helper has it: its name, and a sample's sampler (sample Pics_smooth: the
// helper fut_table_sample__Pics_smooth(i, uv), the sampler the module's, as Dawn's resource tables want it)
std::string tableOp(const Unit& u, const Node& n) {
  static const char* const ops[] = {"sample", "sampleLevel", "sampleBias", "sampleGrad", "load", "width", "levels"};
  std::string op = n.a == B_TSIZE && n.b ? "height" : ops[n.a - B_TSAMPLE];
  if (n.a <= B_TSAMPLE_GRAD) {
    const Node& sm = u.nodes[u.kid(n, 1)];
    op += " " + u.groups[u.nodes[u.kid(sm, 0)].ty - GROUP].bindings[sm.a].id;
  }
  return op;
}
// ---- subgroups: each operation a one-line fn, fut_sg_<op>_<type>, calling WGSL's; or, where the device has none,
// doing it in workgroup memory (emulateSubgroups) as the CPU does: subgroups of 32 by local index, sums in their order
const char* const SG_OPS[] = {"add", "mul", "min", "max", "and", "or", "xor", "exclusiveAdd", "inclusiveAdd", "exclusiveMul", "inclusiveMul",
                              "all", "any", "elect", "broadcast", "broadcastFirst", "shuffle", "shuffleXor", "shuffleUp", "shuffleDown"};
const char* const SG_WGSL[] = {"subgroupAdd", "subgroupMul", "subgroupMin", "subgroupMax", "subgroupAnd", "subgroupOr", "subgroupXor",
                               "subgroupExclusiveAdd", "subgroupInclusiveAdd", "subgroupExclusiveMul", "subgroupInclusiveMul", "subgroupAll",
                               "subgroupAny", "subgroupElect", "subgroupShuffle", "subgroupBroadcastFirst", "subgroupShuffle",
                               "subgroupShuffleXor", "subgroupShuffleUp", "subgroupShuffleDown"};  // (a broadcast's id needn't be const: a shuffle)
std::string sgName(int op, const std::string& t) { return op == S_ELECT ? "fut_sg_elect" : std::string("fut_sg_") + SG_OPS[op] + "_" + t; }
bool sgTakesId(int op) { return op == S_BROADCAST || op >= S_SHUFFLE; }
std::string sgNative(int op, const std::string& t) {
  if (op == S_ELECT) return "fn fut_sg_elect() -> bool { return subgroupElect(); }\n";
  bool id = sgTakesId(op);
  return "fn " + sgName(op, t) + "(x: " + t + (id ? ", d: u32" : "") + ") -> " + t + " { return " + SG_WGSL[op] + "(x" + (id ? ", d" : "") + "); }\n";
}
struct SgTy { std::string t, a; int n; char e; };  // a type, what it adds up in (f16s in f32s, as the CPU), its words, f h u i b
bool sgTy(const std::string& t, SgTy& s) {
  static const char* const scalars[] = {"f32", "f16", "u32", "i32", "bool"};
  static const char es[] = "fhuib";
  for (int i = 0; i < 5; i++) if (t == scalars[i]) return s = {t, i == 1 ? "f32" : t, 1, es[i]}, true;
  if (t.size() == 5 && t.compare(0, 3, "vec") == 0 && t[3] >= '2' && t[3] <= '4' && (t[4] == 'f' || t[4] == 'h'))
    return s = {t, t.substr(0, 4) + "f", t[3] - '0', t[4]}, true;
  return false;
}
std::string sgPack(const SgTy& s, int K) {  // x as K words
  std::string x = s.e == 'h' ? s.a + "(x)" : "x", w;
  if (s.n == 1) w = s.e == 'u' ? x : s.e == 'b' ? "select(0u, 1u, x)" : "bitcast<u32>(" + x + ")";
  else w = "bitcast<vec" + std::to_string(s.n) + "u>(" + x + ")";
  if (K == s.n) return w;
  std::string pad;
  for (int i = s.n; i < K; i++) pad += ", 0u";
  return "vec" + std::to_string(K) + "u(" + w + pad + ")";
}
std::string sgUnpack(const SgTy& s, int K, const std::string& j) {  // invocation j's, in what it adds up in
  std::string w = "fut_sg[" + j + "]";
  if (K > s.n) w += s.n == 1 ? ".x" : s.n == 2 ? ".xy" : ".xyz";
  if (s.n > 1) return "bitcast<" + s.a + ">(" + w + ")";
  return s.e == 'u' ? w : s.e == 'b' ? "(" + w + " != 0u)" : s.e == 'i' ? "bitcast<i32>(" + w + ")" : "bitcast<f32>(" + w + ")";
}
std::string sgEmulated(int op, const SgTy& s, int K) {
  if (op == S_ELECT) return "fn fut_sg_elect() -> bool { return fut_sg_lid % 32u == 0u; }\n";
  bool id = sgTakesId(op);
  std::string f = "fn " + sgName(op, s.t) + "(x: " + s.t + (id ? ", d: u32" : "") + ") -> " + s.t + " { ";
  f += "let me = fut_sg_lid % 32u; let b = fut_sg_lid - me; let m = min(32u, fut_sg_n - b); workgroupBarrier(); fut_sg[fut_sg_lid] = " + sgPack(s, K) + "; workgroupBarrier(); ";
  auto ret = [&](const std::string& e) { return s.e == 'h' ? s.t + "(" + e + ")" : e; };
  if (op == S_ALL || op == S_ANY)
    return f + "var acc = " + (op == S_ALL ? "true" : "false") + "; for (var i = 0u; i < 32u; i++) { if i < m { acc = acc " + (op == S_ALL ? "&&" : "||") + " " + sgUnpack(s, K, "b + i") + "; } } return acc; }\n";
  if (op == S_BROADCAST_FIRST) return f + "return " + ret(sgUnpack(s, K, "b")) + "; }\n";
  if (id) {
    std::string from = op == S_SHUFFLE_XOR ? "(me ^ d)" : op == S_SHUFFLE_UP ? "(me - d)" : op == S_SHUFFLE_DOWN ? "(me + d)" : "d";
    std::string ok = op == S_SHUFFLE_XOR ? "(me ^ d) < m" : op == S_SHUFFLE_UP ? "d <= me" : op == S_SHUFFLE_DOWN ? "d < m - me" : "d < m";
    return f + "var r: " + s.t + "; if " + ok + " { r = " + ret(sgUnpack(s, K, "b + " + from)) + "; } return r; }\n";
  }
  int b = op;  // a reduction, or a scan: over those before me (exclusive) or up to me (inclusive)
  std::string end = op == S_EXCLUSIVE_ADD || op == S_EXCLUSIVE_MUL ? "me" : op == S_INCLUSIVE_ADD || op == S_INCLUSIVE_MUL ? "me + 1u" : "m";
  if (b == S_EXCLUSIVE_ADD || b == S_INCLUSIVE_ADD) b = S_ADD;
  if (b == S_EXCLUSIVE_MUL || b == S_INCLUSIVE_MUL) b = S_MUL;
  std::string init = b == S_ADD || b == S_OR || b == S_XOR ? s.a + "(0)" : b == S_MUL ? s.a + "(1)" : b == S_AND ? (s.e == 'i' ? "-1i" : "0xffffffffu") : sgUnpack(s, K, "b");
  std::string start = b == S_MIN || b == S_MAX ? "1u" : "0u", v = sgUnpack(s, K, "b + i");
  std::string step = b == S_ADD ? "acc + " + v : b == S_MUL ? "acc * " + v : b == S_MIN ? "min(acc, " + v + ")" : b == S_MAX ? "max(acc, " + v + ")"
                   : std::string("acc ") + (b == S_AND ? "&" : b == S_OR ? "|" : "^") + " " + v;
  return f + "var acc: " + s.a + " = " + init + "; for (var i = " + start + "; i < 32u; i++) { if i < " + end + " { acc = " + step + "; } } return " + ret("acc") + "; }\n";
}
struct Wgsl {
  const Unit& u;
  std::string out;
  std::set<std::pair<int, std::string>> sg;  // the subgroup operations its fns call: (op, type)
  const Node& at(int x) { return u.nodes[x]; }
  std::string ty(int t) { return gpu::wgslTy(u, t); }
  std::string list(const Node& n, int from = 0) {
    std::string s;
    for (int i = from; i < n.nk; i++) s += (i > from ? ", " : "") + ex(u.kid(n, i));
    return s;
  }
  std::string ex(int x) {
    const Node& n = at(x);
    auto k = [&](int i) { return ex(u.kid(n, i)); };
    switch (n.op) {
      case LIT:
        if (n.ty == BOOL) return n.n ? "true" : "false";
        if (n.ty == U32) return u32Lit(n.n);
        if (n.ty == I32) return n.a ? "(" + i32Lit(n.n) + ")" : i32Lit(n.n);
        if (isWide(n.ty)) {
          uint64_t b = n.bits;
          return "vec2u(" + u32Lit((double)(uint32_t)b) + ", " + u32Lit((double)(uint32_t)(b >> 32)) + ")";
        }
        if (n.ty == F16) return n.a ? "(" + lit(n.n) + "h)" : lit(n.n) + "h";
        return n.a ? "(" + lit(n.n) + ")" : lit(n.n);
      case LOCAL: return slotName(n.a);
      case GVAR: return u.tables[n.a].id;
      case INDEX: return k(0) + "[" + k(1) + "]";
      case FIELD:
        if (isGroup(at(u.kid(n, 0)).ty)) return u.groups[at(u.kid(n, 0)).ty - GROUP].bindings[n.a].id;  // a resource
        return k(0) + "." + n.s;
      case SWIZZLE: return k(0) + "." + n.s;
      case METHOD: return n.s + "(" + list(n) + ")";
      case NEG: return isWide(n.ty) ? "fut_neg64(" + k(0) + ")" : "(-" + k(0) + ")";
      case NOT: return "(!" + k(0) + ")";
      case BIN: {
        std::string a = k(0), b = k(1);
        if (int lt = at(u.kid(n, 0)).ty; isWide(lt)) {  // fut_int64's
          const std::string& o = n.s;
          std::string su = lt == I64 ? "fut_i64_" : "fut_u64_";
          if (o == "&" || o == "|" || o == "^") return "(" + a + " " + o + " " + b + ")";
          if (o == "+") return "fut_add64(" + a + ", " + b + ")";
          if (o == "-") return "fut_sub64(" + a + ", " + b + ")";
          if (o == "*") return "fut_mul64(" + a + ", " + b + ")";
          if (o == "/") return su + "div(" + a + ", " + b + ")";
          if (o == "%") return su + "mod(" + a + ", " + b + ")";
          if (o == "<<") return "fut_shl64(" + a + ", " + b + ")";
          if (o == ">>") return su + "shr(" + a + ", " + b + ")";
          if (o == "==") return "fut_eq64(" + a + ", " + b + ")";
          if (o == "!=") return "(!fut_eq64(" + a + ", " + b + "))";
          if (o == "<") return su + "lt(" + a + ", " + b + ")";
          if (o == ">") return su + "lt(" + b + ", " + a + ")";
          if (o == "<=") return "(!" + su + "lt(" + b + ", " + a + "))";
          if (o == ">=") return "(!" + su + "lt(" + a + ", " + b + "))";
        }
        if (n.b && n.ty == I32) return "fut_imod(" + a + ", " + b + ")";
        if (n.b) return "(" + a + " - " + b + " * floor(" + a + " / " + b + "))";
        return "(" + a + " " + n.s + " " + b + ")";
      }
      case SELECT: return "select(" + k(2) + ", " + k(1) + ", " + k(0) + ")";
      case CONV: {
        int from = at(u.kid(n, 0)).ty;
        if (isWide(n.ty)) {
          if (isWide(from)) return k(0);  // (the same bits)
          if (from == U32) return "vec2u(" + k(0) + ", 0u)";
          if (from == I32) return "fut_i64_i32(" + k(0) + ")";  // (a u64 of an i32 too: its bits, sign-extended)
          return std::string(n.ty == U64 ? "fut_u64_f32(" : "fut_i64_f32(") + k(0) + ")";
        }
        if (isWide(from)) {
          if (n.ty == U32) return "(" + k(0) + ").x";
          if (n.ty == I32) return "bitcast<i32>((" + k(0) + ").x)";
          return std::string(from == U64 ? "fut_f32_u64(" : "fut_f32_i64(") + k(0) + ")";
        }
        if (from == F32 && isInt(n.ty)) return "fut_" + ty(n.ty) + "_f32(" + k(0) + ")";
        return ty(n.ty) + "(" + k(0) + ")";
      }
      case CALL: {  // (a group isn't passed: its resources are the shader's)
        std::string s;
        for (int i = 0; i < n.nk; i++)
          if (!isGroup(at(u.kid(n, i)).ty)) s += (s.empty() ? "" : ", ") + ex(u.kid(n, i));
        return n.s + "(" + s + ")";
      }
      case BUILTIN:
        if (isTextureOp(n.a) && at(u.kid(n, 0)).op == INDEX) {  // a table's texture: std/gpu's helper for the device's tables
          std::string op = tableOp(u, n);
          if (size_t sp = op.find(' '); sp != std::string::npos) op.replace(sp, 1, "__");
          std::string s = "fut_table_" + op + "(" + ex(u.kid(at(u.kid(n, 0)), 1));
          for (int i = n.a <= B_TSAMPLE_GRAD ? 2 : 1; i < n.nk; i++) s += ", " + k(i);  // (its sampler in its name)
          return s + ")";
        }
        if (n.a == B_SUBGROUP) {
          std::string t = n.b == S_ELECT ? "" : ty(n.b == S_ALL || n.b == S_ANY ? BOOL : n.ty);
          sg.insert({n.b, t});
          return sgName(n.b, t) + "(" + list(n) + ")";
        }
        if (n.a == B_LENGTH) return "arrayLength(&" + k(0) + ")";
        if (n.a == B_ATOMIC && (at(u.kid(n, 0)).ty == ATOMIC_U64 || at(u.kid(n, 0)).ty == ATOMIC_I64))  // its load (the rest are statements)
          return "vec2u(atomicLoad(&" + k(0) + "[0]), atomicLoad(&" + k(0) + "[1]))";
        if (n.a == B_ATOMIC) return n.s + "(&" + list(n) + ")";
        if (n.a == B_TLOAD) return "textureLoad(" + k(0) + ", vec2u(" + k(1) + ", " + k(2) + "), " + k(3) + ")" + (n.ty == U32 ? ".x" : "");
        if (n.a == B_TSIZE) return "textureDimensions(" + k(0) + ", " + k(1) + ")." + (n.b ? "y" : "x");
        return n.s + "(" + list(n) + ")";
      case STRUCT_: return u.structs[n.a].name + "(" + list(n) + ")";
      case ARRAY_: return ty(n.ty) + "(" + list(n) + ")";
    }
    return "?";
  }
  const Fn* fn = nullptr;
  std::vector<std::string> srcs;  // a fn's lines: each's source (fn's file and line, and its name)
  std::string src;
  void from(int ln) { src = fn->file + ":" + std::to_string(ln) + ", in gpu fn " + fn->name; }
  std::string slotName(int s) { return fn->slots[s].name; }
  void line(int ind, const std::string& s) { out += std::string(2 * ind, ' ') + s + "\n", srcs.push_back(src); }
  void block(int x, int ind) {
    const Node& b = at(x);
    for (int i = 0; i < b.nk; i++) st(u.kid(b, i), ind);
  }
  void st(int x, int ind) {
    const Node& n = at(x);
    auto k = [&](int i) { return u.kid(n, i); };
    from(n.line);
    switch (n.op) {
      case VAR: {
        const Node& v = at(k(0));
        if (v.op == BUILTIN && v.a == B_ATOMIC && v.b == A_COMPARE_EXCHANGE) {  // its result's type has no name in WGSL: a let first
          std::string t = "x_" + slotName(n.a);
          line(ind, "let " + t + " = atomicCompareExchangeWeak(&" + list(v) + ");");
          return line(ind, "var " + slotName(n.a) + ": " + ty(n.ty) + " = " + ty(n.ty) + "(" + t + ".old_value, " + t + ".exchanged);");
        }
        return line(ind, "var " + slotName(n.a) + ": " + ty(n.ty) + " = " + ex(k(0)) + ";");
      }
      case ASSIGN: return line(ind, ex(k(0)) + " = " + ex(k(1)) + ";");
      case IF: {
        int conds = (n.nk - n.b) / 2;
        for (int i = 0; i < conds; i++) line(ind, (i ? "} else if (" : "if (") + ex(k(2 * i)) + ") {"), block(k(2 * i + 1), ind + 1);
        if (n.b) line(ind, "} else {"), block(k(n.nk - 1), ind + 1);
        return line(ind, "}");
      }
      case WHILE: line(ind, "while (" + ex(k(0)) + ") {"), block(k(1), ind + 1); return line(ind, "}");
      case FOR: {
        std::string i = slotName(n.a), end = "t_" + std::to_string(n.b);
        line(ind, "{");
        line(ind + 1, "let " + end + " = " + ex(k(1)) + ";");
        line(ind + 1, "for (var " + i + " = " + ex(k(0)) + "; " + i + " < " + end + "; " + i + (n.ty == U32 ? " += 1u) {" : n.ty == I32 ? " += 1i) {" : " += 1.0) {"));
        block(k(2), ind + 2);
        line(ind + 1, "}");
        return line(ind, "}");
      }
      case RETURN: return line(ind, n.nk ? "return " + ex(k(0)) + ";" : "return;");
      case BREAK: return line(ind, "break;");
      case DISCARD: return line(ind, "discard;");
      case CALL: case BUILTIN:
        if (n.op == BUILTIN && n.a == B_ATOMIC && n.b != A_LOAD && (at(k(0)).ty == ATOMIC_U64 || at(k(0)).ty == ATOMIC_I64)) {
          // a 64-bit atomic's change: its halves' (an add's or sub's carry into the high half after), exact once all are done
          std::string p = "&" + ex(k(0)), v = ex(k(1));
          static const char* const fs[] = {"", "atomicStore", "atomicAdd", "atomicSub", "", "", "atomicAnd", "atomicOr", "atomicXor"};
          std::string f = fs[n.b];
          line(ind, "{");
          line(ind + 1, "let v = " + v + ";");
          if (n.b == A_ADD) line(ind + 1, "let lo = atomicAdd(" + p + "[0], v.x);"), line(ind + 1, "atomicAdd(" + p + "[1], v.y + select(0u, 1u, lo + v.x < lo));");
          else if (n.b == A_SUB) line(ind + 1, "let lo = atomicSub(" + p + "[0], v.x);"), line(ind + 1, "atomicSub(" + p + "[1], v.y + select(0u, 1u, lo < v.x));");
          else line(ind + 1, f + "(" + p + "[0], v.x);"), line(ind + 1, f + "(" + p + "[1], v.y);");
          return line(ind, "}");
        }
        return line(ind, ex(x) + ";");
      case CONTINUE: return line(ind, "continue;");
      case BLOCK:  // a specialization's branch, all that is left of its if (or match)
        if (n.nk) line(ind, "{"), block(x, ind + 1), line(ind, "}");
        return;
      case SWITCH: {
        line(ind, "switch (" + ex(k(0)) + ") {");
        for (int i = 1; i < n.nk; i++) {
          const Node& arm = at(k(i));
          if (arm.b < 0) line(ind + 1, "default: {");
          else {
            std::string cases;
            for (int j = 0; j < arm.b; j++) cases += (j ? ", " : "") + intLit(u.vals[arm.a + j], at(k(0)).ty);
            line(ind + 1, "case " + cases + ": {");
          }
          block(u.kid(arm, 0), ind + 2), line(ind + 1, "}");
        }
        if (!n.b) line(ind + 1, "default: {}");
        return line(ind, "}");
      }
    }
  }
  std::string function(const Fn& f) {
    fn = &f, out = "fn " + f.entry + "(", srcs.clear(), from(f.line), srcs.push_back(src);
    bool first = true;
    auto bound = [&](size_t i) { return !f.bound.empty() && f.consts[i]; };  // a const parameter's value, specialized
    for (size_t i = 0; i < f.params.size(); i++)
      if (!isGroup(f.types[i]) && !bound(i)) out += (first ? "" : ", ") + std::string("p_") + f.params[i] + ": " + ty(f.types[i]), first = false;
    out += ")" + (f.result == VOID ? std::string() : " -> " + ty(f.result)) + " {\n";
    for (size_t i = 0; i < f.params.size(); i++) {
      double v = bound(i) ? f.bound[i] : 0;
      int t = f.types[i];
      if (bound(i)) line(1, "var l_" + f.params[i] + ": " + ty(t) + " = " + (t == BOOL ? (v ? "true" : "false") : t == F32 ? lit(v) : intLit(v, t)) + ";");
      else if (!isGroup(t)) line(1, "var l_" + f.params[i] + " = p_" + f.params[i] + ";");
    }
    block(f.body, 1);
    from(at(f.body).line);  // (its closing brace)
    srcs.push_back(src);
    return out + "}\n";
  }
  std::string strukt(const Struct& st) {
    std::string s = "struct " + st.name + " {\n";
    for (auto& [n, ft] : st.fields) {  // (two atomic<u32>s aligned to 8, where the CPU lays out a u64)
      int e = isArray(ft) ? u.arrays[ft - ARRAY].elem : ft;
      s += std::string("  ") + (e == ATOMIC_U64 || e == ATOMIC_I64 ? "@align(8) " : "") + n + ": " + ty(ft) + ",\n";
    }
    return s + "}\n";
  }
  std::string table(const Table& g) {
    std::string et = ty(g.elem);
    std::vector<std::string> types(g.dims.size() + 1);
    types[g.dims.size()] = et;
    for (size_t d = g.dims.size(); d-- > 0;) types[d] = "array<" + types[d + 1] + ", " + std::to_string(g.dims[d]) + ">";
    size_t k = 0;
    std::function<std::string(size_t)> emit = [&](size_t d) -> std::string {
      if (d == g.dims.size()) { double x = g.vals[k++]; return isInt(g.elem) ? intLit(x, g.elem) : lit(x); }
      std::string s = types[d] + "(";
      for (size_t i = 0; i < g.dims[d]; i++) s += (i ? ", " : "") + emit(d + 1);
      return s + ")";
    };
    return "const " + g.id + ": " + types[0] + " = " + emit(0) + ";\n";
  }
};
}  // namespace

// a shader's WGSL (wgsl's) for a device without subgroups: each fut_sg_ fn done in workgroup memory, each compute entry
// point setting its invocation's place and its workgroup's size first, its SubgroupIn made of those (subgroups of 32).
// Each line where it was, so wgsl's lines still say where each came from.
std::string emulateSubgroups(const std::string& w) {
  std::vector<std::string> ls;
  for (size_t at = 0; at < w.size();) {
    size_t nl = w.find('\n', at);
    if (nl == std::string::npos) nl = w.size() - 1;
    ls.push_back(w.substr(at, nl + 1 - at)), at = nl + 1;
  }
  auto helper = [](const std::string& l, int& op, SgTy& s) {
    if (l.compare(0, 10, "fn fut_sg_") != 0) return false;
    if (l.compare(0, 15, "fn fut_sg_elect") == 0) return op = S_ELECT, s = {"bool", "bool", 1, 'b'}, true;
    size_t p = l.find('(');
    std::string name = l.substr(10, p - 10);
    size_t u_ = name.rfind('_');
    if (u_ == std::string::npos) return false;
    for (op = 0; op < 20 && name.substr(0, u_) != SG_OPS[op]; op++) {}
    return op < 20 && sgTy(name.substr(u_ + 1), s);
  };
  int K = 1, most = 0;
  for (auto& l : ls) {
    int op;
    SgTy s;
    if (helper(l, op, s)) K = std::max(K, s.n == 1 ? 1 : s.n == 2 ? 2 : 4);
  }
  for (size_t i = 0; i < ls.size(); i++) {
    std::string& l = ls[i];
    int op;
    SgTy s;
    if (helper(l, op, s)) { l = sgEmulated(op, s, K); continue; }
    if (l.compare(0, 25, "@" "compute @workgroup_size(") != 0) continue;
    int x = 1, y = 1, z = 1;
    sscanf(l.c_str() + 25, "%d, %d, %d", &x, &y, &z);
    most = std::max(most, x * y * z);
    const std::string sub = ", @builtin(subgroup_invocation_id) sid: u32, @builtin(subgroup_size) ssz: u32";
    if (size_t p = l.find(sub); p != std::string::npos) l.erase(p, sub.size());
    if (i + 1 < ls.size() && ls[i + 1].compare(0, 2, "  ") == 0) {
      std::string& c = ls[i + 1];
      c.insert(2, "fut_sg_lid = li; fut_sg_n = " + std::to_string(x * y * z) + "u; ");
      if (size_t p = c.find("SubgroupIn(sid, ssz)"); p != std::string::npos) c.replace(p, 20, "SubgroupIn(li % 32u, 32u)");
    }
  }
  std::string out;
  for (auto& l : ls) out += l;
  std::string scratch = K == 1 ? "u32" : K == 2 ? "vec2u" : "vec4u";
  return out + "var<private> fut_sg_lid: u32;\nvar<private> fut_sg_n: u32;\nvar<workgroup> fut_sg: array<" + scratch + ", " + std::to_string(most ? most : 256) + ">;\n";
}

const char* tyName(const Unit& u, int t) {
  return isArray(t) ? u.arrays[t - ARRAY].name.c_str() : isGroup(t) ? u.groups[t - GROUP].name.c_str() : t >= STRUCT ? u.structs[t - STRUCT].name.c_str() : TY_NAMES[t];
}

// Which nodes are f32 literals alone, or arithmetic, comparisons, ?: and std/math's functions of only those: WGSL reads an
// unsuffixed literal as an abstract float, and computes such an expression in double when the shader is made, rounding
// it to f32 where it is used (16777216.0 + 1.0 is 16777217.0 there). The CPU does the same (gpu_eval.cpp).
void folds(Unit& u) {
  u.folds.assign(u.nodes.size(), 2);  // 2: not yet known
  std::function<bool(int)> f = [&](int x) -> bool {
    if (u.folds[x] != 2) return u.folds[x];
    const Node& n = u.nodes[x];
    auto all = [&](int from) {
      bool ok = true;
      for (int i = from; i < n.nk; i++) ok = f(u.kid(n, i)) && ok;  // (each kid's known after)
      return ok;
    };
    auto f32s = [&] {
      for (int i = 0; i < n.nk; i++) if (u.nodes[u.kid(n, i)].ty != F32) return false;
      return true;
    };
    bool r = false;
    switch (n.op) {
      case LIT: r = n.ty == F32 || n.ty == BOOL; break;
      case NEG: r = all(0) && n.ty == F32; break;
      case BIN: r = all(0) && f32s() && (n.ty == F32 || (n.ty == BOOL && n.a != T_AND && n.a != T_OR)); break;
      case SELECT: r = all(0) && n.ty == F32; break;
      case BUILTIN: r = all(0) && n.ty == F32 && f32s() && n.a != B_VEC && n.a != B_MAT && n.a != B_UNPACK && n.a != B_SUBGROUP && !isDerivative(n.a); break;
      default: all(0);
    }
    return u.folds[x] = r;
  };
  for (int x = 0; x < (int)u.nodes.size(); x++) f(x);
}

// An entry point's WGSL: a function of its stage, given the GPU's built-ins, that calls the gpu fn with them (as its
// VertexIn, FragmentIn, ComputeIn and the vertex's result) and hands back its result, a vertex's as a struct of
// position and locations (name_io), a fragment's as colors at locations and frag_depth (name_out). Its declarations:
// those structs, then the function.
std::vector<std::pair<std::string, std::string>> entryPoint(const Unit& u, const Fn& f, GpuInfo& r) {
  std::vector<std::pair<std::string, std::string>> out;
  std::vector<int> types;  // what it takes from the GPU: not its const parameters (specialized), nor its groups (-1: its immediates)
  for (size_t i = 0; i < f.types.size(); i++) if (!f.consts[i]) types.push_back((int)i == f.immediate ? -1 : f.types[i]);
  auto name = [&](int t) { return std::string(wgslTy(u, t)); };
  auto fields = [&](int t) -> const std::vector<std::pair<std::string, int>>& { return u.structs[t - STRUCT].fields; };
  // a vertex's result as the stage between: position, then each value at the next location
  auto io = [&](int t) {
    std::string s = "struct " + name(t) + "_io {\n";
    int at = 0;
    const Struct& st = u.structs[t - STRUCT];
    for (size_t i = 0; i < st.fields.size(); i++) {
      auto& [n, ft] = st.fields[i];
      const std::string& a = i < st.attrs.size() ? st.attrs[i] : "";
      if (n == "position") s += "  @builtin(position)" + (a.empty() ? "" : " " + a) + " position: vec4f,\n";
      else s += "  @location(" + std::to_string(at++) + ")" + (!a.empty() ? " " + a : isInt(ft) ? " @interpolate(flat)" : "") + " " + n + ": " + name(ft) + ",\n";
    }
    out.push_back({name(t) + "_io", s + "}\n"});
    return name(t) + "_io";
  };
  auto each = [&](int t, const std::string& from) {  // T(from.a, from.b, ...)
    std::string s;
    for (auto& [n, ft] : fields(t)) s += (s.empty() ? "" : ", ") + from + "." + n;
    return s;
  };
  r.main = f.entry + "_main";
  std::string params, args, body;
  auto arg = [&](const std::string& a) { args += (args.empty() ? "" : ", ") + a; };
  if (f.immediate >= 0) {  // what each draw sets, read by every stage of its pipeline
    int t = f.types[f.immediate];
    r.immediate = name(t), r.immediateSize = byteSize(u, t);
    out.push_back({"fut_immediate", "var<immediate> fut_immediate: " + name(t) + ";\n"});
  }
  if (f.stage == GPU_VERTEX) {
    r.stage = "vertex", r.varyings = name(f.result);
    params = "@builtin(vertex_index) vi: u32, @builtin(instance_index) ii: u32";
    for (int t : types) {
      if (t < 0) { arg("fut_immediate"); continue; }
      if (isGroup(t)) continue;
      if (name(t) == "VertexIn") { arg("VertexIn(vi, ii)"); continue; }
      // its vertex's values, at locations, from one vertex buffer packed tight
      std::string s = "struct " + name(t) + "_in {\n";
      int at = 0;
      for (auto& [n, ft] : fields(t)) {
        s += "  @location(" + std::to_string(at++) + ") " + n + ": " + name(ft) + ",\n";
        r.attributes.push_back(ft == U32 ? "uint32" : ft == I32 ? "sint32" : isVec(ft) ? "float32x" + std::to_string(size(ft)) : "float32");
      }
      out.push_back({name(t) + "_in", s + "}\n"});
      params += ", a: " + name(t) + "_in";
      arg(name(t) + "(" + each(t, "a") + ")");
    }
    std::string t = io(f.result);
    body = "  let r = " + f.entry + "(" + args + ");\n  return " + t + "(" + each(f.result, "r") + ");\n";
    out.push_back({r.main, "@" "vertex fn " + r.main + "(" + params + ") -> " + t + " {\n" + body + "}\n"});
  } else if (f.stage == GPU_FRAGMENT) {
    r.stage = "fragment";
    int vt = -1;
    for (int t : types) if (t >= 0 && name(t) != "FragmentIn" && !isGroup(t)) vt = t;
    std::string coord = vt >= 0 ? "io.position" : "coord";
    params = (vt >= 0 ? "io: " + io(vt) : std::string("@builtin(position) coord: vec4f")) + ", @builtin(front_facing) front: bool";
    if (vt >= 0) r.varyings = name(vt);
    for (int t : types)
      if (t < 0) arg("fut_immediate");
      else if (!isGroup(t)) arg(t == vt ? name(t) + "(" + each(t, "io") + ")" : "FragmentIn(" + coord + ", front)");
    std::string call = f.entry + "(" + args + ")", ret;
    if (f.result == V4 || f.result == U32)
      ret = std::string("@location(0) ") + (f.result == U32 ? "u32" : "vec4f"), body = "  return " + call + ";\n", r.colors = {""}, r.colorTypes = {f.result == U32 ? "u32" : "vec4f"};
    else {
      std::string s = "struct " + name(f.result) + "_out {\n";
      int at = 0;
      for (auto& [n, ft] : fields(f.result))
        if (n == "depth") s += "  @builtin(frag_depth) depth: f32,\n";
        else s += "  @location(" + std::to_string(at++) + ") " + n + ": " + (ft == U32 ? "u32" : "vec4f") + ",\n", r.colors.push_back(n), r.colorTypes.push_back(ft == U32 ? "u32" : "vec4f");
      out.push_back({name(f.result) + "_out", s + "}\n"});
      ret = name(f.result) + "_out";
      body = "  let r = " + call + ";\n  return " + ret + "(" + each(f.result, "r") + ");\n";
    }
    out.push_back({r.main, "@" "fragment fn " + r.main + "(" + params + ") -> " + ret + " {\n" + body + "}\n"});
  } else {
    r.stage = "compute", r.size = f.size[0] * f.size[1] * f.size[2];
    bool sub = false;
    for (int t : types)
      if (t < 0) arg("fut_immediate");
      else if (isGroup(t)) continue;
      else if (name(t) == "SubgroupIn") arg("SubgroupIn(sid, ssz)"), sub = true;
      else arg("ComputeIn(gid.x, gid.y, gid.z, li)");
    std::string size = std::to_string(f.size[0]) + ", " + std::to_string(f.size[1]) + ", " + std::to_string(f.size[2]);
    out.push_back({r.main, "@" "compute @workgroup_size(" + size + ") fn " + r.main + "(@builtin(global_invocation_id) gid: vec3u, @builtin(local_invocation_index) li: u32" +
                               (sub ? ", @builtin(subgroup_invocation_id) sid: u32, @builtin(subgroup_size) ssz: u32" : "") + ") {\n  " + f.entry + "(" + args + ");\n}\n"});
  }
  return out;
}

// The resource groups of the gpu fns going in one shader: each's in its parameters' order, a group seen before keeping its
// place, one none of them uses left out; @group(n) is the n-th. A resource any of them sets is read_write, and then no vertex fn may use it.
std::string bindGroups(const std::vector<const Unit*>& us, std::vector<Bound>& out, std::string& err) {
  std::set<std::string> used;  // a group whose resources none of them reads or sets isn't bound
  for (const Unit* u : us)
    for (auto& g : u->groups)
      if (std::any_of(g.bindings.begin(), g.bindings.end(), [](const Binding& b) { return b.used || b.written; })) used.insert(g.name);
  std::string shared;  // workgroup memory: declared once, never bound
  std::set<std::string> declared;
  for (const Unit* u : us)
    for (int t : u->fns.back().types) {
      if (!isGroup(t) || !u->groups[t - GROUP].workgroup()) continue;
      for (auto& b : u->groups[t - GROUP].bindings)
        if ((b.used || b.written) && declared.insert(b.id).second) shared += "var<workgroup> " + b.id + ": " + wgslTy(*u, b.ty) + ";\n";
    }
  for (const Unit* u : us) {
    const Fn& root = u->fns.back();
    for (int t : root.types) {
      if (!isGroup(t)) continue;
      const Group& g = u->groups[t - GROUP];
      if (!used.count(g.name) || g.workgroup()) continue;
      Bound* b = nullptr;
      for (auto& o : out) if (o.name == g.name) b = &o;
      if (!b) {
        out.push_back({g.name});
        b = &out.back();
        for (auto& r : g.bindings) b->res.push_back({r.name, r.id, wgslTy(*u, r.ty), r.space, false, "", "", r.n});
      }
      if (b->res.size() != g.bindings.size()) { err = "two groups named " + g.name + " differ: rename one"; return ""; }
      for (size_t i = 0; i < g.bindings.size(); i++) {
        auto& r = b->res[i];
        const Binding& x = g.bindings[i];
        if (r.name != x.name || r.type != wgslTy(*u, x.ty) || r.space != x.space) { err = "two groups named " + g.name + " differ: rename one"; return ""; }
        r.written |= x.written;
        if (root.stage == GPU_VERTEX && x.used && r.vertex.empty()) r.vertex = root.name;
        if (x.written && r.setter.empty()) r.setter = root.name;
      }
    }
  }
  std::string s, table;
  for (auto& g : out)
    for (auto& r : g.res)
      if (r.space == TABLE_FLOAT || r.space == TABLE_UNFILTERABLE) {
        if (!table.empty()) { err = "a pipeline's fns read one table of textures (the device's one resource table), and these read " + table + " and " + g.name + "." + r.name; return ""; }
        table = g.name + "." + r.name;
      }
  for (size_t gi = 0; gi < out.size(); gi++)
    for (size_t bi = 0, at = 0; bi < out[gi].res.size(); bi++) {
      auto& r = out[gi].res[bi];
      if (r.space == TABLE_FLOAT || r.space == TABLE_UNFILTERABLE) continue;  // (no binding: std/gpu's helpers read it)
      if (r.written && !r.vertex.empty()) {
        err = out[gi].name + "." + r.name + ": " + r.setter + " sets it, and " + r.vertex + ", a vertex fn, reads it: a vertex fn reads only storage nothing in its pipeline sets (WebGPU's rule)";
        return "";
      }
      std::string space = r.space == UNIFORM ? "<uniform>" : r.space == STORAGE ? r.written ? "<storage, read_write>" : "<storage, read>" : "";
      s += "@group(" + std::to_string(gi) + ") @binding(" + std::to_string(at++) + ") var" + space + " " + r.id + ": " + r.type + ";\n";
    }
  return s + shared;
}

// ---- specialization: each fn copied for the values its const parameters are given (wgslFor's, or a caller's), and
// what those values rule out dropped (an if's branch, a ?:'s side, the rest of && and ||, a match's other arms), so a
// resource only such a branch uses isn't bound. Its WGSL computes what the fn's does, the const parameters vars of
// their values: the CPU runs the fn as it is (its const parameters plain ones), and gets the same.
double f32Of(double n) { return (double)(float)strtod(lit(n).c_str(), nullptr); }  // a number as WGSL reads lit(n)
bool holdsAtomic(const Unit& u, int t) {
  if (isAtomic(t)) return true;
  if (isArray(t)) return holdsAtomic(u, u.arrays[t - ARRAY].elem);
  if (isStruct(t)) for (auto& [_, ft] : u.structs[t - STRUCT].fields) if (holdsAtomic(u, ft)) return true;
  return false;
}
struct Spec {
  const Unit& u;  // as translated
  Unit out;       // u's declarations, and its fns, each for each set of values it is given
  std::map<std::string, int> made;  // a fn's specialized WGSL name -> its index in out.fns
  const Fn* fn = nullptr;           // the fn being copied, and its parameters' values
  const std::vector<double>* vals = nullptr;
  struct Known { bool ok = false; double n = 0; };
  static Known no() { return {}; }
  static Known yes(double n) { return {true, n}; }
  static double wrap(double v, int t) {  // a whole number as a u32's or i32's bits read it
    uint32_t b = (uint32_t)(int64_t)v;
    return t == I32 ? (double)(int32_t)b : (double)b;
  }
  Known known(int x) {  // x's value, if the values of the const parameters fix it (Tr::constant's forms)
    const Node& n = u.nodes[x];
    auto kid = [&](int i) { return u.kid(n, i); };
    if (isHalf(n.ty)) return no();  // (an f16's arithmetic is left to the GPU, and the CPU's run)
    if (isWide(n.ty) || (n.nk && isWide(u.nodes[kid(0)].ty))) return no();  // (and a 64-bit number's)
    switch (n.op) {
      case LIT: return yes(n.ty == F32 ? f32Of(n.n) : n.n);
      case GVAR: return n.ty == TABLE ? no() : yes(n.ty == F32 ? f32Of(u.tables[n.a].vals[0]) : u.tables[n.a].vals[0]);
      case LOCAL: return (size_t)n.a < fn->params.size() && fn->consts[n.a] && !vals->empty() ? yes((*vals)[n.a]) : no();
      case NOT: { Known k = known(kid(0)); return k.ok ? yes(!k.n) : no(); }
      case NEG: {
        Known k = known(kid(0));
        if (!k.ok) return no();
        return yes(n.ty == F32 ? -k.n : wrap(-k.n, n.ty));
      }
      case CONV: {
        Known k = known(kid(0));
        if (!k.ok) return no();
        int from = u.nodes[kid(0)].ty;
        if (n.ty == F32) return yes((double)(float)k.n);
        if (from == F32) return yes(numeric::truncate32(k.n, n.ty == I32));
        return yes(wrap(k.n, n.ty));
      }
      case SELECT: { Known c = known(kid(0)); return c.ok ? known(kid(c.n ? 1 : 2)) : no(); }
      case BIN: {
        Known a = known(kid(0));
        if (n.s == "&&" || n.s == "||") {
          if (!a.ok) return no();
          if (n.s == "&&" ? !a.n : a.n) return yes(a.n);
          return known(kid(1));
        }
        Known b = known(kid(1));
        if (!a.ok || !b.ok) return no();
        const std::string& o = n.s;
        if (o == "==") return yes(a.n == b.n);
        if (o == "!=") return yes(a.n != b.n);
        if (o == "<") return yes(a.n < b.n);
        if (o == "<=") return yes(a.n <= b.n);
        if (o == ">") return yes(a.n > b.n);
        if (o == ">=") return yes(a.n >= b.n);
        if (n.ty == F32) {
          float p = (float)a.n, q = (float)b.n;
          return o == "+" ? yes((double)(p + q)) : o == "-" ? yes((double)(p - q)) : o == "*" ? yes((double)(p * q)) : no();
        }
        uint32_t p = (uint32_t)(int64_t)a.n, q = (uint32_t)(int64_t)b.n;
        if (o == "+") return yes(wrap((double)(uint32_t)(p + q), n.ty));
        if (o == "-") return yes(wrap((double)(uint32_t)(p - q), n.ty));
        if (o == "*") return yes(wrap((double)(uint32_t)(p * q), n.ty));
        if (o == "&") return yes(wrap((double)(p & q), n.ty));
        if (o == "|") return yes(wrap((double)(p | q), n.ty));
        if (o == "^") return yes(wrap((double)(p ^ q), n.ty));
        if (o == "<<") return yes(wrap((double)(uint32_t)(p << (q & 31)), n.ty));
        if (o == ">>") return yes(n.ty == I32 ? (double)((int32_t)p >> (q & 31)) : (double)(p >> (q & 31)));
        return no();
      }
    }
    return no();
  }
  int add(Node n, const std::vector<int>& kids) {
    n.k = (int)out.kids.size(), n.nk = (int)kids.size();
    out.kids.insert(out.kids.end(), kids.begin(), kids.end());
    out.nodes.push_back(std::move(n));
    return (int)out.nodes.size() - 1;
  }
  int block(int line) {  // nothing: an empty BLOCK
    Node b;
    b.op = BLOCK, b.ty = VOID, b.line = line;
    return add(b, {});
  }
  int copy(int x) {
    Node n = u.nodes[x];  // (a copy: out grows)
    auto kid = [&](int i) { return u.kid(n, i); };
    switch (n.op) {
      case IF: {
        int conds = (n.nk - n.b) / 2, last = n.b ? kid(n.nk - 1) : -1;  // last: what runs when no kept condition holds
        std::vector<int> kids;
        for (int i = 0; i < conds; i++) {
          Known k = known(kid(2 * i));
          if (k.ok && !k.n) continue;  // never
          if (k.ok) { last = kid(2 * i + 1); break; }  // always, when reached: what follows never runs
          kids.push_back(copy(kid(2 * i))), kids.push_back(copy(kid(2 * i + 1)));
        }
        if (kids.empty()) return last < 0 ? block(n.line) : copy(last);
        n.b = last >= 0;
        if (last >= 0) kids.push_back(copy(last));
        return add(n, kids);
      }
      case SELECT: {
        Known k = known(kid(0));
        if (k.ok) return copy(kid(k.n ? 1 : 2));
        break;
      }
      case BIN:
        if (n.s == "&&" || n.s == "||") {
          Known k = known(kid(0));
          if (!k.ok) break;
          if (n.s == "&&" ? !k.n : k.n) {
            Node l;
            l.op = LIT, l.ty = BOOL, l.n = k.n, l.line = n.line;
            return add(l, {});
          }
          return copy(kid(1));
        }
        break;
      case WHILE: {
        Known k = known(kid(0));
        if (k.ok && !k.n) return block(n.line);
        break;
      }
      case SWITCH: {
        Known k = known(kid(0));
        if (!k.ok) break;
        int other = -1;
        for (int i = 1; i < n.nk; i++) {
          const Node& arm = u.nodes[kid(i)];
          if (arm.b < 0) other = u.kid(arm, 0);
          for (int j = 0; j < arm.b; j++) if (u.vals[arm.a + j] == k.n) return copy(u.kid(arm, 0));
        }
        return other < 0 ? block(n.line) : copy(other);
      }
      case CALL: {  // the callee for the values of its const parameters, which aren't passed
        const Fn& callee = u.fns[n.a];
        std::vector<double> cv;
        std::vector<int> kids;
        for (int i = 0; i < n.nk; i++) {
          if (!callee.consts[i]) { kids.push_back(copy(kid(i))); continue; }
          Known k = known(kid(i));
          if (!k.ok) ERR("@gpu internal: %s's %s isn't known when the shader is made", callee.name.c_str(), callee.params[i].c_str());
          cv.push_back(k.n);
        }
        n.a = spec(n.a, cv), n.s = out.fns[n.a].entry;
        return add(n, kids);
      }
    }
    std::vector<int> kids;
    for (int i = 0; i < n.nk; i++) kids.push_back(copy(kid(i)));
    return add(n, kids);
  }
  // fn fi for cv, its const parameters' values in order: its index in out.fns, its callees before it
  int spec(int fi, const std::vector<double>& cv) {
    const Fn& f = u.fns[fi];
    Fn nf = f;
    if (!cv.empty()) {
      nf.bound.assign(f.params.size(), 0);
      size_t c = 0;
      nf.entry += "_";
      for (size_t i = 0; i < f.params.size(); i++) {
        if (!f.consts[i]) continue;
        int t = f.types[i];
        double v = t == F32 ? f32Of(cv[c]) : cv[c];
        c++;
        nf.bound[i] = v;
        char b[24];
        if (t == BOOL) snprintf(b, sizeof b, "_%s", v ? "t" : "f");
        else if (t == F32) { float x = (float)v; uint32_t w; memcpy(&w, &x, 4); snprintf(b, sizeof b, "_x%08x", w); }
        else snprintf(b, sizeof b, v < 0 ? "_n%.0f" : "_%.0f", std::fabs(v));
        nf.entry += b;
      }
    }
    if (auto it = made.find(nf.entry); it != made.end()) return it->second;
    const Fn* was = fn;
    const std::vector<double>* wasVals = vals;
    fn = &f, vals = &nf.bound;
    nf.body = copy(f.body);
    fn = was, vals = wasVals;
    out.fns.push_back(std::move(nf));
    return made[out.fns.back().entry] = (int)out.fns.size() - 1;
  }
  void uses(int x) {  // which resources what is left reads and sets
    const Node& n = out.nodes[x];
    if (n.op == FIELD && isGroup(out.nodes[out.kid(n, 0)].ty)) {
      Binding& b = out.groups[out.nodes[out.kid(n, 0)].ty - GROUP].bindings[n.a];
      b.used = true;
      if (holdsAtomic(out, b.ty)) b.written = true;
    }
    if (n.op == ASSIGN) {
      int t = out.kid(n, 0);
      while (out.nodes[t].op != LOCAL && !(out.nodes[t].op == FIELD && isGroup(out.nodes[out.kid(out.nodes[t], 0)].ty))) t = out.kid(out.nodes[t], 0);
      if (out.nodes[t].op == FIELD) out.groups[out.nodes[out.kid(out.nodes[t], 0)].ty - GROUP].bindings[out.nodes[t].a].written = true;
    }
    for (int i = 0; i < n.nk; i++) uses(out.kid(n, i));
  }
};
// u's fns specialized: the last (u's own) for vals, its const parameters' values in order
Unit specialize(const Unit& u, const std::vector<double>& vals) {
  Spec s{u};
  s.out.vals = u.vals, s.out.structs = u.structs, s.out.arrays = u.arrays, s.out.groups = u.groups, s.out.tables = u.tables;
  for (auto& g : s.out.groups) for (auto& b : g.bindings) b.used = b.written = false;
  s.spec((int)u.fns.size() - 1, vals);
  for (auto& f : s.out.fns) s.uses(f.body);
  folds(s.out);
  return std::move(s.out);
}
// text's lines' sources onto out: at's, or none ("")
void sources(std::vector<std::string>& out, const std::string& text, const std::vector<std::string>* at) {
  size_t k = 0;
  for (char c : text)
    if (c == '\n') out.push_back(at && k < at->size() ? (*at)[k] : std::string()), k++;
}
// a unit's WGSL and what it is (r's names, types and the rest); open: its const parameters unbound (no entry point)
void emit(const Unit& u, GpuInfo& r, bool open) {
  Wgsl w{u};
  const Fn& top = u.fns.back();
  r.names = top.params, r.name = top.name, r.entry = top.entry;
  for (int p : top.types) r.types.push_back(gpu::tyName(u, p));
  r.result = top.result == VOID ? "" : gpu::tyName(u, top.result);
  std::string decls, all;
  for (auto& st : u.structs) { std::string s = w.strukt(st); decls += s, r.decls.push_back({st.name, s}); }
  for (auto& g : u.tables) { std::string s = w.table(g); decls += s, r.decls.push_back({g.id, s}); }
  if (std::any_of(u.nodes.begin(), u.nodes.end(), [](const Node& n) { return n.op == BIN && n.b && n.ty == I32; }))
    decls += IMOD, r.decls.push_back({"fut_imod", IMOD});
  if (std::any_of(u.nodes.begin(), u.nodes.end(), [&](const Node& n) { return n.op == CONV && isInt(n.ty) && u.nodes[u.kid(n, 0)].ty == F32; }))
    decls += INT32_CAST, r.decls.push_back({"fut_int32_cast", INT32_CAST});
  if (std::any_of(u.nodes.begin(), u.nodes.end(), [&](const Node& n) { return isWide(n.ty) || (n.nk && isWide(u.nodes[u.kid(n, 0)].ty)); }))
    decls += INT64, r.decls.push_back({"fut_int64", INT64});
  std::vector<Bound> bound;
  std::string err;
  decls += bindGroups({&u}, bound, err);  // (not among decls: wgsl([f, g]) numbers the groups of all)
  std::vector<std::string> allAt;  // all's lines' sources
  for (auto& f : u.fns) {
    std::string s = w.function(f);
    all += s + "\n", r.decls.push_back({f.entry, s}), r.where.push_back({f.entry, w.srcs});
    sources(allAt, s + "\n", &w.srcs);
  }
  for (auto& [op, t] : w.sg) { std::string h = sgNative(op, t); decls += h, r.decls.push_back({sgName(op, t), h}); }
  for (auto& n : u.nodes)  // what its fns call on a table's textures
    if (n.op == BUILTIN && isTextureOp(n.a) && u.nodes[u.kid(n, 0)].op == INDEX && std::find(r.tableOps.begin(), r.tableOps.end(), tableOp(u, n)) == r.tableOps.end())
      r.tableOps.push_back(tableOp(u, n));
  std::sort(r.tableOps.begin(), r.tableOps.end());
  bool sub = std::any_of(u.nodes.begin(), u.nodes.end(), [](const Node& n) { return n.op == BUILTIN && n.a == B_SUBGROUP; }) ||
             std::any_of(u.structs.begin(), u.structs.end(), [](const Struct& s) { return s.name == "SubgroupIn"; });
  bool f16 = std::any_of(u.nodes.begin(), u.nodes.end(), [](const Node& n) { return isHalf(n.ty); });
  for (auto& st : u.structs) for (auto& [_, ft] : st.fields) f16 = f16 || isHalf(ft);
  for (auto& a : u.arrays) f16 = f16 || isHalf(a.elem);
  for (auto& g : u.groups) for (auto& b : g.bindings) f16 = f16 || isHalf(b.ty);
  for (auto& f : u.fns) {
    f16 = f16 || isHalf(f.result);
    for (auto& sl : f.slots) f16 = f16 || isHalf(sl.ty);
  }
  if (f16) r.enables += "enable f16;\n";
  if (sub) r.enables += "enable subgroups;\n";
  if (top.stage) {
    auto eps = entryPoint(u, top, r);
    if (open) {
      r.main.clear();
      for (size_t i = 0; i < top.params.size(); i++) if (top.consts[i]) r.consts.push_back(top.params[i]);
    } else
      for (auto& [name, text] : eps) {
        bool fn = text.compare(0, 1, "@") == 0;
        (fn ? all : decls) += text + (fn ? "\n" : ""), r.decls.push_back({name, text});
        if (fn) sources(allAt, text + "\n", nullptr);
      }
  }
  r.wgsl = decls + (decls.empty() ? "" : "\n") + all;
  sources(r.lines, decls + (decls.empty() ? "" : "\n"), nullptr);
  r.lines.insert(r.lines.end(), allAt.begin(), allAt.end());
}

GpuInfo translate(const GpuFile& file, size_t i, const GpuModule& module, const GpuFail& fail) {
  auto unit = std::make_shared<Unit>();
  GpuCtx sh{module, fail};
  sh.stage = file.fns[i].stage;
  std::map<std::string, const GpuFile*> files;  // each fn's file, by its path
  std::map<Key, char> state;  // 1 translating, 2 translated
  std::function<void(Key, const GpuFile*, const Tok*)> visit = [&](Key k, const GpuFile* in, const Tok* from) {
    const GpuFnSrc& f = k.first->fns[k.second];
    if (state[k] == 2) return;
    if (state[k] == 1) fail(from ? *in : *k.first, from ? from->p : f.p, from ? from->line : f.line, "a gpu fn can't call itself, directly or through others: the GPU has no stack"), abort();
    state[k] = 1;
    files[k.first->path] = k.first;
    sh.at = -1;
    Tr t{sh, *k.first};
    Fn fn = t.function(f);
    for (auto& [d, at] : t.deps) visit(d, k.first, &at);
    sh.u.fns.push_back(std::move(fn));
    state[k] = 2;
  };
  visit({&file, i}, nullptr, nullptr);
  Unit& u = sh.u;
  std::map<std::string, int> fnAt;
  for (size_t f = 0; f < u.fns.size(); f++) fnAt[u.fns[f].entry] = (int)f;
  for (auto& n : u.nodes) if (n.op == CALL) n.a = fnAt[n.s];
  folds(u);
  GpuInfo r;
  r.notes = std::move(sh.nums);
  flow(u, r, sh.stage, [&](const std::string& path, int at, int line, const std::string& m) {
    const GpuFile& g = *files[path];
    const char* p = g.src;
    if (at >= 0) p += at;
    else for (int l = 1; l < line && *p; p++) if (*p == '\n') l++;
    fail(g, p, line, m), abort();
  });
  frames(u);
  auto has = [](const Fn& f) { return std::any_of(f.consts.begin(), f.consts.end(), [](uint8_t c) { return c != 0; }); };
  bool open = has(u.fns.back());  // its own const parameters: wgslFor binds them
  if (!open && std::any_of(u.fns.begin(), u.fns.end(), has)) {  // its callees', which it gives
    auto s = std::make_shared<Unit>(specialize(u, {}));
    emit(*s, r, false);
    r.emitted = s;
  } else
    emit(u, r, open);
  *unit = std::move(u);
  r.unit = std::move(unit);
  return r;
}
// wgslFor's: f's translation for vals, its const parameters' values in order (none: as translated)
GpuInfo specialized(const GpuInfo& f, const std::vector<double>& vals) {
  GpuInfo r;
  auto s = std::make_shared<Unit>(specialize(*f.unit, vals));
  emit(*s, r, false);
  r.unit = f.unit, r.emitted = s;
  return r;
}
}  // namespace gpu

GpuInfo wgslOf(const GpuFile& file, size_t i, const GpuModule& module, const GpuFail& fail) { return gpu::translate(file, i, module, fail); }
bool gpuGuessTypes;

// How alike a gpu fn's results are on the CPU (gpu_eval.cpp: exact f32) and on a GPU: 0 the same bits; 1 within a
// tolerance (WGSL lets a GPU fuse a * b + c, and its divisions, square roots, sin, exp, pow, ... may be an ulp or a few
// off; a sampler's filtering); 2 they depend on the order invocations run in (a float sum across a subgroup, an
// atomic's exchange). why and line: the first thing that makes it so, of the worst kind.
int gpuExactness(const gpu::Unit& u, std::string& why, std::string& file, int& line) {
  using namespace gpu;
  int worst = 0;
  auto see = [&](int k, const gpu::Node& n, const std::string& w) {
    if (k <= worst) return;
    worst = k, why = w, line = n.line;
  };
  auto isFloat = [](int t) { return t == F32 || t == F16 || isVec(t) || isMat(t); };
  for (const gpu::Fn& f : u.fns) {
    int before = worst;
    std::vector<int> todo{f.body};
    while (!todo.empty()) {
      int x = todo.back();
      todo.pop_back();
      if (x < 0) continue;
      const gpu::Node& n = u.nodes[x];
      for (int i = 0; i < n.nk; i++) todo.push_back(u.kid(n, i));
      if (n.op == gpu::BUILTIN) {
        switch (n.a) {
          case B_SQRT: case B_POW: case B_SMOOTHSTEP: case B_ACOS: case B_ASIN: case B_ATAN: case B_ATAN2: case B_COS: case B_EXP:
          case B_LOG: case B_LOG2: case B_SIN: case B_TAN:
            see(1, n, n.s + "(), which a GPU computes to within a few ulps, not exactly"); break;
          case B_MIX: if (isFloat(n.ty)) see(1, n, "mix(), whose multiply-add a GPU may fuse"); break;
          case B_TSAMPLE: case B_TSAMPLE_LEVEL: case B_TSAMPLE_BIAS: case B_TSAMPLE_GRAD: see(1, n, "a texture's " + n.s + "(), filtered as each GPU filters"); break;
          case B_DPDX: case B_DPDY: case B_FWIDTH: if (n.b == 0) see(1, n, n.s + "(), fine or coarse as the GPU likes"); break;
          case B_SUBGROUP:
            if (isFloat(n.ty) && (n.b == S_ADD || n.b == S_MUL || (n.b >= S_EXCLUSIVE_ADD && n.b <= S_INCLUSIVE_MUL)))
              see(2, n, n.s + "() of floats, summed in the order the GPU's lanes are");
            break;
          case B_ATOMIC:
            if (n.b == A_EXCHANGE || n.b == A_COMPARE_EXCHANGE || n.b == A_STORE) see(2, n, "an atomic's " + n.s + "(): which invocation's comes last is the GPU's order");
            break;
        }
      } else if (n.op == gpu::METHOD && (n.s == "length" || n.s == "normalize" || n.s == "distance")) {
        see(1, n, n.s + "(), a square root a GPU computes to within a few ulps");
      } else if (n.op == gpu::BIN && isFloat(n.ty)) {
        if (n.s == "/") see(1, n, "a division of floats, which a GPU computes to within a few ulps");
        else if (n.s == "+" || n.s == "-")
          for (int i = 0; i < 2; i++)
            if (const gpu::Node& k = u.nodes[u.kid(n, i)]; k.op == gpu::BIN && k.s == "*" && isFloat(k.ty)) { see(1, n, "a * b " + n.s + " c, which a GPU may fuse into one rounding"); break; }
      }
    }
    if (worst > before) file = f.file;
  }
  return worst;
}

// ---- what the runtime keeps: each gpu fn's translation, by its function's name ----
static Mutex gpuMu;
static std::unordered_map<int, GpuInfo> gpuInfos;
static void forget();  // what was made of the translations (below)
void gpuInfoSet(int sym, GpuInfo i) {
  std::lock_guard g(gpuMu);
  if (void* code = gpuInfos[sym].cpuCode) jitRetire((CodeUnit*)code);
  if (void* code = gpuInfos[sym].dispatchCode) jitRetire((CodeUnit*)code);
  if (void* code = gpuInfos[sym].serialDispatchCode) jitRetire((CodeUnit*)code);
  if (void* code = gpuInfos[sym].orderedDispatchCode) jitRetire((CodeUnit*)code);
  gpuInfos[sym] = std::move(i);
  forget();
}
std::shared_ptr<const gpu::Unit> gpuUnitOf(int sym, void** cpuCode, void** dispatchCode, void** serialDispatchCode,
                                          bool* cpuEffects, void** orderedDispatchCode) {
  std::lock_guard g(gpuMu);
  auto it = gpuInfos.find(sym);
  if (cpuCode) *cpuCode = it == gpuInfos.end() ? nullptr : it->second.cpuCode;
  if (dispatchCode) *dispatchCode = it == gpuInfos.end() ? nullptr : it->second.dispatchCode;
  if (serialDispatchCode) *serialDispatchCode = it == gpuInfos.end() ? nullptr : it->second.serialDispatchCode;
  if (cpuEffects) *cpuEffects = it != gpuInfos.end() && it->second.cpuEffects;
  if (orderedDispatchCode) *orderedDispatchCode = it == gpuInfos.end() ? nullptr : it->second.orderedDispatchCode;
  return it == gpuInfos.end() ? nullptr : it->second.unit;
}
static void unitState(StateIO& io, std::shared_ptr<const gpu::Unit>& p) {
  uint8_t has = p != nullptr;
  io.raw(has);
  if (!has) return;
  gpu::Unit u = io.loading ? gpu::Unit{} : *p;
  io.each(u.nodes, [&](gpu::Node& n) { io.raw(n.op), io.raw(n.ty), io.raw(n.a), io.raw(n.b), io.raw(n.k), io.raw(n.nk), io.raw(n.line), io.raw(n.n), io.raw(n.bits), io.str(n.s); });
  io.pods(u.kids), io.pods(u.vals), io.pods(u.folds), io.pods(u.uniform);
  io.each(u.structs, [&](gpu::Struct& s) {
    io.str(s.name), io.each(s.fields, [&](auto& f) { io.str(f.first), io.raw(f.second); }), io.each(s.attrs, [&](std::string& a) { io.str(a); });
  });
  io.each(u.arrays, [&](gpu::Array& a) { io.raw(a.elem), io.raw(a.n), io.str(a.name); });
  io.each(u.groups, [&](gpu::Group& g) {
    io.str(g.name);
    io.each(g.bindings, [&](gpu::Binding& b) { io.str(b.name), io.str(b.id), io.raw(b.space), io.raw(b.ty), io.raw(b.written), io.raw(b.used), io.raw(b.n); });
  });
  io.each(u.tables, [&](gpu::Table& t) { io.str(t.name), io.str(t.id), io.raw(t.elem), io.pods(t.dims), io.pods(t.vals); });
  io.each(u.fns, [&](gpu::Fn& f) {
    io.str(f.name), io.str(f.entry), io.str(f.file), io.each(f.params, [&](std::string& x) { io.str(x); }), io.pods(f.types);
    io.pods(f.consts), io.pods(f.bound), io.raw(f.immediate);
    io.raw(f.stage), io.raw(f.line), io.raw(f.size[0]), io.raw(f.size[1]), io.raw(f.size[2]);
    io.raw(f.result), io.raw(f.body), io.each(f.slots, [&](gpu::Slot& s) { io.str(s.name), io.raw(s.ty); });
  });
  if (io.loading) gpu::frames(u), p = std::make_shared<const gpu::Unit>(std::move(u));
}
void gpuState(StateIO& io) {
  io.section("gpu");
  std::lock_guard g(gpuMu);
  std::vector<int> syms;
  for (auto& [s, i] : gpuInfos) syms.push_back(s);
  std::sort(syms.begin(), syms.end());
  u32 n = (u32)syms.size();
  io.raw(n);
  if (io.loading) gpuInfos.clear(), forget(), syms.resize(n);
  for (int& s : syms) {
    io.raw(s);
    GpuInfo& i = gpuInfos[s];
    io.str(i.wgsl), io.str(i.entry), io.str(i.name), io.str(i.result);
    io.each(i.names, [&](std::string& x) { io.str(x); }), io.each(i.types, [&](std::string& x) { io.str(x); });
    io.each(i.decls, [&](auto& d) { io.str(d.first), io.str(d.second); });
    io.str(i.stage), io.str(i.main), io.str(i.varyings), io.raw(i.size), io.each(i.attributes, [&](std::string& x) { io.str(x); });
    io.each(i.colors, [&](std::string& x) { io.str(x); }), io.each(i.colorTypes, [&](std::string& x) { io.str(x); }), io.str(i.immediate), io.raw(i.immediateSize), io.each(i.tableOps, [&](std::string& x) { io.str(x); });
    io.str(i.enables);
    io.each(i.consts, [&](std::string& x) { io.str(x); }), io.each(i.lines, [&](std::string& x) { io.str(x); });
    io.each(i.where, [&](auto& w) { io.str(w.first), io.each(w.second, [&](std::string& x) { io.str(x); }); });
    unitState(io, i.unit), unitState(io, i.emitted);
    io.bits(i.cpuCode), io.raw(i.cpuEffects), io.bits(i.dispatchCode), io.bits(i.serialDispatchCode), io.bits(i.orderedDispatchCode);
    if (io.loading && i.cpuCode) i.cpuCode = (void*)codeIn((uintptr_t)i.cpuCode);
    if (io.loading && i.dispatchCode) i.dispatchCode = (void*)codeIn((uintptr_t)i.dispatchCode);
    if (io.loading && i.serialDispatchCode) i.serialDispatchCode = (void*)codeIn((uintptr_t)i.serialDispatchCode);
    if (io.loading && i.orderedDispatchCode) i.orderedDispatchCode = (void*)codeIn((uintptr_t)i.orderedDispatchCode);
    io.each(i.notes, [&](GpuInfo::Note& n) {
      io.str(n.file), io.raw(n.at), io.raw(n.line), io.str(n.code), io.str(n.message), io.raw(n.severity);
      io.str(n.siteFile), io.str(n.through), io.raw(n.siteAt), io.raw(n.siteLine);
    });
  }
}
namespace gpu {
GpuInfo specialized(const GpuInfo& f, const std::vector<double>& vals);
std::string emulateSubgroups(const std::string& w);
}
static const gpu::Unit* emittedOf(const GpuInfo& i) { return i.emitted ? i.emitted.get() : i.unit.get(); }
static std::string joined(const std::vector<std::string>& xs) {
  std::string s;
  for (auto& x : xs) s += (s.empty() ? "" : ", ") + x;
  return s;
}
static void bound(const GpuInfo& i) {  // an entry point's WGSL has its const parameters' values
  if (!i.consts.empty())
    ERR("@argument wgsl(): %s takes const %s: wgslFor(%s, {%s: ...}) makes its WGSL for their values", i.name.c_str(), joined(i.consts).c_str(), i.name.c_str(), i.consts[0].c_str());
}
static GpuInfo gpuInfoOf(V f) {
  if (!is(f, K::Fn)) ERR("@argument wgsl() expects a gpu fn, or a list of them, got %s", typeName(f));
  GpuInfo i;
  bool found = false;
  {  // (no error while holding the lock: an error unwinds past the guard)
    std::lock_guard g(gpuMu);
    auto it = gpuInfos.find(as<Fn>(f)->name);
    if (it != gpuInfos.end()) i = it->second, found = true;
  }
  if (!found) ERR("@argument wgsl(): %s is not a gpu fn (declare it gpu fn %s(...))", symName(as<Fn>(f)->name).c_str(), symName(as<Fn>(f)->name).c_str());
  return i;
}
// The groups of a shader, as std/gpu lays them out: [{name, resources: [{name, type}]}], type WebGPU's binding type
// (uniform, read-only-storage, storage), group n the n-th
static V groupsValue(const std::vector<Bound>& bound) {
  List* gs = make<List>();
  volatile V keep[4] = {box(gs)};
  (void)keep;
  for (auto& b : bound) {
    Map* g = make<Map>();
    keep[1] = box(g);
    gs->v().push_back(box(g));
    List* rs = make<List>();
    keep[2] = box(rs);
    mapPut(g, "name", box(newStr(b.name))), mapPut(g, "resources", box(rs));
    for (auto& x : b.res) {
      Map* m = make<Map>();
      keep[3] = box(m);
      rs->v().push_back(box(m));
      mapPut(m, "name", box(newStr(x.name)));
      static const char* const kinds[] = {"uniform", "storage", "texture-float", "texture-unfilterable", "sampler-filtering", "sampler-nonfiltering", "table-float", "table-unfilterable", "workgroup", "texture-uint"};
      mapPut(m, "type", box(newStr(x.space == gpu::STORAGE && !x.written ? "read-only-storage" : kinds[x.space])));
      if (x.space == gpu::TABLE_FLOAT || x.space == gpu::TABLE_UNFILTERABLE) mapPut(m, "size", box((double)x.n));
    }
  }
  return box(gs);
}
// wgsl([f, g, ...]): their translations in one, each struct, const and fn once (what they share, they share), their
// groups bound (bindGroups), and the entries, in order. Two declarations of one name that differ (structs of one name
// from two files) are an error.
static V wgslOf1(const GpuInfo& i);
static V linesValue(const std::vector<std::string>& lines) {  // each WGSL line's source, or nil
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (auto& x : lines) l->v().push_back(x.empty() ? NIL : box(newStr(x)));
  return box(l);
}
static V wgslOfAll(const std::vector<GpuInfo>& infos) {
  for (auto& i : infos) bound(i);
  for (auto& a : infos)  // a pipeline's stages read one immediate<T>
    for (auto& b : infos)
      if (!a.immediate.empty() && !b.immediate.empty() && a.immediate != b.immediate)
        ERR("@argument wgsl(): %s takes immediate<%s>, and %s immediate<%s>: a pipeline's stages share one", a.name.c_str(), a.immediate.c_str(), b.name.c_str(), b.immediate.c_str());
  std::map<std::string, std::string> seen;
  std::string types, fns, clash;
  std::vector<std::string> fnsAt;  // fns' lines' sources
  for (auto& i : infos)
    for (auto& [name, text] : i.decls) {
      auto [it, fresh] = seen.emplace(name, text);
      if (!fresh) {
        if (it->second != text && clash.empty()) clash = name;
        continue;
      }
      bool fn = text.compare(0, 3, "fn ") == 0 || text.compare(0, 1, "@") == 0;  // (an entry point's wrapper too)
      (fn ? fns : types) += text + (fn ? "\n" : "");
      if (!fn) continue;
      const std::vector<std::string>* at = nullptr;
      for (auto& [n, w] : i.where) if (n == name) at = &w;
      gpu::sources(fnsAt, text + "\n", at);
    }
  if (!clash.empty()) ERR("@argument wgsl(): these gpu fns use two different declarations named %s (structs of one name in two files?): rename one", clash.c_str());
  std::vector<const gpu::Unit*> units;
  for (auto& i : infos) units.push_back(emittedOf(i));
  std::vector<Bound> bound;
  std::string err;
  types += gpu::bindGroups(units, bound, err);
  if (!err.empty()) ERR("@argument wgsl(): %s", err.c_str());
  Map* m = make<Map>();
  volatile V keep[3] = {box(m)};
  (void)keep;
  List* entries = make<List>();
  keep[1] = box(entries);
  for (auto& i : infos) entries->v().push_back(box(newStr(i.entry)));
  mapPut(m, "wgsl", box(newStr(types + (types.empty() ? "" : "\n") + fns))), mapPut(m, "entries", box(entries));
  std::string enables;  // each enable once, in a fixed order
  for (const char* e : {"enable f16;\n", "enable subgroups;\n"})
    for (auto& i : infos) if (i.enables.find(e) != std::string::npos) { enables += e; break; }
  mapPut(m, "enables", box(newStr(enables)));
  if (enables.find("subgroups") != std::string::npos)  // the same, for a device without subgroups
    mapPut(m, "emulated", box(newStr(gpu::emulateSubgroups(types + (types.empty() ? "" : "\n") + fns))));
  std::vector<std::string> lines;
  gpu::sources(lines, types + (types.empty() ? "" : "\n"), nullptr);
  lines.insert(lines.end(), fnsAt.begin(), fnsAt.end());
  mapPut(m, "lines", linesValue(lines));
  List* each = make<List>();  // each fn's wgsl(f) (its stage, its entry point, ...), as it is in this shader
  mapPut(m, "fns", box(each));
  for (auto& i : infos) {
    volatile V x = wgslOf1(i);
    each->v().push_back((V)x);
  }
  keep[2] = groupsValue(bound);
  mapPut(m, "groups", keep[2]);
  return box(m);
}
static V wgslOf1(const GpuInfo& i) {
  bound(i);
  Map* m = make<Map>();
  volatile V keep[3] = {box(m)};
  (void)keep;
  List* names = make<List>();
  keep[1] = box(names);
  List* types = make<List>();
  keep[2] = box(types);
  for (auto& n : i.names) names->v().push_back(box(newStr(n)));
  for (auto& t : i.types) types->v().push_back(box(newStr(t)));
  mapPut(m, "wgsl", box(newStr(i.wgsl))), mapPut(m, "entry", box(newStr(i.entry))), mapPut(m, "name", box(newStr(i.name))), mapPut(m, "result", box(newStr(i.result)));
  if (i.unit && !i.unit->fns.empty())  // where it is declared
    mapPut(m, "file", box(newStr(i.unit->fns.back().file))), mapPut(m, "line", box((double)i.unit->fns.back().line));
  mapPut(m, "names", box(names)), mapPut(m, "types", box(types)), mapPut(m, "lines", linesValue(i.lines));
  mapPut(m, "enables", box(newStr(i.enables)));  // what its WGSL needs first, before any WGSL of yours
  if (i.enables.find("subgroups") != std::string::npos)  // its WGSL for a device without subgroups: in workgroup memory
    mapPut(m, "emulated", box(newStr(gpu::emulateSubgroups(i.wgsl))));
  if (!i.stage.empty())  // an entry point's: its stage, its WGSL entry point, the struct between the stages, its workgroup
    mapPut(m, "stage", box(newStr(i.stage))), mapPut(m, "main", box(newStr(i.main))), mapPut(m, "varyings", box(newStr(i.varyings))), mapPut(m, "size", box((double)i.size));
  if (!i.tableOps.empty()) {  // the texture methods it calls on a table's textures: fut_table_<method>, std/gpu's
    List* ops = make<List>();
    mapPut(m, "tableOps", box(ops));
    for (auto& o : i.tableOps) ops->v().push_back(box(newStr(o)));
  }
  if (!i.immediate.empty())  // its immediate<T>: T, and its size in bytes
    mapPut(m, "immediate", box(newStr(i.immediate))), mapPut(m, "immediateSize", box((double)i.immediateSize));
  if (i.stage == "fragment") {  // its colors' names, a target each ("" for a lone vec4f)
    List* cs = make<List>();
    mapPut(m, "colors", box(cs));
    for (auto& c : i.colors) cs->v().push_back(box(newStr(c)));
    List* ts = make<List>();  // and their types: vec4f, or u32 (an r32uint target's)
    mapPut(m, "colorTypes", box(ts));
    for (auto& c : i.colorTypes) ts->v().push_back(box(newStr(c)));
  }
  if (i.stage == "vertex") {  // its vertex buffer's formats, one for each value of its vertex (none: it has no buffer)
    List* as = make<List>();
    mapPut(m, "attributes", box(as));
    for (auto& a : i.attributes) as->v().push_back(box(newStr(a)));
  }
  if (i.unit) {  // how alike its results are on the CPU and a GPU (gpuExactness): "exact", "tolerance" or "order", and why
    std::string why, file;
    int line = 0, k = gpuExactness(*i.unit, why, file, line);
    mapPut(m, "exact", box(newStr(k == 0 ? "exact" : k == 1 ? "tolerance" : "order")));
    if (k) mapPut(m, "exactWhy", box(newStr(why + " (line " + std::to_string(line) + ")")));
  }
  // what the uniformity analysis says it may cost (fut check's warnings and notes): {line, code, message, severity, file}
  List* ns = make<List>();
  mapPut(m, "notes", box(ns));
  for (auto& n : i.notes) {
    Map* o = make<Map>();
    ns->v().push_back(box(o));
    mapPut(o, "line", box((double)n.line)), mapPut(o, "code", box(newStr(n.code))), mapPut(o, "message", box(newStr(n.message)));
    mapPut(o, "severity", box(n.severity == 2 ? newStr("warning") : newStr("note"))), mapPut(o, "file", box(newStr(n.file)));
  }
  std::vector<Bound> bound;
  std::string err;
  gpu::bindGroups({emittedOf(i)}, bound, err);
  mapPut(m, "groups", groupsValue(bound));
  return box(m);
}
// wgsl(f) and wgsl([f, g]) are frozen, made once for each set of compiled fns (their units: a reload makes new ones),
// so a frame that asks again (std/gpu's kernel(), a check for a reload) gets them at the cost of a lookup
struct Made { V v; std::vector<std::shared_ptr<const gpu::Unit>> units; };  // (held: no other unit takes their address)
static std::unordered_map<std::string, Made> wgslMade;  // (gpuMu) the fns' names and units -> the frozen value
static V n_wgsl(V f) {
  bool one = !is(f, K::List);
  std::vector<V> fs;
  if (one) fs.push_back(f);
  else for (V x : as<List>(f)->v()) fs.push_back(x);
  std::string key = one ? "1" : "n";
  {  // (without copying their infos: a frame may ask each time)
    std::lock_guard g(gpuMu);
    bool all = true;
    for (V x : fs) {
      auto it = is(x, K::Fn) ? gpuInfos.find(as<Fn>(x)->name) : gpuInfos.end();
      if (it == gpuInfos.end()) { all = false; break; }
      char b[48];
      snprintf(b, sizeof b, " %d@%zx", as<Fn>(x)->name, (size_t)(uintptr_t)it->second.unit.get());
      key += b;
    }
    auto it = all ? wgslMade.find(key) : wgslMade.end();
    if (it != wgslMade.end()) return frozenHold(obj(it->second.v)), it->second.v;
  }
  std::vector<GpuInfo> infos;  // (raises what isn't a gpu fn)
  for (V x : fs) infos.push_back(gpuInfoOf(x));
  V v = freezeValue(one ? wgslOf1(infos[0]) : wgslOfAll(infos));  // (the running isolate holds it)
  std::lock_guard g(gpuMu);
  if (wgslMade.size() >= 512) {  // (reloads left these behind)
    for (auto& [k, x] : wgslMade) frozenRelease(obj(x.v));
    wgslMade.clear();
  }
  Made m{v, {}};
  for (auto& i : infos) m.units.push_back(i.unit);
  if (wgslMade.emplace(key, std::move(m)).second) frozenRef(obj(v));
  return v;
}
// wgslFor(f, {name: value}), wgslFor([f, g], {...}): wgsl's, each fn for these values of its const parameters (each
// takes the values of those it has, by name), what they rule out dropped. Each set of values is made once.
static std::map<std::string, GpuInfo> specs;  // a fn's symbol and values -> its translation for them
static V n_wgslFor(V f, V consts) {
  if (!is(consts, K::Map)) ERR("@argument wgslFor(f, consts): consts is a map of const parameters' values, got %s", typeName(consts));
  std::vector<V> fs;
  if (is(f, K::List)) for (V x : as<List>(f)->v()) fs.push_back(x);
  else fs.push_back(f);
  std::set<std::string> taken;
  std::vector<GpuInfo> infos;
  for (V x : fs) {
    GpuInfo base = gpuInfoOf(x);
    const gpu::Fn& top = base.unit->fns.back();
    std::vector<double> vals;
    std::string key = std::to_string(as<Fn>(x)->name);
    for (size_t i = 0; i < top.params.size(); i++) {
      if (!top.consts[i]) continue;
      const std::string& p = top.params[i];
      V v;
      bool method = false;
      if (!fieldOf(consts, intern(p), &v, &method) || method) ERR("@argument wgslFor(): %s takes const %s: give its value (%s: ...)", top.name.c_str(), p.c_str(), p.c_str());
      taken.insert(p);
      int t = top.types[i];
      double n;
      if (t == gpu::BOOL) {
        if (v != TRUE_ && v != FALSE_) ERR("@argument wgslFor(): %s's %s is a bool, got %s", top.name.c_str(), p.c_str(), typeName(v));
        n = v == TRUE_;
      } else {
        if (!isNum(v)) ERR("@argument wgslFor(): %s's %s is a %s, got %s", top.name.c_str(), p.c_str(), gpu::tyName(*base.unit, t), typeName(v));
        n = num(v);
        if (t == gpu::U32 && !(n >= 0 && n <= 4294967295.0 && n == std::floor(n))) ERR("@argument wgslFor(): %s's %s is a u32, a whole number from 0 to 2^32 - 1, got %s", top.name.c_str(), p.c_str(), toStr(v).c_str());
        if (t == gpu::I32 && !(n >= -2147483648.0 && n <= 2147483647.0 && n == std::floor(n))) ERR("@argument wgslFor(): %s's %s is an i32, a whole number from -2^31 to 2^31 - 1, got %s", top.name.c_str(), p.c_str(), toStr(v).c_str());
        if (t == gpu::F32 && n != n) ERR("@argument wgslFor(): %s's %s is NaN", top.name.c_str(), p.c_str());
      }
      vals.push_back(n);
      char b[32];
      snprintf(b, sizeof b, " %.17g", n);
      key += b;
    }
    GpuInfo got;
    bool found = false;
    {
      std::lock_guard g(gpuMu);
      auto it = specs.find(key);
      if (it != specs.end()) got = it->second, found = true;
    }
    if (!found) {
      got = gpu::specialized(base, vals);
      std::lock_guard g(gpuMu);
      specs[key] = got;
    }
    infos.push_back(std::move(got));
  }
  for (auto& [k, x] : as<Map>(consts)->e)
    if (x != ABSENT && !taken.count(toStr(k))) ERR("@argument wgslFor(): none of these gpu fns takes const %s", toStr(k).c_str());
  return is(f, K::List) ? wgslOfAll(infos) : wgslOf1(infos[0]);
}
// The groups a pipeline of fs (a list of gpu fns) takes, by their types' names, in order: wgsl(fs)'s, or with consts
// (nil for none) wgslFor(fs, consts)'s, whose specializations leave out the groups only what they drop used
// Each pipeline's, kept (by its fns and consts' values) until a gpu fn is translated again: a draw or a dispatch asks for
// them each time, and a translation (wgsl()'s) is far too much to make each time.
static std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>> groupNames;
static void forget() { specs.clear(), groupNames.clear(); }  // (gpuMu held)
std::shared_ptr<const std::vector<std::string>> gpuGroupNames(const V* fs, size_t n, V consts) {
  static TLS std::string* keyOf;  // (a thread's: assigned, not freed)
  if (!keyOf) keyOf = new std::string;
  std::string& key = *keyOf;
  key.clear();
  bool keyed = true;
  char b[48];
  for (size_t i = 0; i < n; i++) {
    if (!is(fs[i], K::Fn)) { keyed = false; break; }
    snprintf(b, sizeof b, "%d,", as<Fn>(fs[i])->name), key += b;
  }
  if (consts != NIL) {
    key += "|";
    if (!is(consts, K::Map)) keyed = false;
    else
      for (auto& [k, x] : as<Map>(consts)->e) {
        if (x == ABSENT) continue;
        if (!is(k, K::Str) || !(isNum(x) || x == TRUE_ || x == FALSE_)) { keyed = false; break; }
        key += as<Str>(k)->sv();
        snprintf(b, sizeof b, "=%.17g,", isNum(x) ? num(x) : x == TRUE_ ? 1.0 : 0.0), key += b;
      }
  }
  if (keyed) {
    std::lock_guard g(gpuMu);
    auto it = groupNames.find(key);
    if (it != groupNames.end()) return it->second;
  }
  List* l = make<List>();
  volatile V keep = box(l);
  for (size_t i = 0; i < n; i++) l->v().push_back(fs[i]);
  volatile V w = consts == NIL ? n_wgsl((V)keep) : n_wgslFor((V)keep, consts);
  V gs;
  bool method = false;
  auto out = std::make_shared<std::vector<std::string>>();
  if (fieldOf((V)w, intern("groups"), &gs, &method) && is(gs, K::List))
    for (V g : as<List>(gs)->v()) {
      V nm;
      if (fieldOf(g, intern("name"), &nm, &method) && is(nm, K::Str)) out->push_back(toStr(nm));
    }
  if (keyed) {
    std::lock_guard g(gpuMu);
    groupNames[key] = out;
  }
  return out;
}
void gpuEvalInit();
void gpuInit() { native<n_wgsl>("wgsl"), native<n_wgslFor>("wgslFor"), gpuEvalInit(); }
