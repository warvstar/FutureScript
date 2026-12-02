// Lower the scalar subset of a typed GPU unit into the regular optimizing IR.
// Returning false leaves the unit available to the existing GPU evaluator.
#pragma once
#include "gpu_ir.h"

namespace gpu {
struct ScalarLowering {
  const Unit& unit;
  ir::Func ir;
  int variable = 1000;
  int remaining = 1600;
  bool supported = true;
  struct CallFrame {
    int base, result;
    std::vector<int> returns;
  };
  struct Loop {
    std::vector<int> breaks, continues;
  };
  std::vector<CallFrame> frames;
  std::vector<Loop> loops;

  static bool scalar(int type) {
    return isScalar(type) || isWide(type) || type == BOOL;
  }
  bool live() const {
    return ir.blocks[ir.cur].live && !ir.blocks[ir.cur].ended;
  }
  int unsupported() { supported = false; return 0; }
  int integer(int64_t bits) { return ir.add({.op = ir::CONST, .k = bits}); }
  int number(double value) { return ir.konst(box(value)); }
  int unary(ir::Op op, int v) { return ir.add({.op = op, .a = v}); }
  int bits(int op, int a, int b, bool unsign = false) {
    return ir.add({.op = ir::IBIN, .sub = (uint8_t)op, .flags = uint8_t(unsign ? 2 : 0), .a = a, .b = b});
  }
  int width32(int type, int v) { return bits(type == I32 ? O_I32 : O_U32, v, v); }
  int asFloat(int v) { return ir.add({.op = ir::FROUND, .ty = ir::NUM, .a = v}); }
  int helper(Helper what, std::initializer_list<int> args) {
    return ir.add({.op = ir::HELPER, .sub = (uint8_t)what, .args = std::vector<int>(args)});
  }
  int asHalf(int v) { return helper(H_BINOP, {v, number(1), integer(O_F16 | O_MUL)}); }
  int fp(int op, int a, int b) {
    return asFloat(ir.add({.op = ir::FBIN, .ty = ir::NUM, .sub = (uint8_t)op, .a = a, .b = b}));
  }
  static int operatorOf(int token) {
    switch (token) {
      case '+': return O_ADD;
      case '-': return O_SUB;
      case '*': return O_MUL;
      case '/': return O_DIV;
      case '%': return O_MOD;
      case '&': return O_BAND;
      case '|': return O_BOR;
      case '^': return O_BXOR;
      case T_SHL: return O_SHL;
      case T_SHR: return O_SHR;
      case T_EQ: return O_EQ;
      case T_NE: return O_NE;
      case '<': return O_LT;
      case T_LE: return O_LE;
      case '>': return O_GT;
      case T_GE: return O_GE;
    }
    return -1;
  }
  int test(int v) { return ir.branch({.sub = ir::C_TRUTHY, .a = v}); }
  int compare(int op, int a, int b, int type) {
    bool raw = isInt(type) || isWide(type) || type == BOOL;
    return ir.branch({.sub = uint8_t(raw ? ir::C_ICMP : ir::C_CMP),
                      .flags = uint8_t(raw ? (type == U64 ? 2 : 0) : 3), .a = a, .b = b, .k = op});
  }
  template <class Yes, class No>
  int choose(int other, Yes yes, No no) {
    int slot = variable++;
    ir.write(slot, yes());
    int done = ir.jumpFwd();
    ir.label(std::array<int, 1>{other});
    ir.write(slot, no());
    ir.label(std::array<int, 1>{done});
    return ir.read(slot);
  }
  int compareValue(int op, int a, int b, int type) {
    int yes = ir.konst(TRUE_), no = ir.konst(FALSE_);
    return choose(compare(op, a, b, type), [&] { return yes; }, [&] { return no; });
  }
  int convert(int v, int from, int to) {
    if (from == to || !supported) return v;
    if (isWide(from) || isWide(to)) {
      if (isInt(to)) return width32(to, v);
      if (isWide(to) && (isWide(from) || isInt(from))) return v;
      return unsupported();
    }
    if (isInt(to) && isInt(from)) return width32(to, v);
    if (to == F16 || to == F32) {
      if (isInt(from)) v = unary(ir::FOFI, v);
      return to == F16 ? asHalf(v) : asFloat(v);
    }
    if (isInt(to) && isScalar(from)) {
      int64_t lo = to == I32 ? INT32_MIN : 0, hi = to == I32 ? INT32_MAX : UINT32_MAX;
      int min = integer(lo), max = integer(hi), zero = integer(0);
      int bottom = number((double)lo), top = number((double)(hi + 1));
      return choose(compare(O_EQ, v, v, F32), [&] {
        return choose(compare(O_GT, v, bottom, F32), [&] {
          return choose(compare(O_LT, v, top, F32), [&] { return unary(ir::INTOF, v); }, [&] { return max; });
        }, [&] { return min; });
      }, [&] { return zero; });
    }
    return unsupported();
  }

  int arithmetic(int op, int a, int b, int type, bool floored) {
    if (isInt(type) || isWide(type)) {
      bool sign = type == I32 || type == I64;
      int result;
      if (op == O_DIV || op == O_MOD) result = helper(H_WDIV, {a, b, integer(sign | ((op == O_MOD) << 1))});
      else {
        if (op == O_SHL || op == O_SHR) b = bits(O_BAND, b, integer(isWide(type) ? 63 : 31));
        result = bits(op, a, b, !sign && op == O_SHR);
      }
      return isWide(type) ? result : width32(type, result);
    }
    if (type == F16) return helper(H_BINOP, {a, b, integer(O_F16 | op)});
    if (op != O_MOD) return fp(op, a, b);
    if (!floored) return unsupported();
    int quotient = fp(O_DIV, a, b);
    return fp(O_SUB, a, fp(O_MUL, b, unary(ir::FFLOOR, quotient)));
  }

  int expression(int index) {
    if (!supported || --remaining < 0) return unsupported();
    const Node& n = unit.nodes[index];
    ir.line = n.line;
    if (n.ty != VOID && !scalar(n.ty)) return unsupported();
    auto child = [&](int at) { return expression(unit.kid(n, at)); };
    auto type = [&](int at) { return unit.nodes[unit.kid(n, at)].ty; };
    if (n.op == LIT || n.op == GVAR || unit.folds[index]) {
      uint64_t constant = cpuScalarConstant(unit, index);
      return isInt(n.ty) || isWide(n.ty) ? integer((int64_t)constant) : ir.konst(constant);
    }
    switch (n.op) {
      case LOCAL: return ir.read(frames.back().base + n.a);
      case CONV: return convert(child(0), type(0), n.ty);
      case NEG: {
        int a = child(0);
        if (isInt(n.ty) || isWide(n.ty)) return arithmetic(O_SUB, integer(0), a, n.ty, false);
        return unary(ir::FNEG, a);
      }
      case NOT: return unary(ir::NOT, child(0));
      case SELECT: return choose(test(child(0)), [&] { return child(1); }, [&] { return child(2); });
      case BIN: {
        int a = child(0);
        if (n.a == T_AND) return choose(test(a), [&] { return child(1); }, [&] { return ir.konst(FALSE_); });
        if (n.a == T_OR) return choose(test(a), [&] { return ir.konst(TRUE_); }, [&] { return child(1); });
        int b = child(1), op = operatorOf(n.a);
        if (op < 0) return unsupported();
        if (op >= O_EQ && op <= O_GE) return compareValue(op, a, b, type(0));
        return arithmetic(op, a, b, n.ty, n.b);
      }
      case CALL: {
        std::vector<int> args;
        for (int i = 0; i < n.nk; ++i) args.push_back(child(i));
        return call(n.a, args);
      }
      case BUILTIN:
        if (n.a == B_FLOOR) return unary(ir::FFLOOR, child(0));
        if (n.a == B_SQRT && n.ty == F16) return asHalf(asFloat(unary(ir::FSQRT, child(0))));
        if (n.a == B_SQRT && n.ty == F32) return asFloat(unary(ir::FSQRT, child(0)));
        return unsupported();
      default: return unsupported();
    }
  }

  void statement(int index) {
    if (!supported || !live() || --remaining < 0) { if (remaining < 0) supported = false; return; }
    const Node& n = unit.nodes[index];
    ir.line = n.line;
    auto child = [&](int at) { return unit.kid(n, at); };
    switch (n.op) {
      case BLOCK:
        for (int i = 0; i < n.nk; ++i) statement(child(i));
        return;
      case VAR:
        if (!scalar(n.ty)) { unsupported(); return; }
        ir.write(frames.back().base + n.a, expression(child(0)));
        return;
      case ASSIGN: {
        const Node& target = unit.nodes[child(0)];
        if (target.op != LOCAL || !scalar(target.ty)) { unsupported(); return; }
        ir.write(frames.back().base + target.a, expression(child(1)));
        return;
      }
      case RETURN: {
        int v = n.nk ? expression(child(0)) : ir.konst(NIL);
        ir.write(frames.back().result, v);
        frames.back().returns.push_back(ir.jumpFwd());
        return;
      }
      case IF: {
        std::vector<int> done;
        for (int i = 0; i + 1 < n.nk; i += 2) {
          int otherwise = test(expression(child(i)));
          statement(child(i + 1));
          if (live()) done.push_back(ir.jumpFwd());
          ir.label(std::array<int, 1>{otherwise});
        }
        if (n.b) statement(child(n.nk - 1));
        ir.label(done);
        return;
      }
      case FOR: case WHILE: {
        bool forLoop = n.op == FOR;
        int slot = frames.back().base + n.a, bound = 0;
        if (forLoop) {
          bound = expression(child(1));
          ir.write(slot, expression(child(0)));
        }
        int head = ir.label(std::array<int, 0>{}, false);
        int done = forLoop ? compare(O_LT, ir.read(slot), bound, n.ty) : test(expression(child(0)));
        loops.push_back({});
        statement(child(forLoop ? 2 : 1));
        Loop loop = std::move(loops.back());
        loops.pop_back();
        ir.label(loop.continues);
        if (live()) {
          if (forLoop) {
            int one = isInt(n.ty) ? integer(1) : number(1);
            ir.write(slot, arithmetic(O_ADD, ir.read(slot), one, n.ty, false));
          }
          ir.add({.op = ir::POLL});
          ir.jumpTo(head);
        }
        ir.seal(head);
        loop.breaks.push_back(done);
        ir.label(loop.breaks);
        return;
      }
      case BREAK: loops.back().breaks.push_back(ir.jumpFwd()); return;
      case CONTINUE: loops.back().continues.push_back(ir.jumpFwd()); return;
      case CALL: case BUILTIN: expression(index); return;
      default: unsupported(); return;
    }
  }
  int call(int id, const std::vector<int>& args) {
    const Fn& f = unit.fns[id];
    if (!supported || frames.size() >= 12 || (f.result != VOID && !scalar(f.result))) return unsupported();
    int base = variable;
    variable += (int)f.slots.size();
    int result = variable++;
    frames.push_back({base, result, {}});
    for (size_t i = 0; i < args.size(); ++i) ir.write(base + (int)i, args[i]);
    statement(f.body);
    if (live()) ir.write(result, ir.konst(NIL));
    ir.label(frames.back().returns);
    frames.pop_back();
    return ir.read(result);
  }

  bool build() {
    if (unit.fns.empty()) return false;
    const Fn& root = unit.fns.back();
    if (root.stage || root.types.size() > 8) return false;
    ir.line = root.line;
    std::vector<int> args;
    for (int t : root.types) {
      if (!scalar(t)) return false;
      int v = ir.param((int)args.size());
      if (isScalar(t) && !isInt(t)) {
        if (t == F32) v = asFloat(ir.add({.op = ir::NUMOF, .flags = 1, .a = v}));
        else v = ir.add({.op = ir::NUMOF, .flags = 1, .a = v});
      }
      args.push_back(v);
    }
    ir.npar = (int)args.size();
    int result = call((int)unit.fns.size() - 1, args);
    if (!supported) return false;
    if (isInt(root.result)) result = unary(ir::FOFI, result);
    if (isWide(root.result)) result = helper(H_WIDE, {result, integer(root.result == I64)});
    ir.add({.op = ir::RET, .a = result});
    return true;
  }
};
}  // namespace gpu
