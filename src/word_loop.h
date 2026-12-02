#pragma once
#include <cstdint>

namespace wordloop {
// The optimizer builds this plan in the frame after its bounds, epoch and
// overlap checks. The runner neither allocates nor calls user code.
constexpr int maxBases = 4, maxSlots = 22;
enum Op : uint8_t {
  LOAD, LOAD4, STORE, SPLAT, ADD, SUB, MUL, AND, AND_NOT, OR, XOR,
  SHL, SHR_S, SHR_U, EQ, NE, SELECT
};
// LOAD uses a for the base, b for the stride shift and imm for the word offset.
// LOAD4 uses dst, b and the two low bytes of imm for its four result slots.
// STORE reads slot b and writes base a. SELECT reads the false lanes from slot imm.
struct Node {
  Op op;
  uint8_t dst, a, b;
  uint32_t imm;
};
struct Plan {
  uint64_t count;
  uint32_t bases[maxBases];
  // count Nodes immediately follow the header.
};
static_assert(sizeof(Node) == 8 && sizeof(Plan) == 24);
}
