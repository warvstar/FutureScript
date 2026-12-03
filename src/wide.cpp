// u64 and i64 in plain code (docs/typing.md, step 3): a Wide, an immutable box of the 64 bits, wherever such a value
// goes. Their arithmetic is gpu fns' (gpu_eval.cpp's bin64, WGSL's u32s two at a time): + - * wrap, / truncates
// toward zero (x / 0 is x), % is floored for an i64 and unsigned for a u64 (x % 0 is 0), & | ^, shifts by their
// count mod 64 (>> keeps an i64's sign), comparisons signed or not as the kind is.
#include "wika.h"
#include <cmath>

V newWide(uint64_t v, bool sign) {
  Wide* w = make<Wide>();
  w->v = v, w->nslots = sign;
  return box(w);
}
// A number's bits as a u64 or i64, if it is whole and in range
static bool wholeBits(double d, bool sign, uint64_t* out) {
  if (d != std::trunc(d)) return false;  // (NaN too)
  if (sign) {
    if (!(d >= -9223372036854775808.0 && d < 9223372036854775808.0)) return false;
    return *out = (uint64_t)(int64_t)d, true;
  }
  if (!(d >= 0 && d < 18446744073709551616.0)) return false;
  return *out = d >= 9223372036854775808.0 ? (uint64_t)(d - 9223372036854775808.0) + (1ull << 63) : (uint64_t)d, true;
}
bool wideBits(V v, bool sign, uint64_t* bits) {
  if (is(v, K::Wide)) {
    const Wide* w = as<Wide>(v);
    if (w->sign() != sign && (w->v >> 63)) return false;
    *bits = w->v;
    return true;
  }
  return isNum(v) && wholeBits(num(v), sign, bits);
}
V toWide(V v, bool sign) {
  if (is(v, K::Wide) && as<Wide>(v)->sign() == sign) return v;
  uint64_t bits;
  return wideBits(v, sign, &bits) ? newWide(bits, sign) : 0;
}
double wideNum(const Wide* w) { return w->sign() ? (double)(int64_t)w->v : (double)w->v; }
std::string wideText(const Wide* w) { return w->sign() ? std::to_string((int64_t)w->v) : std::to_string(w->v); }
// The whole number v is as a double, if one holds it exactly
static bool exactNum(const Wide* w, double* d) {
  *d = wideNum(w);  // (rounded up past the kind's range: not exact)
  if (w->sign()) return *d < 9223372036854775808.0 && (int64_t)*d == (int64_t)w->v;
  if (*d >= 18446744073709551616.0) return false;
  return (*d >= 9223372036854775808.0 ? (uint64_t)(*d - 9223372036854775808.0) + (1ull << 63) : (uint64_t)*d) == w->v;
}
bool wideEqual(V a, V b) {
  const Wide* x = as<Wide>(a);
  if (is(b, K::Wide)) {
    const Wide* y = as<Wide>(b);
    if (x->sign() == y->sign()) return x->v == y->v;
    return x->v == y->v && !(x->v >> 63);  // (the same whole number: neither past 2^63 / negative)
  }
  double d;
  return isNum(b) && exactNum(x, &d) && d == num(b);
}
u32 wideHash(const Wide* w) {  // (mapSlot's for a number: small whole ones themselves, else the bits mixed)
  double d;
  if (exactNum(w, &d)) {
    if (std::fabs(d) < 1e9) return (u32)(int)d;
    return (u32)((box(d) * 0x9E3779B97F4A7C15ull) >> 32);
  }
  return (u32)(((w->v ^ 0x5bd1e995ull) * 0x9E3779B97F4A7C15ull) >> 32);
}

static const char* OPS[] = {"+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">=", "&", "|", "^", "<<", ">>"};
static const char* kindName(bool sign) { return sign ? "i64" : "u64"; }
static const char* aKind(bool sign) { return sign ? "an i64" : "a u64"; }
// An operator with a Wide side. adapt (op | O_W64): a number on the other side converts to its kind (a shift's count
// is any whole number); else only a negation's 0 - x does, and a number there raises: in untyped code the compiler
// can't know a value is a u64, so a literal that met one would mean one thing where it can tell and another where
// it can't.
V wideBinop(V a, V b, int op, bool adapt) {
  bool wa = is(a, K::Wide), wb = is(b, K::Wide);
  bool shift = op == O_SHL || op == O_SHR;
  if (op == O_EQ || op == O_NE) return boxb(wideEqual(wa ? a : b, wa ? b : a) == (op == O_EQ));
  if (op > O_SHR) ERR("@operand %s on %ss", OPS[op], kindName(as<Wide>(wa ? a : b)->sign()));
  bool sign = as<Wide>(wa ? a : b)->sign();
  if (wa && wb && as<Wide>(a)->sign() != as<Wide>(b)->sign() && !(shift))
    ERR("@type a u64 and an i64 don't mix (%s): convert one (u64(x) or i64(x), which wrap)", OPS[op]);
  auto side = [&](V v, bool left) -> uint64_t {
    if (is(v, K::Wide)) return as<Wide>(v)->v;
    if (!left && shift && wa) {  // a count: any whole number, mod 64
      if (isNum(v) && num(v) == std::trunc(num(v)) && std::fabs(num(v)) < 9223372036854775808.0) return (uint64_t)(int64_t)num(v);
      ERR("@type a shift's count must be a whole number, got %s", isNum(v) ? toStr(v).c_str() : typeName(v));
    }
    if (!isNum(v)) ERR("@operand bad operands for '%s': %s and %s", OPS[op], typeName(a), typeName(b));
    uint64_t r;
    bool negation = left && op == O_SUB && v == 0;  // -x: 0 - x
    if (!adapt && !negation)
      ERR("@type %s meets a number under '%s': convert one (%s(x), or num(k)), or declare the untyped side's type, which a "
          "number then adapts to", aKind(sign), OPS[op], kindName(sign));
    if (!wholeBits(num(v), sign, &r))
      ERR("@type the %s side of %s must be %s (it meets one), got the number %s", left ? "left" : "right", OPS[op], aKind(sign), toStr(v).c_str());
    return r;
  };
  uint64_t x = side(a, true), y = side(b, false);
  int64_t sx = (int64_t)x, sy = (int64_t)y;
  switch (op) {
    case O_LT: return boxb(sign ? sx < sy : x < y);
    case O_LE: return boxb(sign ? sx <= sy : x <= y);
    case O_GT: return boxb(sign ? sx > sy : x > y);
    case O_GE: return boxb(sign ? sx >= sy : x >= y);
    default: break;
  }
  uint64_t r;
  switch (op) {
    case O_ADD: r = x + y; break;
    case O_SUB: r = x - y; break;
    case O_MUL: r = x * y; break;
    case O_DIV:
      if (!sign) r = y ? x / y : x;
      else r = sy == 0 || (sy == -1 && sx == INT64_MIN) ? x : (uint64_t)(sx / sy);
      break;
    case O_MOD:
      if (!sign) r = y ? x % y : 0;
      else {
        int64_t m = sy == 0 || sy == -1 ? 0 : sx % sy;
        r = (uint64_t)(m != 0 && (m < 0) != (sy < 0) ? m + sy : m);
      }
      break;
    case O_BAND: r = x & y; break;
    case O_BOR: r = x | y; break;
    case O_BXOR: r = x ^ y; break;
    case O_SHL: r = x << (y & 63); break;
    default: r = sign ? (uint64_t)(sx >> (y & 63)) : x >> (y & 63); break;
  }
  return newWide(r, sign);
}

// u64(x), i64(x): as WGSL converts (gpu_eval.cpp's conv64): one of either kind keeps its bits; a number truncates
// toward zero and saturates (NaN: 0); the @wrap forms, for a value the compiler knows is whole (a u32, an i32, a
// literal), wrap a whole number mod 2^64.
static V convert(V v, bool sign, bool wrap, const char* f) {
  if (is(v, K::Wide)) return as<Wide>(v)->sign() == sign ? v : newWide(as<Wide>(v)->v, sign);
  if (!isNum(v)) ERR("@argument %s() expects a number, got %s", f, typeName(v));
  double d = num(v);
  if (d != d) return newWide(0, sign);
  d = std::trunc(d);
  if (wrap && std::fabs(d) < 18446744073709551616.0) {
    uint64_t m = std::fabs(d) >= 9223372036854775808.0 ? (uint64_t)(std::fabs(d) - 9223372036854775808.0) + (1ull << 63) : (uint64_t)std::fabs(d);
    return newWide(d < 0 ? 0 - m : m, sign);
  }
  uint64_t b;
  if (sign) b = d <= -9223372036854775808.0 ? (uint64_t)INT64_MIN : d >= 9223372036854775808.0 ? (uint64_t)INT64_MAX : (uint64_t)(int64_t)d;
  else if (d <= 0) b = 0;
  else if (d >= 18446744073709551616.0) b = ~0ull;
  else wholeBits(d, false, &b);
  return newWide(b, sign);
}
void wideInit() {
  native<+[](V v) { return convert(v, false, false, "u64"); }>("u64");
  native<+[](V v) { return convert(v, true, false, "i64"); }>("i64");
  native<+[](V v) { return convert(v, false, true, "u64"); }>("u64@wrap");
  native<+[](V v) { return convert(v, true, true, "i64"); }>("i64@wrap");
}
