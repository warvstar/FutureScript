#pragma once
#include <cstdint>

namespace bufferloop {
// The optimizer builds this plan in the frame after its bounds, epoch and
// overlap checks. The runner neither allocates nor calls user code.
constexpr int maxBases = 4, maxSlots = 22;
enum Op : uint8_t {
  LOAD, LOAD4, STORE, SPLAT, ADD, SUB, MUL, AND, AND_NOT, OR, XOR,
  SHL, SHR_S, SHR_U, EQ, NE, SELECT,
  LOAD_F64, STORE_F64, SPLAT_F64, ADD_F64, SUB_F64, MUL_F64, DIV_F64,
  NEG_F64, SQRT_F64, FLOOR_F64, EQ_F64, NE_F64, LT_F64, GT_F64, LE_F64, GE_F64
};
// LOAD uses a for the base, b for the stride shift and imm for the word offset.
// LOAD4 uses dst, b and the two low bytes of imm for its four result slots.
// STORE reads slot b and writes base a. SELECT reads the false lanes from slot imm.
// STORE_F64 uses imm as its mask slot plus one, or zero for all lanes.
// LOAD_F64 uses imm to request NaN canonicalization.
struct Node {
  Op op;
  uint8_t dst, a, b;
  uint32_t imm;
};
struct Plan {
  uint32_t count, lanes;
  uint32_t bases[maxBases];
  uint64_t constants[maxSlots];
  // count Nodes immediately follow the header.
};
static_assert(sizeof(Node) == 8);
}
