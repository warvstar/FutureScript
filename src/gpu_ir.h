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
// STRUCT + i: the unit's i-th struct.
enum Ty : int { F32, U32, BOOL, V2, V3, V4, M2, M3, M4, WHOLE, TABLE, VOID, STRUCT = 32 };
inline bool isVec(int t) { return t >= V2 && t <= V4; }
inline bool isMat(int t) { return t >= M2 && t <= M4; }
inline bool isScalar(int t) { return t == F32 || t == U32 || t == WHOLE; }
inline int size(int t) { return isVec(t) ? t - V2 + 2 : t - M2 + 2; }  // a vector's components, a matrix's columns

enum Op : uint8_t {
  // expressions
  LIT,      // n, of type ty (F32 U32 BOOL WHOLE); a: 1 if written in parentheses (a negated literal)
  LOCAL,    // a: its slot
  GVAR,     // a: the unit's table; ty TABLE until indexed, or its number's type
  INDEX,    // kids: base, index (a table's, a vector's component, a matrix's column)
  FIELD,    // kids: a struct; a: the field; s: its name
  SWIZZLE,  // kids: a vector; s: the components as written (x y z w or r g b a)
  METHOD,   // s: length normalize dot cross distance; kids: the vector, then its argument if any
  NEG,      // kids: a number or a vector
  NOT,      // kids: a bool
  BIN,      // a: the operator's token; s: its text; kids: l, r (converted already); b: 1 for f32 % (floored)
  SELECT,   // kids: the condition, the value if true, the value if false
  CONV,     // to ty (F32 or U32); kids: the value
  CALL,     // s: the callee's WGSL name; a: its fn in the unit; kids: the arguments
  BUILTIN,  // s: the WGSL function; a: a Builtin; kids: the arguments
  STRUCT_,  // a: the struct; kids: its fields, in order
  // statements
  BLOCK,     // kids: its statements
  VAR,       // a: the slot; ty its type; kids: its value
  ASSIGN,    // kids: the target (LOCAL, SWIZZLE of one component of a LOCAL, INDEX of a LOCAL), the value
  IF,        // kids: cond, block, (cond, block)..., then the else block if b
  WHILE,     // kids: cond, block
  FOR,       // a: the slot of i; b: its end's temporary (t_b); kids: from, to, block
  RETURN,    // kids: the value, if any
  BREAK,
  CONTINUE,
  SWITCH,    // kids: the value, then its arms; b: 1 if one is the else arm
  ARM,       // kids: its block; a, b: its cases, vals[a .. a + b) (b < 0: the else arm)
};

enum Builtin : int {
  B_VEC, B_MAT, B_UNPACK, B_SQRT, B_FLOOR, B_TRUNC, B_POW, B_MIX, B_SMOOTHSTEP,
  B_ACOS, B_ASIN, B_ATAN, B_ATAN2, B_CEIL, B_COS, B_EXP, B_LOG, B_LOG2, B_SIN, B_TAN, B_ABS, B_MIN, B_MAX, B_CLAMP,
  B_SIGN, B_FRACT,
};

struct Node {
  uint8_t op = 0;
  int ty = VOID;
  int a = 0, b = 0;
  int k = 0, nk = 0;  // kids[k .. k + nk)
  int line = 0;       // in its fn's file
  double n = 0;
  std::string s;
};
struct Struct { std::string name; std::vector<std::pair<std::string, int>> fields; };
struct Table { std::string name, id; int elem = F32; std::vector<uint32_t> dims; std::vector<double> vals; };  // id: its WGSL name
struct Slot { std::string name; int ty; };  // a parameter or local: name is its WGSL name (l_x)
struct Fn {
  std::string name, entry, file;  // name: as fut calls it; entry: its WGSL name; file: its source's path
  std::vector<std::string> params;  // the parameters' names, as written
  std::vector<int> types;           // and their types (also its first slots)
  int result = VOID;
  int body = -1;  // a BLOCK
  std::vector<Slot> slots;
};
struct Unit {
  std::vector<Node> nodes;
  std::vector<int> kids;
  std::vector<double> vals;
  std::vector<Struct> structs;  // in the order WGSL declares them (one after those it holds)
  std::vector<Table> tables;    // as first used
  std::vector<Fn> fns;          // a callee before its callers; the last is the gpu fn itself
  std::vector<uint8_t> folds;   // each node: 1 if it is f32 literals alone, which WGSL computes as abstract floats
  int kid(const Node& n, int i) const { return kids[n.k + i]; }
};

const char* tyName(const Unit& u, int t);
}  // namespace gpu

// The unit of a gpu fn (by its qualified symbol) the program has, or null (wgsl.cpp).
std::shared_ptr<const gpu::Unit> gpuUnitOf(int sym);
