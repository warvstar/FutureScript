// The numeric rules, in one place: which kind of number two operands meet in, what an operator gives, and which
// literals fit a kind. gpu fns (wgsl.cpp's Tr) read them, and the plain compiler will (docs/typing.md, step 3), so the
// two can't drift apart. Changing a meaning means changing it here, and tests/conformance.py checks every way a typed
// expression runs against the others.
//
// For now these are gpu fns' rules as they were: a u32's - and / and an i32's / are computed in f32, and `num` is f32.
#pragma once
#include <cmath>

namespace numeric {
// LIT: a whole-number literal, not yet given a kind (it takes the kind of what it meets).
enum Kind { F32, F16, U32, I32, U64, I64, LIT, OTHER };
inline bool isInt(Kind k) { return k == U32 || k == I32; }
inline bool isWide(Kind k) { return k == U64 || k == I64; }
inline bool isWhole(double n) { return n == std::trunc(n) && std::fabs(n) < 9007199254740992.0; }

// The operators, as the rules tell them apart.
enum Op { ADD, SUB, MUL, DIV, MOD, AND, OR, XOR, SHL, SHR, CMP };

// Why two kinds don't meet (NONE: they do).
enum Clash { NONE, WIDE_MIX, SIGN_MIX };

struct Operand {
  Kind k;
  bool floatLit = false;  // an f32 literal (which an f16 makes an f16)
};

// The kind two scalars meet in: a u64 meets u64s, u32s and whole literals (an i64 i64s, i32s and literals); f16 if
// either is (and the other is no f32 but a literal), else f32 if either is, else i32 or u32 if either is (not both),
// else f32.
struct Meet { Kind k; Clash clash; };
inline Meet meet(Operand l, Operand r) {
  if (isWide(l.k) || isWide(r.k)) {
    Kind w = isWide(l.k) ? l.k : r.k, o = isWide(l.k) ? r.k : l.k;
    if (o == w || o == LIT || o == (w == U64 ? U32 : I32)) return {w, NONE};
    return {w, WIDE_MIX};
  }
  if (l.k == F16 || r.k == F16) {
    const Operand& o = l.k == F16 ? r : l;
    return {o.k == F32 && !o.floatLit ? F32 : F16, NONE};
  }
  if (l.k == F32 || r.k == F32) return {F32, NONE};
  bool i = l.k == I32 || r.k == I32, u = l.k == U32 || r.k == U32;
  if (i && u) return {I32, SIGN_MIX};
  return {i ? I32 : u ? U32 : F32, NONE};
}

// The kind arithmetic (+ - * / %) on operands that met in k is computed in: a u32's - and / and an i32's / in f32.
inline Kind arith(Op op, Kind k) {
  if (k == U32 && op != ADD && op != MUL && op != MOD) return F32;
  if (k == I32 && op == DIV) return F32;
  return k;
}
// Whether % in kind k is floored (fut's: the divisor's sign), rather than an unsigned remainder.
inline bool floored(Kind k) { return k != U32 && k != U64; }

// The kind & | ^ give on two 32-bit operands, and << >> on a 32-bit left side: i32 if the left (or, but for a shift,
// the right) is, else u32. A shift's count is a u32.
inline Kind bits(Op op, Kind l, Kind r) {
  bool shift = op == SHL || op == SHR;
  return (l == I32 || (!shift && r == I32)) ? I32 : U32;
}
// The counts a literal shift takes on a kind: 0 to 63 for a 64-bit number, 0 to 31 otherwise.
inline int shiftLimit(Kind left) { return isWide(left) ? 64 : 32; }

// Whether a whole-number literal fits kind k.
inline bool fits(double n, Kind k) {
  switch (k) {
    case U32: return isWhole(n) && n >= 0 && n < 4294967296.0;
    case I32: return isWhole(n) && n >= -2147483648.0 && n < 2147483648.0;
    case U64: return n >= 0 && n < 18446744073709551616.0;  // (past 2^53, fut's nearest double: a whole number still)
    case I64: return n >= -9223372036854775808.0 && n < 9223372036854775808.0;
    default: return true;
  }
}
}  // namespace numeric
