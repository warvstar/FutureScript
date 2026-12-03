// The optimizing tier's IR: SSA over tier 1's machine locations (x0..x7, the frame slots, the locals' homes), built
// as gen_ir.h receives the same generator calls gen_a64.h does (see docs/optimizing-tier.md). Blocks hold instruction
// indices; operands are indices; a block ends in JMP, BRANCH or RET. SSA is built on the fly (Braun et al., "Simple
// and Efficient Construction of SSA Form"): a variable read walks back through the predecessors, and a block whose
// predecessors aren't all known yet (a loop's head, until its back-edge) gets incomplete phis, completed when sealed.
#pragma once
#include "wika.h"
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The optimizing tier's testing switches (WIKA_OPT_NOSPEC and the like): natively only (wasm hosts give no environment)
inline const char* optSwitch(const char* name) {
#if __wasm__
  return (void)name, nullptr;
#else
  return getenv(name);
#endif
}
#if __wasm__
extern bool interpMode;
#endif
namespace ir {
enum Ty : uint8_t { ANY, NUM, F32, V128 };  // a boxed value in an x-register, a number in a float register, or packed singles
// F32 is set by Passes::f32Kinds on single-precision results and uses a d-register's low 32 bits.
enum Op : uint8_t {
  UNDEF,   // a location read before anything was written to it
  CONST,   // k: the bits (a value, or a raw integer)
  PARAM,   // k: which argument
  PHI,     // args: one per predecessor, in order
  FBIN,    // sub: O_ADD..O_DIV; a, b numbers
  FNEG, FSQRT,
  FFLOOR,  // floor(a), a number (ty F32: of a single)
  FROUND,  // a, a number, rounded to the nearest f32 (an f32's store and arithmetic); ty F32: made a single;
           // flags 1: a is an f32 by its type already (no code: Passes::prepare drops it unless f32Kinds uses it)
  FWIDEN,  // a, a single (ty F32), as the number (exact)
  FMOD,    // a % b, numbers, as rt_binop: a - b * floor(a / b) (no fused multiply)
  IBIN,    // sub: O_BAND..O_SHR; a, b raw integers (INTOF of whole numbers, C_WHOLE checked; a shift's b in 0..63,
           // C_INBOUNDS checked), as rt_binop computes them in 64 bits; a raw integer (FOFI makes it the number); flags 2:
           // O_SHR unsigned (a u64's).
           // Also O_ADD O_SUB O_MUL (64 bits, wrapping), and O_U32 / O_I32: a's low 32 bits, as a u32 / an i32 (b unused)
  BIN,    // sub: any operator, as rt_binop; flags: 1 a is a number, 2 b is; a number fast path inline
  NEG,     // -a, a maybe not a number (rt_binop raises)
  NOT,     // !a
  ADDI,    // a + k, as raw integers (an iteration index)
  IADD,    // a + b, as raw integers (a loop counter's whole-number copy: Passes::intIndices); flags 1: a - b
  INTOF,   // checked number a as a raw integer (sub: O_U32/O_I32 if checked by its type; flags 1: may pass 2^53)
  FOFI,    // raw integer a as a number (a loop counter's number, made from its raw copy: Passes::intIndices)
  GLOAD,   // k: global slot
  GSTORE,  // k: global slot; a
  CALL,    // k: the callee's stub; args (at most 8)
  HELPER,  // sub: the helper; args: x0..x3 (-1: not set); the result in x0
  POLL,    // the safepoint at a back-edge
  // tier 1's sequences, inline cache and all (ic: its index); a slow path's helper saves what is live around it
  FIELD,      // k: the field's symbol (and flags); sub: 1 a store; a: the object; b: the value (a store)
  INDEX,      // sub: 1 a store; a: the list; b: the index; args: {the value} (a store)
  CALLW,      // a call through the window: args = window[0..n] (the callee or receiver first); k: the method's
              // symbol (0: a call); flags: 1 super (k2: the class's global slot)
  CONSTRUCT,  // C(args): args = window[0..n], the class first
  LISTPUSH,   // a.push(b), inline when it can be; else the method (ic: that call's); flags 1: a is checked to be an
              // untyped list and no transaction open; sub 1: the bytes' way first (b is true or false); args {e}:
              // the bytes' end is e (raw: LISTEND, or the last push's) and this is the new end (Passes::pushEnds)
  LISTEND,    // the end of a's bytes (raw, 0 when a is no list or has none), loaded before a loop that pushes
  TYPECHK,    // a must have type k (site: k2); flags: 1 no call for a number
  COLLECT,    // sub: the helper (H_LIST, H_MAP, H_PRINTARGS), over args = the slots it reads
  NUMOF,      // a, which a C_ISNUM branch dominating it found to be a number (flags 1: the parser proved it); no
              // code: a number's register
  VMLOAD,     // the word at x28 + k (the VM block; flags 2: the 32-bit word)
  VMSTORE,    // the word at x28 + k = a (-1: zero; flags 2: the 32-bit word)
  SLOTS,      // instance a's slots (a raw address; a C_HDR branch dominating it checked a's class); flags 1: that header
              // has them inline (no INST_OUT), just after the instance
  GETSLOT,    // slot k of slots a
  SETSLOT,    // slot k of slots a = b
  LISTBASE,   // list a's elements (a raw address; a C_KIND branch dominating it checked a is a list); sub 1: its bytes
              // (List::bits, null unless it is compact)
  LISTLEN,    // list a's length, a number; sub 1: its values' (0 if it is compact), 2: its bytes' (0 if it isn't);
              // sub | 4: as a raw integer
  ELEM,       // element b (a number C_INBOUNDS checked) of elements a; sub 1: of bytes a (true or false); flags 1: b
              // is a raw integer; flags 2 (bytes): the byte itself, 0 or 1. sub 'd' 'f' 'i' 'u' 'b': of a buffer's
              // numbers of that type (BUFBASE), a number (an f32 NaN as the one NaN)
  SETELEM,    // element b of elements a = args[0]; sub 1: of bytes a (args[0] true or false); flags 1 as ELEM's; sub
              // 'd' 'f': of a buffer's numbers (args[0] a number); 'i' 'u': a raw 32-bit integer
  OSRLOAD,    // OSR's way into a loop (Block::osrEntry): what tier 1's frame held in location k (vm->osrBuf, filled by
              // the stub); k = -1, in the entry block: which loop it was in (the loop's Loop::ord)
  // try { } catch: the catch is entered from wherever a throw inside happens (a landing: a block of its own with no
  // predecessors, Func::landings), with nothing in registers but x0, the value thrown. So while a try is open each
  // location written (a frame slot below Func::tryLimit) is also kept in the frame (TSTORE), and read back there.
  TRYBEGIN,   // links try k's record (prev, sp, fp, x26, the landing (block k2), txn, the effect state) into vm->handler
  TRYEND,     // unlinks try k's record (vm->handler = its prev)
  TSTORE,     // location k's copy for the landings = a
  TLOAD,      // in a landing: location k's copy
  CAUGHT,     // in a landing: the value thrown (x0)
  FUEL,       // a step (fuel.cpp): vm->fuel - 1, and rt_fuel when it goes below zero (it may raise [budget])
  CAPLOAD,    // capture k of closure a (a lambda's own closure)
  CAPSTORE,   // capture k of closure a = b (in a transaction, rt_capset saves the closure first)
  EFFIN,      // a function's declared effects k (site k2) in force, as tier 1's effectsIn; the old vm->allowed
  INVENTER,   // links invariant record k (two words in the frame: the previous record, a) into vm->inv, as tier 1's
              // invEnter: true if no call on a was running (an outside call)
  INVLEAVE,   // unlinks invariant record k (vm->inv = its previous)
  REENTER,    // wasm, at a back-edge of loop k2 (Loop::ord) of tier k: now and then, the code compiled to be entered at
              // that loop's top (OSR), given args, the frame slots' values as tier 1 keeps them: so that code V8
              // compiled again (optimized) is entered while this call goes on (lower_wasm.h)
  WIDEV,      // the 64 bits of Wide a (a C_KIND branch dominating it checked a is one), a raw integer; H_WIDE (a HELPER:
              // args {raw, sign}) boxes one (Passes::wideBoxes keeps a u64 or i64 raw between)
  BUFBASE,    // buffer a's numbers (a raw address; a C_KIND branch dominating it checked a is a buffer)
  BUFLEN,     // buffer a's length (its numbers), a number; sub 4: as a raw integer
  VECBASE,    // vector a's components (a raw address, ELEM 'f' reads them; a C_HDR branch dominating it checked a is a
              // Vec of that size); H_VEC2 .. H_VEC4 (HELPERs: args the components, f32s' numbers) make one
  FPACK,      // args: 2..4 numbers, or sub components loaded from vector base a, packed into an f32x4 register
  FPACKOP,    // sub: O_ADD..O_DIV, elementwise on packed a and b
  FLANE,      // sub: the lane of packed a, as a number
  VLOOP,      // a loop's iterations from args[0] (a raw integer) while below args[1], several at once (Func::vloops[k]:
              // Passes::vectorize); args[2..]: its buffers' numbers (BUFBASE) or lists' values (LISTBASE), then the
              // numbers it reads that the loop doesn't change, then lists' bits (VLoop::nzero). Where it stopped (a
              // raw integer): the loop itself does the rest
  // vectors (vec2f..vec4f: f32s of 2 to 4) taken apart into their numbers, where the deopt feedback saw them
  // (gen_ir.h vecOp): no f32s is made unless one escapes
  VECLANE,    // number k of f32s a (a C_VEC branch dominating it checked a), as a double
  F32R,       // number a rounded to the nearest f32 (as storing it in an f32s does)
  VECMAKE,    // an f32s of args (numbers, each an f32 already): k of them; pure, made only if something uses it
  NEWINST,    // a new instance of class a (a C_CLASS branch dominating it checked a), its slots ABSENT; k: its header
              // as the compile saw it (rt_newinst; Passes::scalarize takes apart one that goes nowhere)
  VECSET,     // number k of f32s a (a C_VEC branch dominating it checked a, and C_NOTXN) = number b, rounded to an f32
  JMP,     // succ[0]
  BRANCH,  // sub: Cond; true: succ[0], false: succ[1]
  RET,     // a
  FTOI32,  // a number truncated and saturated to a raw signed 32-bit integer; NaN gives zero
  I32NUM,  // raw signed word a as a number; retain the sign of its original input b for a zero result
  F32BITS, // number a rounded to a float32, returned as a raw unsigned word
  FROMF32BITS, // number from raw unsigned word a holding a non-NaN float32
};
inline constexpr uint8_t ELEM_RAW_WORD = 4;  // for an i32s, u32s or u8s load: return the raw integer
inline bool packedFloats() {
#if __wasm__
  return !::interpMode;
#else
  const char* simd = optSwitch("WIKA_SIMD");
  return !simd || *simd != '0';
#endif
}
enum Cond : uint8_t {
  C_CMP,     // k: O_EQ..O_GE; a, b; flags as BIN's
  C_TRUTHY,  // a is not nil or false
  C_NONNIL,  // a is not nil
  C_ISNUM,   // a is a number
  C_NEBITS,  // a's bits differ from k's
  C_NONZERO, // a's bits are not 0 (flags 1: are 0)
  C_HDR,     // a is an object whose header word is b's bits (a CONST): an instance of one class and slot count, slots
             // inline or not (INST_OUT)
  C_NOTXN,   // no transaction is open
  C_KIND,    // a is an object of kind k (flags 1: and its byte of flags is 0: an untyped list)
  C_INBOUNDS,// 0 <= a < b, numbers (flags 1: raw integers)
  C_ENTRY,   // always true: a loop's entry, whose false edge resumes the generic copy there (guards hoisted
             // out of the loop go before it: lower_a64.h)
  C_POLL,    // the safepoint: true unless one ran code (pollEpoch is no longer k); no false edge: just the safepoint
  C_EPOCH,   // no poll has run code since the compile (pollEpoch is still k): before inlined code; flags 1: pass 2's
  C_BOOL,    // a is true or false
  C_WHOLE,   // number a is a whole number, -2^53 <= a < 2^53 (flags 1: -2^63 <= a < 2^63, an int64)
  C_ORDERED, // none of args (numbers' bits, slot reads: types()) is a NaN: checks of each, made at once (Passes::
             // batchChecks); the false edge goes to them, one by one
  C_ICMP,    // k: O_EQ..O_GE; a, b raw integers (a loop counter's copy and its bound: Passes::intIndices); flags 2:
             // unsigned (a u64's)
  C_BUFET,   // a is a buffer whose numbers are of type k ('d' 'f' 'i' 'u' 'b': Buf::et)
  C_ETYPE,   // a is a list (k2 K::List) or map (K::Map) that passed type k (list<T>, map<K, V>) and keeps it: its byte
             // of flags is 1 (typed alone), its etype k (types.cpp's accepts: such a one takes the type with no look)
  C_CLASS,   // a is an instance of class k (its Class's address: ObjCheck)
  C_VEC,     // a is a live f32s of k numbers (flags 1: of k or more, flags 2: writable)
  C_CLASS_ID,// a is an instance of class id k
};
struct Ins {
  Op op;
  Ty ty = ANY;
  uint8_t sub = 0, flags = 0;
  int a = -1, b = -1, block = -1, line = 0;
  int64_t k = 0, k2 = 0;
  int ic = 0;
  std::vector<int> args;
};
inline int vecBoxSize(const Ins& box) {
  if (box.op == COLLECT && box.sub == H_VEC8) return F32_LANES;
  return box.op == HELPER && box.sub >= H_VEC2 && box.sub <= H_VEC4 ? box.sub - H_VEC2 + 2 : 0;
}
inline Ins vecBox(std::vector<int> components) {
  size_t n = components.size();
  if (n == F32_LANES) return {.op = COLLECT, .sub = H_VEC8, .k = F32_LANES, .args = std::move(components)};
  return {.op = HELPER, .sub = uint8_t(H_VEC2 + n - 2), .args = std::move(components)};
}
struct Block {
  std::vector<int> code;  // phis first, then instructions, the terminator last
  std::vector<int> preds;
  int succ[2] = {-1, -1};
  bool sealed = true, live = false, ended = false;  // live: reachable when made (the entry, or it has predecessors)
  bool cold = false;  // rarely run: a call here saves registers around itself rather than making values spill
  bool landing = false;  // a try's catch, entered by a throw (TRYBEGIN)
  bool generic = false;  // pass 2's generic copy (gen_ir.h), or an edge into it: guards enter it anywhere
  bool unlikely = false; // the less likely way of two that meet (laid out after where they meet: lower_a64.h chain())
  bool osrEntry = false; // OSR: a loop's way in from a tier-1 frame (reading a location there gives what the frame holds)
  std::unordered_map<int, int> defs, incomplete;    // variable -> value (incomplete: phis awaiting the seal)
};
inline bool isTerm(Op o) { return o == JMP || o == BRANCH || o == RET; }

// A vectorized loop's body (VLOOP): its values in order, each lane i's own. LOAD: element i of buffer args[2 + k] (sub:
// ELEM's, 0 a list's values; STORE's sub likewise). For interleaved word loads the index is (i << strideShift) + offset.
// INV: number args[2 + nbase + k], the same in each lane; CONST: k's bits; BIN: a op b (sub O_ADD..O_DIV); NEG, SQRT:
// of a; STORE: element i of buffer args[2 + k] = a, in the lanes of mask c (-1: all), with b an optional prior load
// of those bytes. Masks (each lane all ones or all
// zeros): CMP: a op b (sub O_EQ..O_GE, false when unordered but for O_NE); AND, OR; ANDN: ~a & b. SEL: mask a's lanes
// of b, the others' of c. CHECK: each lane of a is a number (not boxed), else VLOOP stops before this vector of
// iterations (no store before it).
struct VNode {
  // Word operations keep the low 32 bits. WINV uses k for the captured scalar index.
  // A shift uses k for its immediate (bit 5: signed right shift).
  enum Op : uint8_t { LOAD, INV, CONST, BIN, NEG, SQRT, STORE, CMP, AND, ANDN, OR, SEL, CHECK, ROUND, WCONST, WBIN, WCMP, WSEL, FLOOR, WINV, F32BITS } op;
  uint8_t sub = 0;
  int a = -1, b = -1, c = -1;
  int64_t k = 0;
  uint8_t strideShift = 0, offset = 0;
};
struct VLoop {
  std::vector<VNode> nodes;
  bool single = false, words = false;
  int nbase = 0, nzero = 0, nnum = 0;  // args after the invariants: nzero values VLOOP checks are 0 (lists' bits),
                                       // then nnum it checks are numbers; else it does nothing
  std::vector<int64_t> epochs;  // its C_EPOCH checks' (no poll runs code in it: each true at its start, or it does nothing)
  bool bufferOnly() const {
    if (nzero || nnum) return false;
    for (const VNode& n : nodes) {
      if (words) {
        if (n.op == VNode::WCONST || n.op == VNode::WINV || n.op == VNode::WBIN || n.op == VNode::WCMP || n.op == VNode::WSEL ||
            (single && n.op == VNode::F32BITS)) continue;
        if ((n.op == VNode::LOAD || n.op == VNode::STORE) && (n.sub == 'i' || n.sub == 'u') && n.c < 0) continue;
        if (!single) {
          if (n.op == VNode::SEL || n.op == VNode::AND || n.op == VNode::ANDN || n.op == VNode::OR || (n.op == VNode::CONST && n.k == -1)) continue;
          return false;
        }
      }
      switch (n.op) {
        case VNode::LOAD: case VNode::STORE:
          if (n.sub != 'f' && n.sub != 'd') return false;
          if (n.op == VNode::STORE && n.c >= 0 && n.sub == 'f' && !single) return false;
          break;
        case VNode::INV: case VNode::CONST: case VNode::BIN: case VNode::NEG: case VNode::SQRT: case VNode::FLOOR:
        case VNode::CMP: case VNode::AND: case VNode::ANDN: case VNode::OR: case VNode::SEL: break;
        default: return false;
      }
    }
    return true;
  }
  std::vector<int> scales() const {
    std::vector<int> out(nbase, 3);
    for (const VNode& n : nodes)
      if (n.op == VNode::LOAD || n.op == VNode::STORE)
        out[n.k] = n.sub == 'b' ? 0 : n.sub && n.sub != 'd' ? 2 : 3;
    return out;
  }
  std::vector<int> stepScales() const {
    auto out = scales();
    for (const VNode& n : nodes)
      if (n.op == VNode::LOAD && n.strideShift) out[n.k] = 2 + n.strideShift;
    return out;
  }
  bool interleavedLoad4(size_t j) const {
    const VNode& first = nodes[j];
    if (first.op != VNode::LOAD || first.strideShift != 2 || first.offset != 0 || j + 3 >= nodes.size())
      return false;
    for (int lane = 1; lane < 4; ++lane) {
      const VNode& other = nodes[j + lane];
      if (other.op != VNode::LOAD || other.k != first.k || other.offset != lane) return false;
    }
    return true;
  }
  // The constants and invariants live across all batches. Other values
  // can give up their register after their last use in each packet.
  std::vector<int> registerSlots() const {
    int count = (int)nodes.size();
    std::vector<int> last(count), slots(count, -1), ends;
    for (int j = 0; j < count; ++j) {
      const VNode& n = nodes[j];
      last[j] = j;
      for (int input : {n.a, n.b, n.c})
        if (input >= 0) last[input] = j;
      if (n.op == VNode::INV || n.op == VNode::CONST || n.op == VNode::WCONST || n.op == VNode::WINV) {
        slots[j] = (int)ends.size();
        ends.push_back(count);
      }
    }
    for (int j = 0; j < count; ++j) {
      if (slots[j] >= 0 || nodes[j].op == VNode::STORE) continue;
      int k = 0;
      while (k < (int)ends.size() && ends[k] >= j) ++k;
      slots[j] = k;
      if (k == (int)ends.size()) ends.push_back(last[j]);
      else ends[k] = last[j];
    }
    return slots;
  }
  std::vector<char> canonicalLoads() const {
    std::vector<char> needed(nodes.size());
    for (const VNode& n : nodes) {
      // Comparisons already treat every NaN the same. A store's prior load preserves bits.
      if (n.op == VNode::CMP) continue;
      if (n.a >= 0) needed[n.a] = true;
      if (n.b >= 0 && n.op != VNode::STORE) needed[n.b] = true;
      if (n.c >= 0) needed[n.c] = true;
    }
    return needed;
  }
};
struct Func {
  std::vector<Ins> ins;
  std::vector<Block> blocks;
  std::vector<int> fwd;  // a value replaced by another (a trivial phi): resolve through R()
  int cur = 0, line = 0;
  bool coldBlocks = false;  // new blocks are cold (the generic copy: see gen_ir.h)
  std::vector<u32> guard;  // arguments checked to be numbers on entry (a failed check runs the tier-1 body)
  bool calls = false;      // calls compiled code (the entry checks the stack)
  bool entryPoll = true;   // wasm: the host can hold scratch across a GPU kernel's synchronous entry
  // OSR (on-stack replacement): the entry block (0) dispatches on which loop a tier-1 frame was in, to that loop's way
  // in (osrEntries: Loop::ord, block), whose callee-saved pairs the stub restores; reading a location there gives what
  // that frame holds (OSRLOAD). -1: an ordinary function.
  int osrBlock = -1, osrPairs = 0, osrFpairs = 0;
  std::vector<std::pair<int, int>> osrEntries;
  int reSlots = 0;  // wasm: the frame slots tier 1 keeps past the argument window (REENTER writes them)
  int npar = 0;  // wasm: frame slots below this are the argument window's (OSRLOAD reads tier 1's frame above them)
  std::vector<VLoop> vloops;  // VLOOP's bodies
  std::vector<int> landings;  // try's catches (blocks entered by a throw: TRYBEGIN), roots of the graph as block 0 is
  int tryLimit = 0;           // while a try is open: frame slots below this are kept for its catch too (write())
  bool inlined = false;       // calls were inlined (else C_EPOCH checks go: lower_a64.h)
  CodeUnit* stub = nullptr;        // the function's stub, and its tier-1 body (wasm: the entry guard's way out)
  CodeUnit* deopt = nullptr;
  Func() { ins.push_back({.op = UNDEF}), fwd.push_back(-1), newBlock(true, true); }  // value 0: UNDEF (in no block)

  int R(int v) const { while (v >= 0 && fwd[v] >= 0) v = fwd[v]; return v; }
  std::vector<int> packedBinary(int op, const std::vector<int>& left, const std::vector<int>& right) {
    if (left.size() == F32_LANES) {
      auto lo = packedBinary(op, {left.begin(), left.begin() + 4}, {right.begin(), right.begin() + 4});
      auto hi = packedBinary(op, {left.begin() + 4, left.end()}, {right.begin() + 4, right.end()});
      lo.insert(lo.end(), hi.begin(), hi.end());
      return lo;
    }
    auto pack = [&](const std::vector<int>& lanes) {
      const Ins& first = ins[R(lanes.front())];
      if (first.op == FLANE && first.sub == 0) {
        int source = R(first.a);
        size_t j = 1;
        for (; j < lanes.size(); ++j) {
          const Ins& lane = ins[R(lanes[j])];
          if (lane.op != FLANE || lane.sub != j || R(lane.a) != source) break;
        }
        if (j == lanes.size()) return source;
      }
      if (first.op == ELEM && first.sub == 'f' && ins[R(first.a)].op == VECBASE) {
        int base = R(first.a);
        size_t j = 0;
        for (; j < lanes.size(); ++j) {
          const Ins& lane = ins[R(lanes[j])];
          if (lane.op != ELEM || lane.sub != 'f' || !(lane.flags & 1) || R(lane.a) != base) break;
          const Ins& index = ins[R(lane.b)];
          if (index.op != CONST || index.k != (int64_t)j) break;
        }
        if (j == lanes.size()) return add({.op = FPACK, .ty = V128, .sub = (uint8_t)j, .a = base});
      }
      return add({.op = FPACK, .ty = V128, .args = lanes});
    };
    int a = pack(left), b = pack(right);
    int result = add({.op = FPACKOP, .ty = V128, .sub = (uint8_t)op, .a = a, .b = b});
    std::vector<int> out;
    for (size_t j = 0; j < left.size(); ++j) out.push_back(add({.op = FLANE, .ty = NUM, .sub = (uint8_t)j, .a = result}));
    return out;
  }
  int newBlock(bool sealed, bool live) {
    blocks.push_back({}), blocks.back().sealed = sealed, blocks.back().live = live, blocks.back().cold = blocks.back().generic = coldBlocks;
    return (int)blocks.size() - 1;
  }
  int make(Ins i, int b) {  // a value in block b (phis go first)
    i.block = b, i.line = line;
    ins.push_back(std::move(i)), fwd.push_back(-1);
    int v = (int)ins.size() - 1;
    auto& c = blocks[b].code;
    if (ins[v].op == PARAM || ins[v].op == OSRLOAD || ins[v].op == TLOAD || ins[v].op == CAUGHT) c.insert(c.begin(), v);  // (made when first read, maybe after the entry block ended)
    else if (ins[v].op == PHI) {
      size_t at = 0;
      while (at < c.size() && ins[c[at]].op == PHI) at++;
      c.insert(c.begin() + at, v);
    } else c.push_back(v);
    return v;
  }
  int add(Ins i) {  // in the current block; after a terminator, the code is unreachable: it goes in a dead block
    if (blocks[cur].ended) cur = newBlock(true, false);
    int v = make(std::move(i), cur);
    if (isTerm(ins[v].op)) blocks[cur].ended = true;
    return v;
  }
  int konst(V bits) { return add({.op = CONST, .ty = isNum(bits) ? NUM : ANY, .k = (int64_t)bits}); }

  // ---- variables (Braun et al.) ----
  // Inlined code's locations are its own: past INL_VARS, one range per inlining level.
  static constexpr int INL_VARS = 1 << 20;
  static constexpr int OSR_WHICH = 986;  // (OSR: which loop the tier-1 frame is in, read in the entry block)
  int varOff = 0;
  int mapVar(int var) const { return var + varOff; }
  void write(int var, int v) {
    var = mapVar(var);
    blocks[cur].defs[var] = v;
    if (var >= 1000 && var - 1000 < tryLimit && R(v) > 0) add({.op = TSTORE, .a = v, .k = var});
  }
  int read(int var) { return readIn(mapVar(var), cur); }
  int readIn(int var, int b) {
    if (auto it = blocks[b].defs.find(var); it != blocks[b].defs.end()) return R(it->second);
    int v;
    Block& B = blocks[b];
    if (B.osrEntry) v = var >= INL_VARS ? 0 : osrLoad(var, b);
    else if (!B.sealed) v = make({.op = PHI}, b), blocks[b].incomplete[var] = v;
    else if (B.preds.empty()) v = var >= INL_VARS ? 0 : b == osrBlock ? osrLoad(var, b) : B.landing ? landingLoad(var, b) : b == 0 && var < 8 ? param(var) : 0;
    else if (B.preds.size() == 1) v = readIn(var, B.preds[0]);
    else {
      v = make({.op = PHI}, b);
      blocks[b].defs[var] = v;
      v = phiOperands(var, v);
    }
    blocks[b].defs[var] = v;
    return v;
  }
  int param(int i) {  // argument i, as it arrives (in the entry block)
    for (int v : blocks[0].code) if (ins[v].op == PARAM && ins[v].k == i) return v;
    return make({.op = PARAM, .k = i}, 0);
  }
  int osrLoad(int var, int b) {  // a home (x19..x25, d8..d15) or a frame slot; anything else isn't live at a loop's top
    if (var == OSR_WHICH) return make({.op = OSRLOAD, .k = -1}, b);  // (which loop the frame is in: the entry's dispatch)
    bool d = var >= 208 && var < 216;
    if (!(var >= 19 && var <= 25) && !d && var < 1000) return 0;
    return make({.op = OSRLOAD, .ty = d ? NUM : ANY, .k = var}, b);
  }
  int landingLoad(int var, int b) {  // x0: the value thrown; a frame slot: its copy (TSTORE); else nothing
    if (var == 0) return make({.op = CAUGHT}, b);
    return var >= 1000 ? make({.op = TLOAD, .k = var}, b) : 0;
  }
  int phiOperands(int var, int phi) {
    int b = ins[phi].block;
    for (int p : std::vector<int>(blocks[b].preds)) {
      int v = readIn(var, p);
      ins[phi].args.push_back(v);
    }
    return trivial(phi);
  }
  int trivial(int phi) {  // a phi of one value (and itself) is that value
    int same = -1;
    for (int a : ins[phi].args) {
      a = R(a);
      if (a == same || a == phi || a == 0) continue;  // (0: UNDEF, read on a path nothing runs, may be anything)
      if (same >= 0) return phi;
      same = a;
    }
    if (same < 0) same = 0;
    fwd[phi] = same;
    return same;
  }
  // Phis that only pass one value round among themselves (a cycle of them, as two copies of a loop that go into
  // each other make): that value (Braun et al., section 3.2: redundant phi SCCs, by Tarjan's algorithm, again on what
  // is left of one until none goes).
  bool redundantPhis() {
    bool any = false;
    for (bool again = true; again;) {
      again = false;
      std::vector<int> phis;
      for (auto& B : blocks) for (int v : B.code) if (ins[v].op == PHI && fwd[v] < 0) phis.push_back(v);
      std::unordered_map<int, int> idx, low;
      std::vector<int> stack;
      std::unordered_set<int> on;
      int n = 0;
      std::function<void(int)> visit = [&](int v) {
        idx[v] = low[v] = n++, stack.push_back(v), on.insert(v);
        for (int a : ins[v].args) {
          a = R(a);
          if (a <= 0 || ins[a].op != PHI) continue;
          if (!idx.count(a)) visit(a), low[v] = std::min(low[v], low[a]);
          else if (on.count(a)) low[v] = std::min(low[v], idx[a]);
        }
        if (low[v] != idx[v]) return;
        std::vector<int> scc;
        for (int w = -1; w != v;) w = stack.back(), stack.pop_back(), on.erase(w), scc.push_back(w);
        std::unordered_set<int> in(scc.begin(), scc.end());
        int same = -1;
        for (int p : scc)
          for (int a : ins[p].args) {
            a = R(a);
            if (a == 0 || in.count(a) || a == same) continue;
            if (same >= 0) return;  // (two values come in: these phis choose)
            same = a;
          }
        for (int p : scc) fwd[p] = same < 0 ? 0 : same;
        any = again = true;
      };
      for (int v : phis) if (!idx.count(v) && fwd[v] < 0) visit(v);
    }
    return any;
  }
  void seal(int b) {
    for (auto [var, phi] : std::unordered_map<int, int>(blocks[b].incomplete)) phiOperands(var, phi);
    blocks[b].incomplete.clear(), blocks[b].sealed = true;
  }

  // ---- edges: (block, successor) pairs, encoded block * 2 + which, made before their target exists ----
  void link(int e, int to) {
    int from = e >> 1;
    blocks[from].succ[e & 1] = to;
    blocks[to].preds.push_back(from);
    blocks[to].live = true;
  }
  // A branch target here: a new block, which the current one falls into (unless it ended) and the edges reach.
  template <class Edges> int label(const Edges& edges, bool sealed = true) {
    bool fall = !blocks[cur].ended && blocks[cur].live;
    int from = cur, b = newBlock(false, false);
    if (fall) add({.op = JMP}), link(from * 2, b);
    for (int e : edges) link(e, b);
    cur = b;
    if (sealed) seal(b);
    return b;
  }
  int jumpFwd() {  // b <somewhere later>: the edge; the code after it is unreachable
    int from = cur;
    add({.op = JMP});
    return from * 2;
  }
  void jumpTo(int b) {  // b <an earlier block> (a loop's back-edge)
    int from = cur;
    add({.op = JMP}), link(from * 2, b);
  }
  // A conditional branch: true falls through into a new block; returns the false edge.
  int branch(Ins t) {
    t.op = BRANCH;
    int from = cur;
    add(std::move(t));
    int b = newBlock(false, false);
    link(from * 2, b), seal(b), cur = b;
    return from * 2 + 1;
  }
};
}  // namespace ir
