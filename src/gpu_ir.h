// A gpu fn's typed form: what wgsl.cpp reads from its source, and what both its WGSL (wgsl.cpp) and the CPU's run of it
// (gpu_eval.cpp) come from, so the two can't drift apart. A unit holds one gpu fn and everything it uses: the gpu fns it
// calls (from its file and the files it imports), their structs and their gpu vars.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gpu {
// A value's type. WHOLE: a whole-number literal, f32 or u32 by where it goes. TABLE: a gpu var list, until indexed.
// I32: a signed whole number. STRUCT + i: the unit's i-th struct. GROUP + i: its i-th resource group. ARRAY + i: its
// i-th array type (a local's, or a storage buffer's, of no fixed size).
// TEXTURE, SAMPLER: a group's texture or sampler, read with its methods (never a value); UTEXTURE: a texture of u32s
// (texture2d<u32>), read with load(). TEXTURES: a group's table of textures, indexed (t[i], a TEXTURE). ATOMIC_U32, ATOMIC_I32: a storage buffer's atomic<u32> and atomic<i32>, read and
// set only by their methods (a B_ATOMIC). F16, V2H V3H V4H: a half (WGSL's f16, enable f16) and vectors of them (vec2h ...),
// on the CPU an f32 word holding the half's value. U64, I64: 64-bit whole numbers, two words (low, high) on the CPU and a
// vec2u in WGSL, which has none, their arithmetic wika_int64's fns; ATOMIC_U64, ATOMIC_I64 an array<atomic<u32>, 2>.
enum Ty : int { F32, U32, BOOL, V2, V3, V4, M2, M3, M4, WHOLE, TABLE, VOID, I32, TEXTURE, SAMPLER, TEXTURES, ATOMIC_U32, ATOMIC_I32,
                F16, V2H, V3H, V4H, UTEXTURE, U64, I64, ATOMIC_U64, ATOMIC_I64, STRUCT = 32, GROUP = 1 << 14, ARRAY = 1 << 16 };
inline bool isStruct(int t) { return t >= STRUCT && t < GROUP; }
inline bool isGroup(int t) { return t >= GROUP && t < ARRAY; }
inline bool isArray(int t) { return t >= ARRAY; }
inline bool isHalfVec(int t) { return t >= V2H && t <= V4H; }
inline bool isVec(int t) { return (t >= V2 && t <= V4) || isHalfVec(t); }  // of f32s or f16s
inline bool isHalf(int t) { return t == F16 || isHalfVec(t); }
inline bool isMat(int t) { return t >= M2 && t <= M4; }
inline bool isScalar(int t) { return t == F32 || t == U32 || t == I32 || t == WHOLE || t == F16; }
inline bool isInt(int t) { return t == U32 || t == I32; }
inline bool isResource(int t) { return t == TEXTURE || t == UTEXTURE || t == SAMPLER || t == TEXTURES; }
inline bool isWide(int t) { return t == U64 || t == I64; }
inline bool isAtomic(int t) { return t == ATOMIC_U32 || t == ATOMIC_I32 || t == ATOMIC_U64 || t == ATOMIC_I64; }
inline int atomicOf(int t) { return t == ATOMIC_I32 ? I32 : t == ATOMIC_U64 ? U64 : t == ATOMIC_I64 ? I64 : U32; }  // what an atomic holds
inline int size(int t) { return isHalfVec(t) ? t - V2H + 2 : isVec(t) ? t - V2 + 2 : t - M2 + 2; }  // a vector's components, a matrix's columns
inline int elemOf(int t) { return isHalf(t) ? F16 : F32; }  // a number's, or a vector's components' (f32 or f16)
inline int vecOf(int e, int n) { return (e == F16 ? V2H : V2) + n - 2; }  // a vector of n of e

enum Op : uint8_t {
  // expressions
  LIT,      // n, of type ty (F32 U32 I32 BOOL WHOLE); a: 1 if written in parentheses (a negated literal)
  LOCAL,    // a: its slot
  GVAR,     // a: the unit's table; ty TABLE until indexed, or its number's type
  INDEX,    // kids: base, index (a table's, a local array's element, a vector's component, a matrix's column)
  FIELD,    // kids: a struct, or a group (a resource: its binding); a: the field; s: its name
  SWIZZLE,  // kids: a vector; s: the components as written (x y z w or r g b a)
  METHOD,   // s: length normalize dot cross distance; kids: the vector, then its argument if any
  NEG,      // kids: a number or a vector
  NOT,      // kids: a bool
  BIN,      // a: the operator's token; s: its text; kids: l, r (converted already); b: 1 for f32 or i32 % (floored)
  SELECT,   // kids: the condition, the value if true, the value if false
  CONV,     // to ty (F32, U32 or I32); kids: the value (between u32 and i32: the same bits)
  CALL,     // s: the callee's WGSL name; a: its fn in the unit; kids: the arguments
  BUILTIN,  // s: the WGSL function; a: a Builtin; kids: the arguments
  STRUCT_,  // a: the struct; kids: its fields, in order
  ARRAY_,   // of type ty (an array); kids: its elements, or none for zeros
  // statements
  BLOCK,     // kids: its statements (a CALL among them: its result unused)
  VAR,       // a: the slot; ty its type; kids: its value
  ASSIGN,    // kids: the target (LOCAL, SWIZZLE of one component of a LOCAL, INDEX of a LOCAL vector or array; or in a
             // storage buffer: its FIELD of a group, INDEX, FIELD and one-component SWIZZLE within it), the value
  IF,        // kids: cond, block, (cond, block)..., then the else block if b
  WHILE,     // kids: cond, block
  FOR,       // a: the slot of i; b: its end's temporary (t_b); kids: from, to, block; ty: i's (F32, U32 or I32)
  RETURN,    // kids: the value, if any
  BREAK,
  CONTINUE,
  DISCARD,   // a fragment's: no pixel
  SWITCH,    // kids: the value (u32 or i32), then its arms; b: 1 if one is the else arm
  ARM,       // kids: its block; a, b: its cases, vals[a .. a + b) (b < 0: the else arm)
};

enum Builtin : int {
  B_VEC, B_MAT, B_UNPACK, B_SQRT, B_FLOOR, B_TRUNC, B_POW, B_MIX, B_SMOOTHSTEP,
  B_ACOS, B_ASIN, B_ATAN, B_ATAN2, B_CEIL, B_COS, B_EXP, B_LOG, B_LOG2, B_SIN, B_TAN, B_ABS, B_MIN, B_MAX, B_CLAMP,
  B_SIGN, B_FRACT, B_LENGTH,  // B_LENGTH: a storage list's length (WGSL's arrayLength)
  B_DPDX, B_DPDY, B_FWIDTH,   // a fragment's derivatives; b: 0 as the GPU likes, 1 fine, 2 coarse (s: dpdxFine, ...)
  // a texture's methods, kids: the texture (a group's FIELD), then: sample: the sampler, uv; sampleLevel: and the level;
  // sampleBias: and the bias; sampleGrad: and ddx, ddy; load: x, y, level (u32s); size: level (b: 0 width, 1 height);
  // levels: nothing
  B_TSAMPLE, B_TSAMPLE_LEVEL, B_TSAMPLE_BIAS, B_TSAMPLE_GRAD, B_TLOAD, B_TSIZE, B_TLEVELS,
  // an atomic's method, kids: the atomic (in a storage buffer), then its arguments; b: an AtomicOp; s: WGSL's function
  // (compareExchange: a var's value alone, its result a CompareExchangeU32 or CompareExchangeI32 {old, exchanged})
  B_ATOMIC,
  // b: 0 workgroupBarrier, 1 storageBarrier: a compute fn's invocations of a workgroup wait for each other there
  B_BARRIER,
  // a subgroup's operation across its invocations (b: a SubgroupOp; s: WGSL's function), kids: its arguments
  B_SUBGROUP,
  // a word's bits as another type (kids: the value): B_FROM_BITS a u32's as an f32 (WGSL's bitcast<f32>), B_BITS an
  // f32's as a u32 (bitcast<u32>); and a u32's bits counted: B_COUNT_ONES (countOneBits), B_LEADING_ZEROS
  // (countLeadingZeros, 32 for 0)
  B_FROM_BITS, B_BITS, B_COUNT_ONES, B_LEADING_ZEROS,
};
enum SubgroupOp { S_ADD, S_MUL, S_MIN, S_MAX, S_AND, S_OR, S_XOR, S_EXCLUSIVE_ADD, S_INCLUSIVE_ADD, S_EXCLUSIVE_MUL,
                  S_INCLUSIVE_MUL, S_ALL, S_ANY, S_ELECT, S_BROADCAST, S_BROADCAST_FIRST, S_SHUFFLE, S_SHUFFLE_XOR,
                  S_SHUFFLE_UP, S_SHUFFLE_DOWN };
enum AtomicOp { A_LOAD, A_STORE, A_ADD, A_SUB, A_MAX, A_MIN, A_AND, A_OR, A_XOR, A_EXCHANGE, A_COMPARE_EXCHANGE };
inline bool isDerivative(int b) { return b >= B_DPDX && b <= B_FWIDTH; }
inline bool isTextureOp(int b) { return b >= B_TSAMPLE && b <= B_TLEVELS; }
inline bool implicitLod(int b) { return b == B_TSAMPLE || b == B_TSAMPLE_BIAS; }  // a level from the quad's derivatives
inline bool isMath(int b) { return b >= B_SQRT && b <= B_FRACT; }
inline constexpr int MATH_I32 = 256;
inline constexpr int MATH_CONVERT = 1 << 24;
inline constexpr int MATH_LOAD_HALF = 1 << 25, MATH_STORE_HALF = 1 << 26;
inline constexpr int MATH_TABLE = 1 << 27, CPU_INLINE_TABLE_SIZE = 32;
inline constexpr int MATH_F32_BITS = 1 << 28, MATH_F32_BUILTIN_BITS = 1 << 29;
inline constexpr int QUAD_GRADIENT = 1 << 17;
inline constexpr int TEXTURE_LOOKUP = 1 << 18, TEXTURE_TABLE_SLOT = 1 << 19;
inline constexpr int TEXTURE_ORDERED = 1 << 20, TEXTURE_FLOAT_BITS = 1 << 21;
inline constexpr int TEXTURE_CONTEXT_SLOT = 9, TEXTURE_FN_SLOT = 10, TEXTURE_INDEX_SLOT = 11;
inline constexpr int TEXTURE_FAULT_SLOT = 12, TEXTURE_ORDER_SLOT = 13;

struct Node {
  uint8_t op = 0;
  int ty = VOID;
  int a = 0, b = 0;
  int k = 0, nk = 0;  // kids[k .. k + nk)
  int line = 0;       // in its fn's file
  int at = -1;        // where it starts there: a byte of the file's source (-1: not known)
  double n = 0;
  uint64_t bits = 0;  // LIT: a wide value, or a large integer token's magnitude before it meets a type
  std::string s;
};
// attrs: each field's WGSL attributes where it passes between stages (@interpolate(linear), @invariant), or ""
struct Struct { std::string name; std::vector<std::pair<std::string, int>> fields; std::vector<std::string> attrs; };
struct Array { int elem; uint32_t n; std::string name; };  // name: its WGSL type, array<elem, n> (n 0: array<elem>)
// A group's resource: a uniform (one value) or storage (a value, or a list of no fixed size), named id in WGSL; or
// workgroup memory (WORKGROUP: a value, or a list of n, ty its array; a group of these is a compute fn's, never bound); or a
// texture (ty TEXTURE: a filterable one, or unfilterable; UTEXTURE: of u32s, TEX_UINT) or a sampler (ty SAMPLER: filtering, or not); or a table of n
// textures (ty TEXTURES), which takes no binding of its group: a pipeline's one table is the device's resource table, or
// a group of its own after its groups (std/gpu).
// written: a fn of the unit sets it (then it is read_write); used: one reads or sets it.
enum Space { UNIFORM, STORAGE, TEX_FLOAT, TEX_UNFILTERABLE, SAMPLER_FILTERING, SAMPLER_NONFILTERING, TABLE_FLOAT, TABLE_UNFILTERABLE, WORKGROUP, TEX_UINT };
struct Binding { std::string name, id; int space = UNIFORM, ty = F32; bool written = false, used = false; uint32_t n = 0; };
struct Group {
  std::string name;
  std::vector<Binding> bindings;
  bool workgroup() const { return !bindings.empty() && bindings[0].space == WORKGROUP; }  // workgroup memory, not resources
};
struct Table { std::string name, id; int elem = F32; std::vector<uint32_t> dims; std::vector<double> vals; };  // id: its WGSL name
struct Slot { std::string name; int ty; bool uniform = false; };  // a parameter or local: name is its WGSL name (l_x); uniform: declared uniform<T>
struct Fn {
  std::string name, entry, file;  // name: as wika calls it; entry: its WGSL name; file: its source's path
  int stage = 0;                  // a GpuStage (compile.h): 0 a plain gpu fn, else an entry point's
  int line = 0;                   // where it is declared, in file
  int size[3] = {1, 1, 1};        // a compute entry's workgroup
  std::vector<std::string> params;  // the parameters' names, as written
  std::vector<int> types;           // and their types (also its first slots)
  std::vector<uint8_t> consts;      // each parameter: 1 if const<T>, its value fixed when the shader is made
  std::vector<uint8_t> uniforms;    // each parameter: 1 if uniform<T>, the same for every invocation (gpu_flow.cpp checks)
  int at = -1;                      // where its name is, a byte of its file's source
  std::vector<double> bound;        // a specialization's (wgsl.cpp): each const parameter's value; empty: none bound
  int immediate = -1;               // an entry point's immediate<T> parameter (on the CPU a T), or -1
  int result = VOID;
  // on the CPU (gpu_eval.cpp's frames(), as the unit is made): each slot's first word in its frame, then the frame's
  // words; and its parameters' words
  std::vector<int> frame;
  int argWords = 0;
  int body = -1;  // a BLOCK
  std::vector<Slot> slots;
};
struct Unit {
  std::vector<Node> nodes;
  std::vector<int> kids;
  std::vector<double> vals;
  std::vector<Struct> structs;  // in the order WGSL declares them (one after those it holds)
  std::vector<Array> arrays;
  std::vector<Group> groups;    // the resource groups its fns take
  std::vector<Table> tables;    // as first used
  std::vector<Fn> fns;          // a callee before its callers; the last is the gpu fn itself
  std::vector<uint8_t> folds;   // each node: 1 if it is f32 literals alone, which WGSL computes as abstract floats
  // each node: 1 if its value is the same for every invocation, wherever the unit's fns are called from, and working it
  // out changes nothing (no stores, atomics, meetings or derivatives): a gang works it out once (gpu_flow.cpp)
  std::vector<uint8_t> uniform;
  int kid(const Node& n, int i) const { return kids[n.k + i]; }
};

// Values in compiled CPU calls use the same scalar order as the evaluator, with one
// native word for each 64-bit scalar. Resource handles and arrays need a separate ABI.
inline bool cpuScalar(int t) { return isScalar(t) || isWide(t) || t == BOOL; }
inline constexpr int MAX_CPU_LEAVES = 64;
template <class Leaf>
bool cpuLeaves(const Unit& u, int t, Leaf&& leaf) {
  if (cpuScalar(t)) return leaf(t);
  if (t == VOID) return true;
  if (isVec(t) || isMat(t)) {
    int count = size(t) * (isMat(t) ? size(t) : 1);
    for (int i = 0; i < count; ++i) if (!leaf(elemOf(t))) return false;
    return true;
  }
  if (!isStruct(t)) return false;
  for (const auto& f : u.structs[t - STRUCT].fields)
    if (!cpuLeaves(u, f.second, leaf)) return false;
  return true;
}
inline bool cpuUsesLargeTable(const Unit& u) {
  for (const Table& table : u.tables)
    if (table.vals.size() > CPU_INLINE_TABLE_SIZE) return true;
  return false;
}
inline bool cpuExpanded(const Unit& u, const Fn& f) {
  if (f.stage) return true;
  if (f.result != VOID && !cpuScalar(f.result)) return true;
  if (f.types.size() > 8) return true;
  if (cpuUsesLargeTable(u)) return true;
  for (int t : f.types) if (!cpuScalar(t)) return true;
  return false;
}
struct CpuPackedLeaf { int type, offset; };  // byte offset within a packed element
struct CpuPackedLayout {
  int stride = 0;  // in bytes
  bool hasHalf = false, hasAtomic = false;
  std::vector<CpuPackedLeaf> leaves;
  int addressUnit() const { return hasHalf ? 1 : 4; }
};
bool cpuPackedLayout(const Unit& u, int type, CpuPackedLayout& out);
int cpuPackedFieldOffset(const Unit& u, int type, int field);
inline bool cpuImageBinding(const Binding& b) { return b.space == TEX_FLOAT || b.space == TEX_UNFILTERABLE || b.space == TEX_UINT; }
inline bool cpuSamplerBinding(const Binding& b) { return b.space == SAMPLER_FILTERING || b.space == SAMPLER_NONFILTERING; }
inline bool cpuTableBinding(const Binding& b) { return b.space == TABLE_FLOAT || b.space == TABLE_UNFILTERABLE; }
inline bool cpuTextureBinding(const Binding& b) { return cpuImageBinding(b) || cpuSamplerBinding(b) || cpuTableBinding(b); }
inline bool cpuStorageBinding(const Binding& b) { return b.space == STORAGE || b.space == WORKGROUP; }
template <class Bind>
bool cpuReadBindings(const Unit& u, int groupType, Bind&& bind, bool effects = false) {
  const Group& group = u.groups[groupType - GROUP];
  for (int i = 0; i < (int)group.bindings.size(); ++i) {
    const Binding& b = group.bindings[i];
    if (!b.used) continue;
    CpuPackedLayout layout;
    if (b.space != UNIFORM || effects) {
      if (cpuStorageBinding(b) || b.space == UNIFORM) {
        int element = isArray(b.ty) ? u.arrays[b.ty - ARRAY].elem : b.ty;
        if ((!effects && b.written) || !cpuPackedLayout(u, element, layout)) return false;
      } else if (!cpuTextureBinding(b)) return false;
    }
    if (!bind(i, b, std::move(layout))) return false;
  }
  return true;
}

struct CpuDispatchBinding {
  int group, field, element;
  bool uniform;
  CpuPackedLayout layout;
  uint32_t workgroupElements = 0;
};
inline bool cpuDispatchBindings(const Unit& u, std::vector<CpuDispatchBinding>& out, bool allowTextures) {
  const Fn& fn = u.fns.back();
  if (fn.result != VOID) return false;
  int uniformLeaves = 0, parameterLeaves = 0;
  for (int i = 0; i < (int)fn.types.size(); ++i) {
    int t = fn.types[i];
    if (i == fn.immediate || fn.consts[i]) {
      if (!cpuLeaves(u, t, [&](int) { return ++parameterLeaves <= MAX_CPU_LEAVES; })) return false;
      continue;
    }
    if (isStruct(t) && (u.structs[t - STRUCT].name == "ComputeIn" || u.structs[t - STRUCT].name == "SubgroupIn")) continue;
    if (!isGroup(t)) return false;
    const auto& bindings = u.groups[t - GROUP].bindings;
    for (int i = 0; i < (int)bindings.size(); ++i) {
      const Binding& b = bindings[i];
      if (!b.used) continue;
      bool uniform = b.space == UNIFORM;
      bool array = isArray(b.ty), shared = b.space == WORKGROUP;
      bool texture = allowTextures && cpuTextureBinding(b);
      if ((!uniform && !shared && !texture && b.space != STORAGE) || out.size() == MAX_CPU_LEAVES) return false;
      int elem = array && !uniform ? u.arrays[b.ty - ARRAY].elem : b.ty;
      CpuPackedLayout layout;
      if (uniform) {
        if (!cpuLeaves(u, elem, [&](int) { return ++uniformLeaves <= MAX_CPU_LEAVES; })) return false;
        if (!cpuPackedLayout(u, elem, layout)) layout = {};
      } else if (!texture && !cpuPackedLayout(u, elem, layout)) return false;
      uint32_t sharedElements = shared ? array ? u.arrays[b.ty - ARRAY].n : 1 : 0;
      out.push_back({t - GROUP, i, elem, uniform, std::move(layout), sharedElements});
    }
  }
  return true;
}

// where invocations meet: a barrier, or a subgroup's operation (the CPU runs a workgroup's invocations together there)
inline bool isSync(const Node& n) { return n.op == BUILTIN && (n.a == B_BARRIER || n.a == B_SUBGROUP); }
inline bool cpuIndependentSubgroup(const Unit& u, const Node& n) {
  if (n.b == S_ELECT) return true;
  if (n.b != S_BROADCAST_FIRST) return false;
  int arg = u.kid(n, 0);
  return arg < (int)u.uniform.size() && u.uniform[arg];
}
inline bool cpuCoordinated(const Unit& u, bool serial = false) {
  for (int t : u.fns.back().types)
    if (isGroup(t) && u.groups[t - GROUP].workgroup()) return true;
  for (const Node& n : u.nodes) {
    if (n.op != BUILTIN) continue;
    if (n.a == B_BARRIER && serial) return true;
    if (n.a == B_SUBGROUP && !cpuIndependentSubgroup(u, n)) return true;
  }
  return false;
}
inline constexpr uint64_t CPU_SYNC_READ = UINT64_MAX, CPU_SYNC_WRITE = UINT64_MAX - 1, CPU_SYNC_BOUNDS = 1ull << 63;
inline constexpr uint64_t CPU_SYNC_SOLO = 1ull << 62;
inline constexpr uint64_t CPU_SYNC_ORDERED_BOUNDS = 3ull << 62;
inline constexpr uint64_t CPU_SYNC_ORDERED_TYPE = 1ull << 61;
inline constexpr uint64_t CPU_PROFILE_NODE = 1ull << 61, CPU_PROFILE_FLUSH = 3ull << 60;
inline constexpr uint64_t CPU_PROFILE_LOOP = CPU_PROFILE_NODE | (1ull << 59);
enum class CpuProfileLoop { Enter, Iterate, Leave };
inline constexpr uint64_t CPU_STORAGE_BOXED = 1ull << 32;
inline constexpr uint64_t CPU_VALUE_INDEXED = 1ull << 32, CPU_VALUE_WRITE = 1ull << 33;
inline constexpr uint64_t CPU_VALUE_F32_BITS = 1ull << 34;
inline constexpr uint64_t CPU_VALUE_FIELD = 1ull << 35;
inline constexpr int CPU_VALUE_SITE_SHIFT = 36;
inline constexpr int CPU_CONFIG_LEAVES = 4;
inline bool cpuOrderedBoxedLists(const Unit& u) {
  return u.fns.size() == 1 && std::none_of(u.nodes.begin(), u.nodes.end(), [](const Node& n) {
    return n.op == BUILTIN && isTextureOp(n.a);
  });
}
inline constexpr int CPU_DISPATCH_LANES = 64;
inline int cpuDispatchLocalWords(const Fn& fn) { return fn.frame.back() - fn.argWords; }
inline int cpuOrderedStoreLeaves(const Unit& u) {
  int most = 1;
  for (const Node& n : u.nodes) {
    if (n.op != ASSIGN) continue;
    int count = 0;
    if (cpuLeaves(u, u.nodes[u.kid(n, 0)].ty, [&](int) { return ++count <= MAX_CPU_LEAVES; }))
      most = std::max(most, count);
  }
  return most;
}
inline size_t cpuOrderedScratchColumns(const Unit& u, int stores) {
  return stores + cpuDispatchLocalWords(u.fns.back()) +
      std::count_if(u.nodes.begin(), u.nodes.end(), [](const Node& n) { return n.op == FOR || n.op == SWITCH; });
}
const char* tyName(const Unit& u, int t);
int byteSize(const Unit& u, int t);  // its size in a buffer, as WGSL lays it out (gpu_eval.cpp)
uint64_t cpuScalarConstant(const Unit& u, int node);  // the evaluator's literal and abstract-float rules
uint64_t cpuTableConstant(const Table& table, size_t index);
struct CpuEntries {
  void* call = nullptr;
  void* map = nullptr;  // loop body without safepoint polls, for gpuMap workers
  void* rawCall = nullptr;  // optional fragment or map entry with raw f32 arguments and results
  void* range = nullptr;
  void* serial = nullptr;
  void* ordered = nullptr;
  void* profiled = nullptr;
  bool effects = false;
  bool rawResult = false;  // f32 result leaves are their original 32-bit words
  bool rawArguments = false;  // non-resource f32 argument leaves use the same representation
};
inline bool cpuMapSignature(const Fn& fn) {
  if (fn.types.empty() || fn.result != fn.types[0]) return false;
  return fn.result == F32 || fn.result == V2 || fn.result == V4;
}
inline bool cpuHasLoops(const Unit& u) {
  return std::any_of(u.nodes.begin(), u.nodes.end(), [](const Node& n) { return n.op == FOR || n.op == WHILE; });
}
}  // namespace gpu

// The unit of a gpu fn (by its qualified symbol) the program has, or null (wgsl.cpp).
std::shared_ptr<const gpu::Unit> gpuUnitOf(int sym, gpu::CpuEntries* cpu = nullptr);
