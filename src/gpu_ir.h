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
// TEXTURE, SAMPLER: a group's texture or sampler, read with its methods (never a value). TEXTURES: a group's table of
// textures, indexed (t[i], a TEXTURE). ATOMIC_U32, ATOMIC_I32: a storage buffer's atomic<u32> and atomic<i32>, read and
// set only by their methods (a B_ATOMIC). F16, V2H V3H V4H: a half (WGSL's f16, enable f16) and vectors of them (vec2h ...),
// on the CPU an f32 word holding the half's value. SCENE: a group's rayScene, traced by its methods (a B_SCENE).
enum Ty : int { F32, U32, BOOL, V2, V3, V4, M2, M3, M4, WHOLE, TABLE, VOID, I32, TEXTURE, SAMPLER, TEXTURES, ATOMIC_U32, ATOMIC_I32,
                F16, V2H, V3H, V4H, SCENE, STRUCT = 32, GROUP = 1 << 14, ARRAY = 1 << 16 };
inline bool isStruct(int t) { return t >= STRUCT && t < GROUP; }
inline bool isGroup(int t) { return t >= GROUP && t < ARRAY; }
inline bool isArray(int t) { return t >= ARRAY; }
inline bool isHalfVec(int t) { return t >= V2H && t <= V4H; }
inline bool isVec(int t) { return (t >= V2 && t <= V4) || isHalfVec(t); }  // of f32s or f16s
inline bool isHalf(int t) { return t == F16 || isHalfVec(t); }
inline bool isMat(int t) { return t >= M2 && t <= M4; }
inline bool isScalar(int t) { return t == F32 || t == U32 || t == I32 || t == WHOLE || t == F16; }
inline bool isInt(int t) { return t == U32 || t == I32; }
inline bool isResource(int t) { return t == TEXTURE || t == SAMPLER || t == TEXTURES || t == SCENE; }
inline bool isAtomic(int t) { return t == ATOMIC_U32 || t == ATOMIC_I32; }
inline int atomicOf(int t) { return t == ATOMIC_I32 ? I32 : U32; }  // what an atomic holds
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
  FOR,       // a: the slot of i; b: its end's temporary (t_b); kids: from, to, block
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
  // a rayScene's method, kids: the scene (a group's FIELD), the ray (a Ray), the mask (a u32: the instances it sees); b: 0
  // trace (a RayHit), 1 occluded (a bool). In WGSL a helper std/gpu writes for the device: fut_scene_trace__<its id>(ray, mask)
  B_SCENE,
};
enum SubgroupOp { S_ADD, S_MUL, S_MIN, S_MAX, S_AND, S_OR, S_XOR, S_EXCLUSIVE_ADD, S_INCLUSIVE_ADD, S_EXCLUSIVE_MUL,
                  S_INCLUSIVE_MUL, S_ALL, S_ANY, S_ELECT, S_BROADCAST, S_BROADCAST_FIRST, S_SHUFFLE, S_SHUFFLE_XOR,
                  S_SHUFFLE_UP, S_SHUFFLE_DOWN };
enum AtomicOp { A_LOAD, A_STORE, A_ADD, A_SUB, A_MAX, A_MIN, A_AND, A_OR, A_XOR, A_EXCHANGE, A_COMPARE_EXCHANGE };
inline bool isDerivative(int b) { return b >= B_DPDX && b <= B_FWIDTH; }
inline bool isTextureOp(int b) { return b >= B_TSAMPLE && b <= B_TLEVELS; }
inline bool implicitLod(int b) { return b == B_TSAMPLE || b == B_TSAMPLE_BIAS; }  // a level from the quad's derivatives

struct Node {
  uint8_t op = 0;
  int ty = VOID;
  int a = 0, b = 0;
  int k = 0, nk = 0;  // kids[k .. k + nk)
  int line = 0;       // in its fn's file
  double n = 0;
  std::string s;
};
// attrs: each field's WGSL attributes where it passes between stages (@interpolate(linear), @invariant), or ""
struct Struct { std::string name; std::vector<std::pair<std::string, int>> fields; std::vector<std::string> attrs; };
struct Array { int elem; uint32_t n; std::string name; };  // name: its WGSL type, array<elem, n> (n 0: array<elem>)
// A group's resource: a uniform (one value) or storage (a value, or a list of no fixed size), named id in WGSL; or
// workgroup memory (WORKGROUP: a value, or a list of n, ty its array; a group of these is a compute fn's, never bound); or a
// texture (ty TEXTURE: a filterable one, or unfilterable) or a sampler (ty SAMPLER: filtering, or not); or a table of n
// textures (ty TEXTURES), which takes no binding of its group: a pipeline's one table is the device's resource table, or
// a group of its own after its groups (std/gpu); or a scene of triangles rays are traced through (ty SCENE), whose
// binding std/gpu declares as the device has it (an acceleration structure, or a storage buffer its helpers walk).
// written: a fn of the unit sets it (then it is read_write); used: one reads or sets it.
enum Space { UNIFORM, STORAGE, TEX_FLOAT, TEX_UNFILTERABLE, SAMPLER_FILTERING, SAMPLER_NONFILTERING, TABLE_FLOAT, TABLE_UNFILTERABLE, WORKGROUP, RAY_SCENE };
struct Binding { std::string name, id; int space = UNIFORM, ty = F32; bool written = false, used = false; uint32_t n = 0; };
struct Group {
  std::string name;
  std::vector<Binding> bindings;
  bool workgroup() const { return !bindings.empty() && bindings[0].space == WORKGROUP; }  // workgroup memory, not resources
};
struct Table { std::string name, id; int elem = F32; std::vector<uint32_t> dims; std::vector<double> vals; };  // id: its WGSL name
struct Slot { std::string name; int ty; };  // a parameter or local: name is its WGSL name (l_x)
struct Fn {
  std::string name, entry, file;  // name: as fut calls it; entry: its WGSL name; file: its source's path
  int stage = 0;                  // a GpuStage (compile.h): 0 a plain gpu fn, else an entry point's
  int line = 0;                   // where it is declared, in file
  int size[3] = {1, 1, 1};        // a compute entry's workgroup
  std::vector<std::string> params;  // the parameters' names, as written
  std::vector<int> types;           // and their types (also its first slots)
  std::vector<uint8_t> consts;      // each parameter: 1 if const<T>, its value fixed when the shader is made
  std::vector<double> bound;        // a specialization's (wgsl.cpp): each const parameter's value; empty: none bound
  int immediate = -1;               // an entry point's immediate<T> parameter (on the CPU a T), or -1
  int result = VOID;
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
  int kid(const Node& n, int i) const { return kids[n.k + i]; }
};

// where invocations meet: a barrier, or a subgroup's operation (the CPU runs a workgroup's invocations together there)
inline bool isSync(const Node& n) { return n.op == BUILTIN && (n.a == B_BARRIER || n.a == B_SUBGROUP); }
const char* tyName(const Unit& u, int t);
// A ray traced through a scene (gpuScene's words, gpu_scene.cpp): ray its Ray's 8 words (origin, dir, tmin, tmax), mask
// the instances it sees; out a RayHit's 11 words (hit, t, u, v, front, instance, id, tri, normal), or (any) 1, whether it hits
// any. Returns "" or what is wrong with the words.
std::string sceneTrace(const uint32_t* words, size_t n, const uint32_t* ray, uint32_t mask, bool any, uint32_t* out);
int byteSize(const Unit& u, int t);  // its size in a buffer, as WGSL lays it out (gpu_eval.cpp)
}  // namespace gpu

// The unit of a gpu fn (by its qualified symbol) the program has, or null (wgsl.cpp).
std::shared_ptr<const gpu::Unit> gpuUnitOf(int sym);
