// An interpreter for the WebAssembly wika emits (wasm build, wika_init flag 4). A host that can't compile code (a
// Cloudflare Worker) runs wika.wasm, which it can, and this runs each compiled function's body instead of installing
// it as a module: one static Worker compiles and runs any wika source, with no deployment per program.
//  - Table entries: C++ calls a wika function through its table slot, so each interpreted body gets one of NTRAMP
//    static trampolines (wasm functions with the wika signature); jitCollect copies the trampoline into the body's
//    slot, and the trampoline runs body k. The interpreter calls everything (helpers, natives, other bodies) through
//    the table, as the compiled code does.
//  - Frames: the interpreter's C++ frames are on the shadow stack too, so the interpreted body's frame (SP - size, as
//    its prologue computes it) gets a region of its own in the interpreter's frame, and the body's global.set of the
//    stack pointer (before it calls C++) is ignored: the C++ it calls goes below the interpreter's frames anyway.
//    Nothing here raises the stack pointer, which could put a callee's frame over a live one.
//  - try_table: C++ here can't catch a wasm exception, so the body of a try_table runs inside try_call, a tiny static
//    module the host instantiates (wika.js tryCallModule) that catches the wika tag and hands back its payload.
//  - Suspension (JSPI): the interpreter is wasm, so fibers, sleep() and fetch() suspend through it as through
//    compiled code.
// Only the scalar instructions the compiler emits are handled (plus the rest of the integer and f64 arithmetic);
// anything else stops with a message.
#include "wasm.h"
#include "numeric.h"
#include <alloca.h>
#include <cmath>
#include <map>
#include <memory>
#include <utility>

using namespace wa;
enum : uint8_t { THROW = 0x08, BR_TABLE = 0x0e, RETURN = 0x0f, TRUNC_SAT = 0xfc };
bool interpMode;
void* interpTop;  // the innermost interpreted frame (a Frame), for stack traces; each fiber keeps its own (wasm.cpp)
u32 tryCallSlot;  // the host's try_call (also wasm.cpp's catchWika)

bool interpSupportsOpcode(uint8_t op) {
  if ((op >= 0x28 && op <= 0x3e) || (op >= I32_EQZ && op <= 0x8a) ||
      (op >= F32_SQRT && op <= 0x95) || (op >= F64_ABS && op <= I32_WRAP && op != 0xa4 && op != 0xa5) ||
      (op >= I32_TRUNC_F64_S && op <= 0xad) || (op >= I64_TRUNC_F64_S && op <= 0xb1) ||
      (op >= F32_DEMOTE_F64 && op <= F64_PROMOTE_F32)) return true;
  switch (op) {
    case UNREACHABLE: case NOP: case BLOCK: case LOOP: case IF: case ELSE: case TRY_TABLE:
    case ENDOP: case BR: case BR_IF: case BR_TABLE: case RETURN: case THROW:
    case CALL: case CALL_INDIRECT: case RETURN_CALL_INDIRECT: case DROP: case SELECT:
    case LOCAL_GET: case LOCAL_SET: case LOCAL_TEE: case GLOBAL_GET: case GLOBAL_SET:
    case I32_CONST: case I64_CONST: case F32_CONST: case F64_CONST:
    case F32_NEG: case F32_FLOOR: case I64_EXTEND32_S:
    case I32_REINTERPRET_F32: case F32_REINTERPRET_I32: case I64_REINTERPRET: case F64_REINTERPRET: case TRUNC_SAT: return true;
    default: return false;
  }
}

namespace {
using L = uint64_t;
using I = uint32_t;
bool memoryOp(uint8_t op) { return op >= 0x28 && op <= 0x3e; }
constexpr uint8_t WORD_BINOP = 0x1d;  // internal opcode, installed during preparation
constexpr uint8_t WORD_TRUNC_SAT = 0x1c;
// Internal opcodes. These bytes do not occur as instructions in emitted Wasm.
enum : uint8_t {
  NUMBER_ADD = 0xc5, NUMBER_SUB, NUMBER_MUL, NUMBER_DIV,
  NUMBER_EQ, NUMBER_NE, NUMBER_LT, NUMBER_GT, NUMBER_LE, NUMBER_GE,
  NUMBER_FLOOR, NUMBER_NEG, NUMBER_DIV_FLOOR, NUMBER_NEG_DIV_FLOOR, NUMBER_ADD_FLOOR, NUMBER_NEG_ADD_FLOOR, WORD_LOAD,
  CANONICAL_F32, CANONICAL_F64, CANONICAL_PROMOTE_F32,
  DIRECT_IF, GOTO, GOTO_IF, GOTO_TABLE, DIRECT_BR, DIRECT_BR_IF, DIRECT_BR_TABLE
};
enum WordOperand : uint8_t {
  WordLiteral, WordUnsignedLocal, WordSignedLocal, WordShiftLocal,
  WordOperandMask = 3, WordSignedLeft = 4, WordSignedResult = 8
};
void setsp(void* p) { asm volatile("local.get %0\n\tglobal.set __stack_pointer" : : "r"(p)); }
void* getsp() { void* p; asm volatile("global.get __stack_pointer\n\tlocal.set %0" : "=r"(p)); return p; }

constexpr u32 operandStack = UINT32_MAX;
constexpr u32 noPc = UINT32_MAX;
struct Jump {
  u32 pc;
  int height;
  uint8_t arity;
};
struct NumberOp {
  L right;
  u32 left, destination;
  bool literal;
  u32 unrounded = operandStack;
};
enum class IndexKind : uint8_t { None, Word, Number };
enum class LoadResult : uint8_t { Word, SignedWord, SignedNumber, UnsignedNumber, Double, CanonicalDouble };
struct WordLoad {
  u32 base, index, offset, destination;
  uint8_t shift;
  IndexKind indexKind;
  LoadResult result;
  bool byte;
  u32 temporary = operandStack;
};
struct IFn {
  std::vector<uint8_t> code;            // locals declaration, then the instructions
  std::shared_ptr<std::vector<IFn*>> mod;  // the batch's bodies, by function index (`call` runs the body itself)
  u32 start = 0, nlocals = 0, frame = 0;  // where the instructions start; parameters + locals; its frame's size
  size_t ncontrols = 0, noperands = 0;
  std::vector<u32> side;                // by pc: block exit, original call offset, or compact word's right operand
  std::vector<u32> elseAt;              // by pc of if: the pc after its else (0: none)
  std::vector<NumberOp> numberOps;      // predecoded operands of the compact numeric instructions
  std::vector<WordLoad> wordLoads;      // predecoded addresses and conversions of WORD_LOAD
  std::vector<u32> branchTables;       // count, entries (label depths, jump indices, or PCs), then default
  std::vector<Jump> jumps;             // destinations for functions with no local catch
  u32 slot = 0;                         // its table slot (line tables, wika_where)
  bool ready = false;
};
constexpr int NTRAMP = 4096;  // the whole test suite needs under 1024 at once (retired bodies give theirs back)
std::vector<IFn*> fns(NTRAMP);  // by trampoline. A retired body is kept: it may be running, or called directly by a
                                // body of its batch (which then goes on through the stub, as compiled code does)
std::vector<int> freeK;
std::map<u32, int> kOfSlot;  // body slot -> trampoline

[[noreturn]] void bad(const char* what, unsigned x) { fprintf(stderr, "wika interpreter: %s 0x%x\n", what, x), fflush(stderr), __builtin_trap(); }
inline u32 uleb(const uint8_t* c, u32& pc) {
  u32 v = 0;
  for (int s = 0;; s += 7) { uint8_t b = c[pc++]; v |= u32(b & 0x7f) << s; if (!(b & 0x80)) return v; }
}
inline int64_t sleb(const uint8_t* c, u32& pc) {
  int64_t v = 0;
  int s = 0;
  uint8_t b;
  do b = c[pc++], v |= int64_t(b & 0x7f) << s, s += 7; while (b & 0x80);
  if (s < 64 && (b & 0x40)) v |= -(int64_t(1) << s);
  return v;
}
void skipImm(const uint8_t* c, u32& pc, uint8_t op) {  // past op's immediates
  switch (op) {
    case BLOCK: case LOOP: case IF: pc++; break;
    case BR_TABLE: {
      u32 count = uleb(c, pc);
      for (u32 i = 0; i < count; ++i) uleb(c, pc);
      uleb(c, pc);  // default
      break;
    }
    case TRY_TABLE: {
      pc++;
      for (u32 n = uleb(c, pc); n--;) { uint8_t k = c[pc++]; if (k < 2) uleb(c, pc); uleb(c, pc); }
      break;
    }
    case BR: case BR_IF: case CALL: case LOCAL_GET: case LOCAL_SET: case LOCAL_TEE: case GLOBAL_GET: case GLOBAL_SET:
    case THROW: case TRUNC_SAT: uleb(c, pc); break;
    case CALL_INDIRECT: case RETURN_CALL_INDIRECT: uleb(c, pc), uleb(c, pc); break;
    case I32_CONST: case I64_CONST: sleb(c, pc); break;
    case F32_CONST: pc += 4; break;
    case F64_CONST: pc += 8; break;
    default:
      if (memoryOp(op)) uleb(c, pc), uleb(c, pc);  // loads and stores: align, offset
  }
}

struct TypeCall { L (*f)(u32, const L*); int n; bool ret; };
TypeCall types[2 + NH];

int stackDelta(const uint8_t* c, u32 pc, uint8_t op) {
  if ((op >= I32_EQ && op <= I32_GE_U) || (op >= I64_EQ && op <= F64_GE) ||
      (op >= I32_ADD && op <= 0x78) ||
      (op >= I64_ADD && op <= 0x8a) || (op >= F32_ADD && op <= 0x95) ||
      (op >= F64_ADD && op <= F64_COPYSIGN)) return -1;
  if (op >= I32_STORE && op <= 0x3e) return -2;
  switch (op) {
    case LOCAL_GET: case GLOBAL_GET: case I32_CONST: case I64_CONST: case F32_CONST: case F64_CONST: return 1;
    case IF: case BR_IF: case DROP: case LOCAL_SET: case GLOBAL_SET: return -1;
    case SELECT: return -2;
    case CALL: return 1 - int(A0 + NA);
    case CALL_INDIRECT: {
      u32 type = uleb(c, pc);
      if (type >= 2 + NH) bad("call of type", type);
      return int(types[type].ret) - types[type].n - 1;
    }
    default: return 0;
  }
}

inline uint8_t arityOf(uint8_t bt) { return bt == VOID ? 0 : 1; }

void skipReinterpret(const std::vector<uint8_t>& c, u32& p) {
  while (p < c.size() && (c[p] == I64_REINTERPRET || c[p] == F64_REINTERPRET)) ++p;
}

// Collapse a converted left operand, a literal or converted local, a
// wrapping word operation, and the conversion back to a boxed number.
bool compactWord(IFn& f, uint8_t left, u32& pc, u32& out) {
  uint8_t* c = f.code.data();
  u32 next = pc;
  if (next >= f.code.size()) return false;
  u32 right;
  uint8_t mode;
  uint8_t source = c[next++];
  if (source == I32_CONST) {
    right = (I)sleb(c, next);
    mode = WordLiteral;
  } else if (source == LOCAL_GET) {
    right = uleb(c, next);
    if (next + 2 > f.code.size() || c[next++] != F64_REINTERPRET) return false;
    uint8_t convert = c[next++];
    if (convert == I32_TRUNC_F64_U) mode = WordUnsignedLocal;
    else if (convert == I32_TRUNC_F64_S) mode = WordSignedLocal;
    else if (convert == I64_TRUNC_F64_S && next < f.code.size() && c[next] == I32_WRAP)
      next++, mode = WordShiftLocal;
    else return false;
  } else return false;
  if (next + 2 > f.code.size()) return false;
  uint8_t math = c[next++];
  if (!((math >= I32_ADD && math <= 0x6c) || (math >= I32_AND && math <= I32_SHR_U))) return false;
  uint8_t box = c[next++];
  if (box != F64_CONVERT_I32_U && box != F64_CONVERT_I32_S) return false;
  if (left == I32_TRUNC_F64_S) mode |= WordSignedLeft;
  if (box == F64_CONVERT_I32_S) mode |= WordSignedResult;
  f.side[out] = right;
  c[out++] = WORD_BINOP;
  c[out++] = mode;
  c[out++] = math;
  pc = next;
  return true;
}

uint8_t binaryNumber(uint8_t op) {
  if (op >= F64_ADD && op <= F64_ADD + 3) return NUMBER_ADD + (op - F64_ADD);
  if (op >= F64_EQ && op <= F64_GE) return NUMBER_EQ + (op - F64_EQ);
  return 0;
}

// Read operands directly from locals and write the result directly to its
// local when possible. The fused operation still rounds at the same point.
bool compactNumber(IFn& f, uint8_t op, u32 first, u32& pc, u32& out, int& delta) {
  uint8_t* c = f.code.data();
  u32 next = pc;
  skipReinterpret(f.code, next);
  if (next >= f.code.size()) return false;
  NumberOp ins{0, operandStack, operandStack, false};
  uint8_t math = c[next++];
  uint8_t compact = binaryNumber(math);
  if ((math == F64_FLOOR || math == F64_NEG) && op == LOCAL_GET) {
    ins.left = uleb(c, first);
    compact = math == F64_FLOOR ? NUMBER_FLOOR : NUMBER_NEG;
  } else if (compact) {
    if (op == LOCAL_GET) ins.right = uleb(c, first);
    else ins.literal = true, memcpy(&ins.right, c + first, sizeof(L));
  } else {
    if (op != LOCAL_GET || (math != LOCAL_GET && math != F64_CONST)) return false;
    ins.left = uleb(c, first);
    if (math == LOCAL_GET) ins.right = uleb(c, next);
    else ins.literal = true, memcpy(&ins.right, c + next, sizeof(L)), next += sizeof(L);
    skipReinterpret(f.code, next);
    if (next >= f.code.size() || !(compact = binaryNumber(c[next++]))) return false;
  }
  skipReinterpret(f.code, next);
  if ((compact == NUMBER_ADD || compact == NUMBER_DIV) && next < f.code.size()) {
    // Keep any local holding the unrounded result when folding its get.
    u32 after = next, unrounded = operandStack;
    if (c[after] == LOCAL_SET) {
      ++after;
      unrounded = uleb(c, after);
      if (after >= f.code.size() || c[after++] != LOCAL_GET || uleb(c, after) != unrounded) after = next;
      skipReinterpret(f.code, after);
    }
    if (after < f.code.size() && c[after] == F64_FLOOR) {
      compact = compact == NUMBER_ADD ? NUMBER_ADD_FLOOR : NUMBER_DIV_FLOOR;
      ins.unrounded = unrounded;
      next = after + 1;
      skipReinterpret(f.code, next);
      if (next < f.code.size() && c[next] == F64_NEG) {
        compact = compact == NUMBER_ADD_FLOOR ? NUMBER_NEG_ADD_FLOOR : NUMBER_NEG_DIV_FLOOR;
        ++next;
        skipReinterpret(f.code, next);
      }
    }
  }
  if (next < f.code.size() && c[next] == LOCAL_SET) {
    ++next;
    ins.destination = uleb(c, next);
  }
  delta = (ins.destination == operandStack) - (ins.left == operandStack);
  f.side[out] = (u32)f.numberOps.size();
  f.numberOps.push_back(ins);
  c[out++] = compact;
  pc = next;
  return true;
}

uint8_t canonicalNaN(const std::vector<uint8_t>& code, u32& next, u32& temporary);

// Fold a local address or a base plus a scaled local index into its load.
// Any buffer guards have already executed as separate instructions.
bool compactWordLoad(IFn& f, u32 first, u32& pc, u32& out, int& delta) {
  uint8_t* c = f.code.data();
  const u32 size = (u32)f.code.size();
  u32 next = pc;
  WordLoad load{uleb(c, first), 0, 0, operandStack, 0, IndexKind::None, LoadResult::Word, false};
  skipReinterpret(f.code, next);
  if (next < size && c[next] == I32_WRAP) ++next;
  if (next < size && c[next] == LOCAL_GET) {
    ++next;
    load.index = uleb(c, next);
    load.indexKind = IndexKind::Word;
    skipReinterpret(f.code, next);
    if (next < size && c[next] == I32_WRAP) ++next;
    else if (next < size && c[next] == I32_TRUNC_F64_U) load.indexKind = IndexKind::Number, ++next;
    if (next < size && c[next] == I32_CONST) {
      ++next;
      load.shift = (I)sleb(c, next) & 31;
      if (next >= size || c[next++] != I32_SHL) return false;
    }
    if (next >= size || c[next++] != I32_ADD) return false;
  }
  if (next >= size) return false;
  uint8_t op = c[next++];
  if (op != I32_LOAD && op != I32_LOAD8_U && op != F32_LOAD && op != F64_LOAD) return false;
  load.byte = op == I32_LOAD8_U;
  if (op == F64_LOAD) load.result = LoadResult::Double;
  uleb(c, next);  // alignment
  load.offset = uleb(c, next);
  if (op != F64_LOAD && next < size) {
    uint8_t conversion = c[next];
    if (conversion == I64_EXTEND_U) ++next;
    else if (conversion == I64_EXTEND_S) load.result = LoadResult::SignedWord, ++next;
    else if (conversion == F64_CONVERT_I32_S) load.result = LoadResult::SignedNumber, ++next;
    else if (conversion == F64_CONVERT_I32_U) load.result = LoadResult::UnsignedNumber, ++next;
  }
  if (op == F64_LOAD) {
    u32 after = next;
    if (canonicalNaN(f.code, after, load.temporary) == CANONICAL_F64)
      next = after, load.result = LoadResult::CanonicalDouble;
  }
  skipReinterpret(f.code, next);
  if (next < size && c[next] == LOCAL_SET) {
    ++next;
    load.destination = uleb(c, next);
  }
  delta = load.destination == operandStack;
  f.side[out] = (u32)f.wordLoads.size();
  f.wordLoads.push_back(load);
  c[out++] = WORD_LOAD;
  pc = next;
  return true;
}

// Canonical NaNs keep their numeric representation even when a byte view
// has written bits that overlap runtime tags. Preserve the tee's local.
uint8_t canonicalNaN(const std::vector<uint8_t>& code, u32& next, u32& temporary) {
  const uint8_t* c = code.data();
  u32 at = next;
  auto take = [&](uint8_t expected) { return at < code.size() && c[at++] == expected; };
  if (at >= code.size()) return 0;
  bool promote = c[at] == F64_PROMOTE_F32;
  if (promote) ++at;
  if (!take(LOCAL_TEE)) return 0;
  temporary = uleb(c, at);
  if (at >= code.size()) return 0;
  bool single = c[at] == F32_CONST;
  if (single) {
    if (promote || ++at + sizeof(I) > code.size()) return 0;
    I bits;
    memcpy(&bits, c + at, sizeof(bits)), at += sizeof(bits);
    if (bits != 0x7fc00000u) return 0;
  } else {
    if (!take(F64_CONST) || at + sizeof(L) > code.size()) return 0;
    L bits;
    memcpy(&bits, c + at, sizeof(bits)), at += sizeof(bits);
    if (bits != 0x7ff8000000000000ull) return 0;
  }
  if (!take(LOCAL_GET) || uleb(c, at) != temporary || !take(LOCAL_GET) || uleb(c, at) != temporary ||
      !take(single ? F32_EQ : F64_EQ) || !take(SELECT)) return 0;
  next = at;
  return single ? CANONICAL_F32 : promote ? CANONICAL_PROMOTE_F32 : CANONICAL_F64;
}

bool hasCatch(const std::vector<uint8_t>& code, u32 pc) {
  while (pc < code.size()) {
    uint8_t op = code[pc++];
    if (op == TRY_TABLE) return true;
    skipImm(code.data(), pc, op);
  }
  return false;
}

void prepare(IFn& f) {  // the locals' count and the compact instructions, with their control targets
  uint8_t* c = f.code.data();
  u32 pc = 0;
  f.nlocals = A0 + NA;
  for (u32 runs = uleb(c, pc); runs--;) f.nlocals += uleb(c, pc), pc++;
  f.start = pc;
  const bool direct = !hasCatch(f.code, pc);
  if (direct) f.jumps.push_back({noPc, 0, 1});  // the function's own label returns its result
  u32 out = pc;
  f.side.resize(f.code.size());
  if (!direct) f.elseAt.resize(f.code.size());
  struct Block {
    u32 at;
    int height;
    uint8_t arity;
    u32 jump = 0, ifAt = noPc;
    bool loop = false;
  };
  std::vector<Block> open;
  std::vector<u32> gotos, gotoTables;
  auto label = [&](u32 depth) -> u32 {
    if (!direct) return depth;
    if (depth > open.size()) bad("branch depth", depth);
    return depth == open.size() ? 0 : open[open.size() - 1 - depth].jump;
  };
  auto keepsStack = [&](u32 target, int height) {
    return target && f.jumps[target].height + f.jumps[target].arity == height;
  };
  int height = 0;
  int64_t lastConst = 0;
  uint8_t prev = 0;
  bool framed = false;
  while (pc < f.code.size()) {
    u32 at = pc;
    uint8_t op = c[pc++];
    if (op == I32_CONST) { u32 q = pc; lastConst = sleb(c, q); }
    if ((op == LOCAL_SET || op == LOCAL_TEE) && !framed && c[pc] == FP) framed = true, f.frame = prev == I32_SUB ? (u32)lastConst : 0;  // FP = SP - size
    if (op != I32_CONST) prev = op;
    if (op == BR_TABLE) {
      u32 table = (u32)f.branchTables.size();
      f.side[out] = table;
      u32 count = uleb(c, pc);
      f.branchTables.push_back(count);
      bool raw = direct;
      for (u32 i = 0; i <= count; ++i) {  // last entry is the default
        u32 target = label(uleb(c, pc));
        f.branchTables.push_back(target);
        raw = raw && keepsStack(target, height - 1);
      }
      if (raw) gotoTables.push_back(table);
      c[out++] = raw ? GOTO_TABLE : direct ? DIRECT_BR_TABLE : BR_TABLE;
      height = open.empty() ? 0 : open.back().height;
      continue;
    }
    skipImm(c, pc, op);
    // Values on the interpreter stack already carry their exact bits. A
    // compiled frame's SP synchronization is also redundant here.
    if (op == NOP || op == I32_REINTERPRET_F32 || op == F32_REINTERPRET_I32 || op == I64_REINTERPRET || op == F64_REINTERPRET) continue;
    if (op == LOCAL_TEE || op == F64_PROMOTE_F32) {
      u32 next = at, temporary;
      if (uint8_t compact = canonicalNaN(f.code, next, temporary)) {
        f.side[out] = temporary;
        c[out++] = compact;
        pc = next;
        continue;
      }
    }
    if (op == LOCAL_GET && c[at + 1] == FP && pc < f.code.size() && c[pc] == GLOBAL_SET) {
      u32 after = pc + 1;
      if (uleb(c, after) == 0) { pc = after; continue; }
    }
    if ((op == I32_TRUNC_F64_S || op == I32_TRUNC_F64_U) && compactWord(f, op, pc, out)) continue;
    int base = open.empty() ? 0 : open.back().height;
    int delta = 0;
    if ((op == LOCAL_GET && compactWordLoad(f, at + 1, pc, out, delta)) ||
        ((op == LOCAL_GET || op == F64_CONST) && compactNumber(f, op, at + 1, pc, out, delta))) {
      height = std::max(base, height + delta);
      f.noperands = std::max(f.noperands, size_t(height));
      continue;
    }
    if (direct) {
      // Outside try_table, the destination and the stack shape at each
      // label are fixed. Only the conditional transfers need bytecode.
      if (op == BLOCK || op == LOOP || op == IF) {
        if (op == IF) height = std::max(base, height - 1);
        uint8_t arity = arityOf(c[at + 1]);
        bool loop = op == LOOP;
        open.push_back({out, height, arity, (u32)f.jumps.size(), op == IF ? out : noPc, loop});
        f.jumps.push_back({loop ? out : noPc, height, loop ? (uint8_t)0 : arity});
        if (op == IF) c[out++] = DIRECT_IF;
        continue;
      }
      if (op == ELSE) {
        Block& b = open.back();
        f.side[out] = b.jump;
        gotos.push_back(out);
        c[out++] = GOTO;
        f.side[b.ifAt] = out;
        b.ifAt = noPc;
        height = b.height;
        continue;
      }
      if (op == ENDOP && !open.empty()) {
        Block b = open.back();
        open.pop_back();
        if (!b.loop) f.jumps[b.jump].pc = out;
        if (b.ifAt != noPc) f.side[b.ifAt] = out;
        height = b.height + b.arity;
        continue;
      }
      if (op == BR || op == BR_IF) {
        u32 next = at + 1;
        u32 target = label(uleb(c, next));
        f.side[out] = target;
        bool raw = keepsStack(target, height - (op == BR_IF));
        if (raw) gotos.push_back(out);
        c[out++] = op == BR ? (raw ? GOTO : DIRECT_BR) : (raw ? GOTO_IF : DIRECT_BR_IF);
        height = op == BR ? base : std::max(base, height - 1);
        continue;
      }
    }
    u32 offset = out;
    u32 first = at + 1, last = pc;
    // Memory operations need their offsets. The interpreter already
    // supports unaligned accesses and uses the one function table.
    if (memoryOp(op)) uleb(c, first);
    if (op == CALL_INDIRECT || op == RETURN_CALL_INDIRECT) {
      last = first;
      uleb(c, last);
    }
    // The compact stream only shortens, so writing cannot overwrite
    // an instruction whose operands have yet to be read.
    c[out++] = op == TRUNC_SAT ? WORD_TRUNC_SAT : op;
    memmove(c + out, c + first, last - first);
    out += last - first;
    if (op == CALL || op == CALL_INDIRECT || op == RETURN_CALL_INDIRECT || op == THROW) f.side[offset] = at;
    // After an unconditional transfer the remaining instructions in the
    // block are unreachable and may have a polymorphic operand stack.
    height = std::max(base, height + stackDelta(c, offset + 1, op));
    if (op == BLOCK || op == LOOP || op == IF || op == TRY_TABLE) {
      open.push_back({offset, height, arityOf(c[offset + 1])});
      f.ncontrols = std::max(f.ncontrols, open.size());
      // The caught value goes through the operand stack on its way out.
      if (op == TRY_TABLE) f.noperands = std::max(f.noperands, size_t(height) + 1);
    } else if (op == ELSE) {
      f.elseAt[open.back().at] = out;
      height = base;
    } else if (op == ENDOP) {
      if (open.empty()) break;  // the function's end
      Block b = open.back();
      open.pop_back();
      f.side[b.at] = out;
      height = b.height + b.arity;
    } else if (op == BR || op == RETURN || op == THROW ||
               op == RETURN_CALL_INDIRECT || op == UNREACHABLE) {
      height = base;
    }
    f.noperands = std::max(f.noperands, size_t(height));
  }
  for (u32 at : gotos) f.side[at] = f.jumps[f.side[at]].pc;
  for (u32 at : gotoTables) {
    u32* table = f.branchTables.data() + at;
    for (u32 i = 0; i <= table[0]; ++i) table[1 + i] = f.jumps[table[1 + i]].pc;
  }
  f.code.resize(out);
  f.ready = true;
}

// ---- calls through the table, by the callee's type ----
using WikaFn = L (*)(V*, void*, L, L, L, L);
template <class R, class... P, size_t... N> L invoke(u32 slot, const L* a, std::index_sequence<N...>) {
  auto f = (R(*)(P...))(uintptr_t)slot;
  if constexpr (std::is_void_v<R>) return f((P)a[N]...), 0;
  else return (L)f((P)a[N]...);
}
template <class R, class... P> L call(u32 slot, const L* a) { return invoke<R, P...>(slot, a, std::index_sequence_for<P...>{}); }
struct Sig { const char* s; L (*f)(u32, const L*); };
const Sig sigs[] = {
    {":", call<void>}, {"i:", call<void, I>}, {"l:", call<void, L>}, {"li:", call<void, L, I>}, {"il:", call<void, I, L>}, {"iii:", call<void, I, I, I>}, {"illl:", call<void, I, L, L, L>},
    {"i:l", call<L, I>}, {":l", call<L>}, {"l:l", call<L, L>}, {"ll:l", call<L, L, L>}, {"il:l", call<L, I, L>}, {"li:l", call<L, L, I>},
    {"ii:l", call<L, I, I>}, {"lll:l", call<L, L, L, L>}, {"llll:l", call<L, L, L, L, L>}, {"lli:l", call<L, L, L, I>}, {"lil:l", call<L, L, I, L>},
    {"llli:l", call<L, L, L, L, I>}, {"illli:i", call<I, I, L, L, L, I>}, {"ii:i", call<I, I, I>}, {"iillll:l", call<L, I, I, L, L, L, L>},
};
void callTypesInit() {
  auto find = [](const char* s) {
    for (auto& g : sigs) if (!strcmp(g.s, s)) return TypeCall{g.f, int(strchr(s, ':') - s), strchr(s, ':')[1] != 0};
    bad("no call for the signature of type", (unsigned)s[0]);
  };
  types[0] = find(WIKA_SIG);
  for (int h = 0; h < NH; h++) types[1 + h] = find(HSIG[h]);
  types[1 + NH] = find("i:l");
}

// ---- running a body ----
struct Ctl { u32 cont; int height; uint8_t arity; bool loop; };
struct Frame { IFn* f; L* loc; L* stk; int s; Ctl* ctl; int nctl; L ret; Frame* prev; u32 pc; };
struct TryCtx { L payload; Frame* fr; u32 pc; int base; };  // payload first: try_call stores it at the context
int run(Frame& fr, u32 pc, int base);
L enter(IFn& f, V* w, L a0, L a1, L a2, L a3);
int tryBody(TryCtx* t) { int r = run(*t->fr, t->pc, t->base); return r == -1 ? -3 : r; }  // -1 from try_call: caught
using TryCall = int (*)(u32 cb, TryCtx* ctx);

template <class T> inline T ld(I a) { T v; memcpy(&v, (void*)(uintptr_t)a, sizeof v); return v; }
template <class T> inline void st(I a, T v) { memcpy((void*)(uintptr_t)a, &v, sizeof v); }
inline double fd(L x) { return std::bit_cast<double>(x); }
inline L df(double d) { return std::bit_cast<L>(d); }
inline L canonicalDouble(L bits) {
  return (bits & 0x7fffffffffffffffull) > 0x7ff0000000000000ull ? 0x7ff8000000000000ull : bits;
}
inline double floorNumber(const NumberOp& n, L* loc, double result) {
  if (n.unrounded != operandStack) loc[n.unrounded] = df(result);
  return std::floor(result);
}
inline float fs(L x) { return std::bit_cast<float>((I)x); }
inline I sf(float f) { return std::bit_cast<I>(f); }
inline I wordBinop(uint8_t op, I a, I b) {
  switch (op) {
    case I32_ADD: return a + b;
    case I32_SUB: return a - b;
    case 0x6c: return a * b;
    case I32_AND: return a & b;
    case I32_OR: return a | b;
    case I32_XOR: return a ^ b;
    case I32_SHL: return a << (b & 31);
    case 0x75: return (I)((int32_t)a >> (b & 31));
    case I32_SHR_U: return a >> (b & 31);
    default: bad("compact word op", op);
  }
}
// Runs from pc until the function returns (-1), execution leaves the control entry `base` (falls out of its end or
// branches to it: 0), or a branch goes past it (1 + how many entries further out).
int run(Frame& fr, u32 pc, int base) {
  IFn& f = *fr.f;
  const uint8_t* c = f.code.data();
  L* loc = fr.loc;
  L* stk = fr.stk;
  Ctl* ctl = fr.ctl;
  int s = fr.s;
#define POP() stk[--s]
#define PUSH(v) (stk[s++] = (L)(v))
#define TOP stk[s - 1]
  // Keep arithmetic and memory operations in the main dispatch. A second
  // dispatch through opcode ranges is expensive on every interpreted access.
#define UNARY(opcode, value) case opcode: { L a = TOP; TOP = (L)(value); break; }
#define BINARY(opcode, operand, value) case opcode: { operand b = (operand)POP(); operand a = (operand)POP(); PUSH(value); break; }
#define DIVIDE(opcode, operand, value) case opcode: { \
  operand b = (operand)POP(); operand a = (operand)POP(); if (!b) __builtin_trap(); PUSH(value); break; }
#define LOAD(opcode, type, cast) case opcode: { \
  I offset = uleb(c, pc); TOP = (L)(cast)ld<type>((I)TOP + offset); break; }
#define STORE(opcode, type) case opcode: { \
  I offset = uleb(c, pc); L value = POP(); I addr = (I)POP(); st<type>(addr + offset, (type)value); break; }
#define NUMBER(opcode, value) case opcode: { \
  const NumberOp& n = f.numberOps[f.side[pc - 1]]; \
  double a = fd(n.left == operandStack ? POP() : loc[n.left]); \
  [[maybe_unused]] double b = fd(n.literal ? n.right : loc[n.right]); \
  L result = (L)(value); \
  if (n.destination == operandStack) PUSH(result); else loc[n.destination] = result; \
  break; }
  auto branch = [&](u32 n) -> int {  // to the n-th enclosing label: -2 to go on at pc, else run's result
    int t = fr.nctl - 1 - (int)n;
    if (t < base) return fr.s = s, 1 + (base - 1 - t);
    if (t < 0) return fr.ret = stk[s - 1], fr.s = s, -1;  // the function's own label: return
    Ctl& k = ctl[t];
    if (k.loop) { s = k.height, fr.nctl = t + 1, pc = k.cont; return -2; }
    if (k.arity) stk[k.height] = stk[s - 1];
    s = k.height + k.arity, fr.nctl = t, pc = k.cont;
    if (t == base) return fr.s = s, 0;
    return -2;
  };
  for (;;) {
    uint8_t op = c[pc++];
    switch (op) {
      case UNREACHABLE: __builtin_trap();
      case DIRECT_IF: {
        if (!(I)POP()) pc = f.side[pc - 1];
        break;
      }
      case GOTO: pc = f.side[pc - 1]; break;
      case GOTO_IF: {
        if ((I)POP()) pc = f.side[pc - 1];
        break;
      }
      case GOTO_TABLE: {
        I index = (I)POP();
        const u32* table = f.branchTables.data() + f.side[pc - 1];
        pc = table[1 + std::min(index, table[0])];
        break;
      }
      case DIRECT_BR: case DIRECT_BR_IF: case DIRECT_BR_TABLE: {
        if (op == DIRECT_BR_IF && !(I)POP()) break;
        u32 target = f.side[pc - 1];
        if (op == DIRECT_BR_TABLE) {
          I index = (I)POP();
          const u32* table = f.branchTables.data() + target;
          target = table[1 + std::min(index, table[0])];
        }
        const Jump& jump = f.jumps[target];
        if (jump.pc == noPc) return fr.ret = TOP, fr.s = s, -1;
        if (jump.arity) stk[jump.height] = TOP;
        s = jump.height + jump.arity;
        pc = jump.pc;
        break;
      }
      case BLOCK: case LOOP: {
        u32 at = pc - 1;
        uint8_t bt = c[pc++];
        ctl[fr.nctl++] = {op == LOOP ? pc : f.side[at], s, op == LOOP ? (uint8_t)0 : arityOf(bt), op == LOOP};
        break;
      }
      case IF: {
        u32 at = pc - 1;
        uint8_t bt = c[pc++];
        I cond = (I)POP();
        ctl[fr.nctl++] = {f.side[at], s, arityOf(bt), false};
        if (!cond) {
          if (f.elseAt[at]) pc = f.elseAt[at];
          else pc = f.side[at], fr.nctl--;
        }
        break;
      }
      case ELSE: {  // the then-arm ended: skip the else-arm
        pc = ctl[--fr.nctl].cont;
        break;
      }
      case ENDOP:
        if (fr.nctl == 0) return fr.ret = TOP, fr.s = s, -1;  // the function's end: its result
        if (--fr.nctl == base) return fr.s = s, 0;
        break;
      case BR: { int r = branch(uleb(c, pc)); if (r != -2) return r; break; }
      case BR_IF: { u32 n = uleb(c, pc); if ((I)POP()) { int r = branch(n); if (r != -2) return r; } break; }
      case TRY_TABLE: {
        u32 at = pc - 1;
        uint8_t bt = c[pc++];
        u32 n = uleb(c, pc), label = 0;
        bool caught = false;
        for (u32 i = 0; i < n; i++) {
          uint8_t k = c[pc++];
          if (k < 2) uleb(c, pc);
          u32 l = uleb(c, pc);
          if (k == 0) caught = true, label = l;
          else bad("unsupported catch kind", k);
        }
        if (!caught) bad("try_table without a catch", 0);
        int height = s, here = fr.nctl;
        ctl[fr.nctl++] = {f.side[at], s, arityOf(bt), false};
        fr.s = s;
        TryCtx t{0, &fr, pc, here};
        int r = ((TryCall)(uintptr_t)tryCallSlot)(wa::slotOf((void*)tryBody), &t);
        s = fr.s;
        if (r == -3) return -1;  // the function returned (fr.ret)
        fr.nctl = here, interpTop = &fr;  // (an exception unwound the frames above without popping them)
        if (r == -1) {  // caught: the payload goes to the catch's label (counted from outside the try_table)
          s = height, PUSH(t.payload);
          int b = branch(label);
          if (b != -2) return b;
          break;
        }
        if (r == 0) { pc = f.side[at]; break; }  // out through the end (or a branch to the try_table)
        int b = branch(r - 1);                   // further out, from outside the try_table
        if (b != -2) return b;
        break;
      }
      case RETURN: return fr.ret = TOP, fr.s = s, -1;
      case CALL: case CALL_INDIRECT: case RETURN_CALL_INDIRECT: {
        u32 type = 0, slot;
        fr.pc = f.side[pc - 1];  // the call offset in the original line table
        if (op == CALL) {  // a body of this batch: (window, sp, a0..a3)
          IFn& g = *(*f.mod)[uleb(c, pc)];
          s -= A0 + NA;
          L r = enter(g, (V*)(uintptr_t)(I)stk[s + W], stk[s + A0], stk[s + A0 + 1], stk[s + A0 + 2], stk[s + A0 + 3]);
          PUSH(r);
          break;
        }
        type = uleb(c, pc), slot = (u32)POP();
        if (type >= 2 + NH) bad("call of type", type);
        TypeCall& tc = types[type];
        s -= tc.n;
        L r = tc.f(slot, stk + s);
        if (op == RETURN_CALL_INDIRECT) return fr.ret = r, fr.s = s, -1;
        if (tc.ret) PUSH(r);
        break;
      }
      case 0x1a: s--; break;  // drop
      case SELECT: { I k = (I)POP(); L b = POP(), a = POP(); PUSH(k ? a : b); break; }
      NUMBER(NUMBER_ADD, df(a + b))
      NUMBER(NUMBER_SUB, df(a - b))
      NUMBER(NUMBER_MUL, df(a * b))
      NUMBER(NUMBER_DIV, df(a / b))
      NUMBER(NUMBER_EQ, a == b)
      NUMBER(NUMBER_NE, a != b)
      NUMBER(NUMBER_LT, a < b)
      NUMBER(NUMBER_GT, a > b)
      NUMBER(NUMBER_LE, a <= b)
      NUMBER(NUMBER_GE, a >= b)
      NUMBER(NUMBER_FLOOR, df(std::floor(a)))
      NUMBER(NUMBER_NEG, df(-a))
      NUMBER(NUMBER_DIV_FLOOR, df(floorNumber(n, loc, a / b)))
      NUMBER(NUMBER_NEG_DIV_FLOOR, df(-floorNumber(n, loc, a / b)))
      NUMBER(NUMBER_ADD_FLOOR, df(floorNumber(n, loc, a + b)))
      NUMBER(NUMBER_NEG_ADD_FLOOR, df(-floorNumber(n, loc, a + b)))
      case WORD_LOAD: {
        const WordLoad& load = f.wordLoads[f.side[pc - 1]];
        I address = (I)loc[load.base] + load.offset;
        if (load.indexKind != IndexKind::None) {
          L raw = loc[load.index];
          I index = load.indexKind == IndexKind::Number ? (I)fd(raw) : (I)raw;
          address += index << load.shift;
        }
        bool wide = load.result == LoadResult::Double || load.result == LoadResult::CanonicalDouble;
        L word = wide ? ld<L>(address) : load.byte ? ld<uint8_t>(address) : ld<I>(address);
        L result = word;
        switch (load.result) {
          case LoadResult::Word: case LoadResult::Double: break;
          case LoadResult::CanonicalDouble:
            loc[load.temporary] = word;
            result = canonicalDouble(word);
            break;
          case LoadResult::SignedWord: result = (int64_t)(int32_t)word; break;
          case LoadResult::SignedNumber: result = df((double)(int32_t)word); break;
          case LoadResult::UnsignedNumber: result = df((double)(I)word); break;
        }
        if (load.destination == operandStack) PUSH(result);
        else loc[load.destination] = result;
        break;
      }
      case CANONICAL_F32: {
        I raw = (I)TOP;
        loc[f.side[pc - 1]] = raw;
        TOP = (raw & 0x7fffffffu) > 0x7f800000u ? 0x7fc00000u : raw;
        break;
      }
      case CANONICAL_F64: case CANONICAL_PROMOTE_F32: {
        L raw = op == CANONICAL_PROMOTE_F32 ? df((double)fs(TOP)) : TOP;
        loc[f.side[pc - 1]] = raw;
        TOP = canonicalDouble(raw);
        break;
      }
      case WORD_BINOP: {
        I b = f.side[pc - 1];
        uint8_t mode = c[pc++], math = c[pc++];
        I a = mode & WordSignedLeft ? (I)(int32_t)fd(TOP) : (I)fd(TOP);
        switch (mode & WordOperandMask) {
          case WordUnsignedLocal: b = (I)fd(loc[b]); break;
          case WordSignedLocal: b = (I)(int32_t)fd(loc[b]); break;
          case WordShiftLocal: b = (I)(int64_t)fd(loc[b]); break;
          case WordLiteral: break;
        }
        I value = wordBinop(math, a, b);
        TOP = df(mode & WordSignedResult ? (double)(int32_t)value : (double)value);
        break;
      }
      case LOCAL_GET: PUSH(loc[uleb(c, pc)]); break;
      case LOCAL_SET: loc[uleb(c, pc)] = POP(); break;
      case LOCAL_TEE: loc[uleb(c, pc)] = TOP; break;
      case GLOBAL_GET: PUSH(uleb(c, pc) ? (I)(uintptr_t)vm : (I)(uintptr_t)getsp()); break;  // 0: the stack pointer, 1: the VM block
      case GLOBAL_SET: uleb(c, pc), s--; break;  // ignored (see the top)
      case I32_CONST: PUSH((I)(int32_t)sleb(c, pc)); break;
      case I64_CONST: PUSH(sleb(c, pc)); break;
      case F32_CONST: { I v; memcpy(&v, c + pc, 4), pc += 4, PUSH(v); break; }
      case F64_CONST: { L v; memcpy(&v, c + pc, 8), pc += 8, PUSH(v); break; }
      LOAD(I32_LOAD, I, I)
      LOAD(I64_LOAD, L, L)
      LOAD(F32_LOAD, I, I)
      LOAD(F64_LOAD, L, L)
      LOAD(0x2c, int8_t, I)    // i32.load8_s
      LOAD(I32_LOAD8_U, uint8_t, I)
      LOAD(0x2e, int16_t, I)   // i32.load16_s
      LOAD(I32_LOAD16_U, uint16_t, I)
      LOAD(0x30, int8_t, int64_t)
      LOAD(0x31, uint8_t, L)
      LOAD(0x32, int16_t, int64_t)
      LOAD(0x33, uint16_t, L)
      LOAD(0x34, int32_t, int64_t)
      LOAD(0x35, I, L)
      STORE(I32_STORE, I)
      STORE(I64_STORE, L)
      STORE(F32_STORE, I)
      STORE(F64_STORE, L)
      STORE(I32_STORE8, uint8_t)
      STORE(0x3b, uint16_t)   // i32.store16
      STORE(0x3c, uint8_t)    // i64.store8
      STORE(0x3d, uint16_t)
      STORE(0x3e, I)

      UNARY(I32_EQZ, (I)a == 0)
      BINARY(I32_EQ, I, a == b)
      BINARY(I32_NE, I, a != b)
      BINARY(0x48, int32_t, a < b)
      BINARY(I32_LT_U, I, a < b)
      BINARY(0x4a, int32_t, a > b)
      BINARY(I32_GT_U, I, a > b)
      BINARY(0x4c, int32_t, a <= b)
      BINARY(0x4d, I, a <= b)
      BINARY(0x4e, int32_t, a >= b)
      BINARY(I32_GE_U, I, a >= b)

      UNARY(0x50, a == 0)    // i64.eqz
      BINARY(I64_EQ, L, a == b)
      BINARY(I64_NE, L, a != b)
      BINARY(I64_LT_S, int64_t, a < b)
      BINARY(I64_LT_U, L, a < b)
      BINARY(I64_GT_S, int64_t, a > b)
      BINARY(0x56, L, a > b)
      BINARY(I64_LE_S, int64_t, a <= b)
      BINARY(0x58, L, a <= b)
      BINARY(I64_GE_S, int64_t, a >= b)
      BINARY(0x5a, L, a >= b)

      BINARY(F32_EQ, I, fs(a) == fs(b))
      BINARY(F32_EQ + 1, I, fs(a) != fs(b))
      BINARY(F32_EQ + 2, I, fs(a) < fs(b))
      BINARY(F32_EQ + 3, I, fs(a) > fs(b))
      BINARY(F32_EQ + 4, I, fs(a) <= fs(b))
      BINARY(F32_EQ + 5, I, fs(a) >= fs(b))
      BINARY(F64_EQ, L, fd(a) == fd(b))
      BINARY(F64_NE, L, fd(a) != fd(b))
      BINARY(F64_LT, L, fd(a) < fd(b))
      BINARY(F64_GT, L, fd(a) > fd(b))
      BINARY(F64_LE, L, fd(a) <= fd(b))
      BINARY(F64_GE, L, fd(a) >= fd(b))

      UNARY(0x67, (I)a ? __builtin_clz((I)a) : 32)    // i32.clz
      UNARY(0x68, (I)a ? __builtin_ctz((I)a) : 32)
      UNARY(0x69, __builtin_popcount((I)a))
      BINARY(I32_ADD, I, a + b)
      BINARY(I32_SUB, I, a - b)
      BINARY(0x6c, I, a * b)
      DIVIDE(0x6d, I, (I)((int32_t)a / (int32_t)b))
      DIVIDE(0x6e, I, a / b)
      DIVIDE(0x6f, I, b == (I)-1 ? 0 : (I)((int32_t)a % (int32_t)b))
      DIVIDE(0x70, I, a % b)
      BINARY(I32_AND, I, a & b)
      BINARY(I32_OR, I, a | b)
      BINARY(I32_XOR, I, a ^ b)
      BINARY(I32_SHL, I, a << (b & 31))
      BINARY(0x75, I, (I)((int32_t)a >> (b & 31)))
      BINARY(I32_SHR_U, I, a >> (b & 31))
      BINARY(0x77, I, (a << (b & 31)) | (a >> ((32 - (b & 31)) & 31)))
      BINARY(0x78, I, (a >> (b & 31)) | (a << ((32 - (b & 31)) & 31)))

      UNARY(0x79, a ? __builtin_clzll(a) : 64)    // i64.clz
      UNARY(0x7a, a ? __builtin_ctzll(a) : 64)
      UNARY(0x7b, __builtin_popcountll(a))
      BINARY(I64_ADD, L, a + b)
      BINARY(I64_SUB, L, a - b)
      BINARY(I64_MUL, L, a * b)
      DIVIDE(0x7f, L, (L)((int64_t)a / (int64_t)b))
      DIVIDE(0x80, L, a / b)
      DIVIDE(0x81, L, b == (L)-1 ? 0 : (L)((int64_t)a % (int64_t)b))
      DIVIDE(0x82, L, a % b)
      BINARY(I64_AND, L, a & b)
      BINARY(I64_OR, L, a | b)
      BINARY(I64_XOR, L, a ^ b)
      BINARY(I64_SHL, L, a << (b & 63))
      BINARY(I64_SHR_S, L, (L)((int64_t)a >> (b & 63)))
      BINARY(I64_SHR_U, L, a >> (b & 63))
      BINARY(0x89, L, (a << (b & 63)) | (a >> ((64 - (b & 63)) & 63)))
      BINARY(0x8a, L, (a >> (b & 63)) | (a << ((64 - (b & 63)) & 63)))

      UNARY(F32_NEG, (I)a ^ 0x80000000u)
      UNARY(F32_FLOOR, sf(std::floor(fs(a))))
      UNARY(F32_SQRT, sf(std::sqrt(fs(a))))
      BINARY(F32_ADD, I, sf(fs(a) + fs(b)))
      BINARY(F32_ADD + int(O_SUB), I, sf(fs(a) - fs(b)))
      BINARY(F32_ADD + int(O_MUL), I, sf(fs(a) * fs(b)))
      BINARY(F32_ADD + int(O_DIV), I, sf(fs(a) / fs(b)))
      UNARY(F64_ABS, df(std::fabs(fd(a))))
      UNARY(F64_NEG, df(-fd(a)))
      UNARY(0x9b, df(std::ceil(fd(a))))
      UNARY(F64_FLOOR, df(std::floor(fd(a))))
      UNARY(F64_TRUNC, df(std::trunc(fd(a))))
      UNARY(0x9e, df(std::nearbyint(fd(a))))
      UNARY(0x9f, df(std::sqrt(fd(a))))
      BINARY(F64_ADD, L, df(fd(a) + fd(b)))
      BINARY(F64_ADD + int(O_SUB), L, df(fd(a) - fd(b)))
      BINARY(F64_ADD + int(O_MUL), L, df(fd(a) * fd(b)))
      BINARY(F64_ADD + int(O_DIV), L, df(fd(a) / fd(b)))
      BINARY(0xa4, L, df(std::fmin(fd(a), fd(b))))
      BINARY(0xa5, L, df(std::fmax(fd(a), fd(b))))
      BINARY(F64_COPYSIGN, L, df(std::copysign(fd(a), fd(b))))

      UNARY(I32_WRAP, (I)a)
      UNARY(I32_TRUNC_F64_S, (I)(int32_t)fd(a))
      UNARY(I32_TRUNC_F64_U, (I)fd(a))
      UNARY(I64_EXTEND_S, (int64_t)(int32_t)(I)a)
      UNARY(I64_EXTEND_U, (I)a)
      UNARY(I64_TRUNC_F64_S, (int64_t)fd(a))
      UNARY(0xb1, (L)fd(a))
      UNARY(F64_CONVERT_I32_S, df((double)(int32_t)(I)a))
      UNARY(F64_CONVERT_I32_U, df((double)(I)a))
      UNARY(F64_CONVERT_I64_S, df((double)(int64_t)a))
      UNARY(0xba, df((double)a))
      UNARY(F32_DEMOTE_F64, sf((float)fd(a)))
      UNARY(F64_PROMOTE_F32, df((double)fs(a)))
      UNARY(I64_EXTEND32_S, (int64_t)(int32_t)(I)a)
      default:  // Keep optimizer-only instructions out of the hot dispatch.
        switch (op) {
          case BR_TABLE: {
            const u32* table = f.branchTables.data() + f.side[pc - 1];
            u32 selector = (I)POP();
            int r = branch(table[1 + std::min(selector, table[0])]);
            if (r != -2) return r;
            break;
          }
          case THROW: {  // throw the Wika tag (the optimizer's rethrow path)
            fr.pc = f.side[pc - 1];
            u32 tag = uleb(c, pc);
            if (tag) bad("throw tag", tag);
            throwValue(POP(), nullptr);
          }
          case WORD_TRUNC_SAT: {
            u32 sub = uleb(c, pc);
            if (sub != 2 && sub != 3) bad("numeric subopcode", sub);
            double value = numeric::truncate32(fd(TOP), sub == 2);
            TOP = (I)(int64_t)value;
            break;
          }
          default: bad("instruction", op);
        }
        break;
    }
  }
#undef POP
#undef PUSH
#undef TOP
#undef UNARY
#undef BINARY
#undef DIVIDE
#undef LOAD
#undef STORE
#undef NUMBER
}

__attribute__((noinline)) L enter(IFn& f, V* w, L a0, L a1, L a2, L a3) {
  if (!f.ready) prepare(f);
  L* loc = (L*)alloca(f.nlocals * sizeof(L));
  uintptr_t region = (uintptr_t)alloca(f.frame + 16);  // the body's frame: [SP - frame, SP)
  memset(loc, 0, f.nlocals * sizeof(L));
  Frame fr;
  fr.f = &f, fr.loc = loc, fr.stk = (L*)alloca(f.noperands * sizeof(L)), fr.s = 0;
  fr.ctl = (Ctl*)alloca(f.ncontrols * sizeof(Ctl));
  fr.nctl = 0, fr.ret = 0, fr.prev = (Frame*)interpTop, fr.pc = f.start;
  interpTop = &fr;
  loc[W] = (I)(uintptr_t)w, loc[A0] = a0, loc[A0 + 1] = a1, loc[A0 + 2] = a2, loc[A0 + 3] = a3;
  loc[SP] = (I)((region + f.frame + 15) & ~(uintptr_t)15);
  run(fr, f.start, -1);
  interpTop = fr.prev;
  return fr.ret;
}
__attribute__((noinline)) L entry(int k, V* w, void* sp, L a0, L a1, L a2, L a3) {
  if (sp < getsp()) setsp(sp);  // (lower only: an interpreted caller passes its frame, which is above us)
  return enter(*fns[k], w, a0, a1, a2, a3);
}
template <int K> L tramp(V* w, void* sp, L a0, L a1, L a2, L a3) { return entry(K, w, sp, a0, a1, a2, a3); }  // small: there are NTRAMP
template <size_t... K> std::vector<u32> trampSlots(std::index_sequence<K...>) { return {wa::slotOf((void*)&tramp<(int)K>)...}; }
std::vector<u32> tramps;
}  // namespace

void interpInit() {
  callTypesInit(), tramps = trampSlots(std::make_index_sequence<NTRAMP>{});
  for (int k = NTRAMP; k-- > 0;) freeK.push_back(k);
}
void interpSetTryCall(u32 slot) { tryCallSlot = slot; }
// A batch's bodies (locals declaration + code, relocated), in function-index order: each gets a trampoline, whose
// table entry ops copies into its slot.
void interpAdd(const std::vector<u32>& slots, std::vector<std::vector<uint8_t>>& bodies, std::vector<int32_t>& ops) {
  auto mod = std::make_shared<std::vector<IFn*>>();
  for (size_t i = 0; i < slots.size(); i++) {
    if (freeK.empty()) ERR("@limit the interpreter ran out of function slots (%d)", NTRAMP);
    int k = freeK.back();
    freeK.pop_back();
    IFn* f = new IFn;
    f->code = std::move(bodies[i]), f->mod = mod, f->slot = slots[i], mod->push_back(f);
    fns[k] = f, kOfSlot[slots[i]] = k;
    ops.push_back((int32_t)slots[i]), ops.push_back((int32_t)tramps[k]);
  }
}
size_t interpRoom(const std::vector<u32>& retiring) {  // free trampolines, once retiring's bodies give theirs back
  size_t n = freeK.size();
  for (u32 s : retiring) n += kOfSlot.count(s);
  return n;
}
void interpRetire(u32 slot) {
  auto it = kOfSlot.find(slot);
  if (it == kOfSlot.end()) return;
  freeK.push_back(it->second), kOfSlot.erase(it);  // (the body itself stays: see fns)
}
// The interpreted frames, innermost first, as wika_where describes them ("name (file:line)"), one per line.
std::string interpTrace_(const char* (*where)(int slot, int off)) {
  std::string t;
  int n = 0;
  for (Frame* f = (Frame*)interpTop; f && n < 64; f = f->prev, n++)
    if (const char* d = where((int)f->f->slot, (int)f->pc); *d) t += std::string("  at ") + d + "\n";
  return t;
}
