// Lower a pure typed GPU unit into the regular optimizing IR.
// Returning false leaves the unit available to the existing GPU evaluator.
#pragma once
#include "gpu_ir.h"

namespace gpu {
enum class CpuDispatchMode { Range, Serial, Ordered };

struct CpuLowering {
  const Unit& unit;
  ir::Func ir;
  explicit CpuLowering(const Unit& u) : unit(u) { ir.entryPoll = false; }
  int variable = 1000;
  int remaining = 1600;
  bool supported = true;
  const char* fallback = nullptr;
  using Value = std::vector<int>;
  struct CallFrame {
    const Fn* fn;
    int base, result;
    std::vector<int> returns;
  };
  struct Loop {
    std::vector<int> breaks, continues;
  };
  std::vector<CallFrame> frames;
  std::vector<Loop> loops;
  struct Buffer {
    CpuDispatchBinding binding;
    int base, length;
    Value uniformValue;
    bool atInvocation = false;
    uint64_t prefix = 0;
    int boxed = -1;
    Value uniformBits;
  };
  std::vector<Buffer> buffers;
  bool readsResources = false, serialDispatch = false, coordinated = false, dispatching = false, fragmentEffects = false;
  bool rawResult = false;
  bool rawMap = false;
  bool pollLoops = true;
  int invocation = -1, orderedGlobalX = -1, subgroupLane = -1, clippedLength = -1;
  int meetingContext = -1, workgroupLane = -1;
  int resourceUnit = -1;
  int fragmentLane = -1, discardFlags = -1, derivativeContext = -1;
  int orderedScratch = -1, orderedLane = -1;
  int orderedReturn = -1, orderedStoreLeaves = 0, nextOrderedColumn = 0;
  int orderedFault = -1, nextFaultSite = 0, textureFaultSite = -1;
  int profileContext = -1, profileParent = -1, profileSites = 0;
  bool orderedCommitting = false;
  std::vector<uint8_t> rawFloatLocals;
  std::vector<Value> parameterBits;
  std::vector<int> orderedContinues, orderedFaultEdges;
  std::vector<int> nextLane;

  bool live() const {
    return ir.blocks[ir.cur].live && !ir.blocks[ir.cur].ended;
  }
  int unsupported(const char* reason = nullptr) {
    if (!fallback) fallback = reason;
    supported = false;
    return 0;
  }
  Value unsupportedValue(const char* reason = nullptr) { unsupported(reason); return {0}; }
  int width(int type) {
    if (isGroup(type)) return 1;  // resource bindings are resolved by group type
    if (isArray(type)) {
      const Array& a = unit.arrays[type - ARRAY];
      int n = width(a.elem);
      if (!a.n || !n || a.n > (uint32_t)(MAX_CPU_LEAVES / n)) return unsupported();
      return n * (int)a.n;
    }
    int n = 0;
    if (!cpuLeaves(unit, type, [&](int) { return ++n <= MAX_CPU_LEAVES; })) unsupported();
    return n;
  }
  int integer(int64_t bits) { return ir.add({.op = ir::CONST, .flags = 2, .k = bits}); }
  int number(double value) { return ir.konst(std::isnan(value) ? 0x7ff8000000000000ull : box(value)); }
  int unary(ir::Op op, int v) { return ir.add({.op = op, .a = v}); }
  int bits(int op, int a, int b, bool unsign = false) {
    return ir.add({.op = ir::IBIN, .sub = (uint8_t)op, .flags = uint8_t(unsign ? 2 : 0), .a = a, .b = b});
  }
  int width32(int type, int v) { return bits(type == I32 ? O_I32 : O_U32, v, v); }
  int asFloat(int v) { return ir.add({.op = ir::FROUND, .ty = ir::NUM, .a = v}); }
  int typedArgument(int raw, int type) {
    if (type != F32 && type != F16) return raw;
    int number = ir.add({.op = ir::NUMOF, .flags = 1, .a = raw});
    return type == F32 ? asFloat(number) : number;
  }
  int helper(Helper what, std::initializer_list<int> args) {
    return ir.add({.op = ir::HELPER, .sub = (uint8_t)what, .args = std::vector<int>(args)});
  }
  int fromFloatBits(int word) { return typedArgument(helper(H_GPUMATH, {word, -1, -1, integer(B_FROM_BITS)}), F32); }
  int asHalf(int v) { return helper(H_BINOP, {v, number(1), integer(O_F16 | O_MUL)}); }
  int fp(int op, int a, int b) {
    return asFloat(ir.add({.op = ir::FBIN, .ty = ir::NUM, .sub = (uint8_t)op, .a = a, .b = b}));
  }
  int slot(int id) const {
    const auto& frame = frames.back();
    return frame.base + frame.fn->frame[id];
  }
  int orderedLocalColumn(int id) const {
    const Fn& fn = *frames.back().fn;
    return orderedStoreLeaves + fn.frame[id] - fn.argWords;
  }
  int orderedIndex(int column) { return bits(O_ADD, orderedLane, integer(column * CPU_DISPATCH_LANES)); }
  void saveOrdered(int column, int value) {
    ir.add({.op = ir::SETELEM, .flags = 1, .a = orderedScratch, .b = orderedIndex(column), .args = {value}});
  }
  int loadOrdered(int column, int type) {
    int value = ir.add({.op = ir::ELEM, .flags = 1, .a = orderedScratch, .b = orderedIndex(column)});
    return typedArgument(value, type);
  }
  template <class Leaf>
  bool orderedLocalLeaves(int type, Leaf& leaf) {
    if (!isArray(type)) return cpuLeaves(unit, type, leaf);
    const Array& array = unit.arrays[type - ARRAY];
    for (uint32_t i = 0; i < array.n; ++i)
      if (!orderedLocalLeaves(array.elem, leaf)) return false;
    return true;
  }
  Value readOrderedLocal(int id, int type) {
    int column = orderedLocalColumn(id);
    Value out;
    auto load = [&](int leaf) { out.push_back(loadOrdered(column++, leaf)); return true; };
    if (!orderedLocalLeaves(type, load)) return unsupportedValue();
    return out;
  }
  void saveOrderedLocal(int id, const Value& value) {
    if (!supported) return;
    if (id < (int)frames.back().fn->types.size()) { unsupported(); return; }
    int column = orderedLocalColumn(id);
    for (int v : value) saveOrdered(column++, v);
  }
  void writeOrderedLocal(int id, int initializer) {
    if (!supported) return;
    const Fn& fn = *frames.back().fn;
    if (id < (int)fn.types.size()) { unsupported(); return; }
    saveOrderedLocal(id, rawFloatLocal(id) ? packedFloatValue(initializer) : expression(initializer));
  }
  Value read(int base, int n) {
    Value value;
    for (int i = 0; i < n; ++i) value.push_back(ir.read(base + i));
    return value;
  }
  void write(int base, const Value& value) {
    for (int i = 0; i < (int)value.size(); ++i) ir.write(base + i, value[i]);
  }
  int allocate(int n) {
    int base = variable;
    variable += n;
    return base;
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
      int mode = MATH_CONVERT | (from << 8) | (to << 16);
      int out = helper(H_GPUMATH, {v, -1, -1, integer(mode)});
      return to == F16 ? asHalf(out) : out;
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

  Value select(int other, int count, auto yes, auto no) {
    int result = allocate(count);
    write(result, yes());
    int done = ir.jumpFwd();
    ir.label(std::array<int, 1>{other});
    write(result, no());
    ir.label(std::array<int, 1>{done});
    return read(result, count);
  }
  int component(char c) {
    std::string_view xyzw = "xyzw", rgba = "rgba";
    size_t at = xyzw.find(c);
    return (int)(at == xyzw.npos ? rgba.find(c) : at);
  }
  int field(int type, int index) {
    int at = 0;
    for (int i = 0; i < index; ++i) at += width(unit.structs[type - STRUCT].fields[i].second);
    return at;
  }
  Value part(const Value& v, int offset, int count) {
    if (!supported) return {0};
    return Value(v.begin() + offset, v.begin() + offset + count);
  }
  Buffer* storage(const Node& n) {
    if (n.op != FIELD || !n.nk) return nullptr;
    int group = unit.nodes[unit.kid(n, 0)].ty;
    if (!isGroup(group)) return nullptr;
    for (Buffer& b : buffers)
      if (b.binding.group == group - GROUP && b.binding.field == n.a) return &b;
    return nullptr;
  }
  struct StoragePlace { Buffer* buffer = nullptr; int node = -1, offset = 0; };
  StoragePlace storagePlace(int target, std::vector<int>* subscripts = nullptr) {
    int offset = 0;
    for (;;) {
      const Node& n = unit.nodes[target];
      if (Buffer* b = storage(n)) return {b, target, offset};
      if (n.op != FIELD && n.op != SWIZZLE && n.op != INDEX) return {};
      int base = unit.kid(n, 0), type = unit.nodes[base].ty;
      if (n.op == FIELD && isStruct(type)) offset += cpuPackedFieldOffset(unit, type, n.a);
      else if (n.op == SWIZZLE && n.s.size() == 1 && isVec(type))
        offset += component(n.s[0]) * byteSize(unit, n.ty);
      else if (n.op == INDEX && isArray(type)) {
        if (Buffer* b = storage(unit.nodes[base])) return {b, target, offset};
        return {};
      } else if (n.op == INDEX && subscripts && (isVec(type) || isMat(type))) subscripts->push_back(target);
      else return {};
      target = base;
    }
  }
  int storageElement(const StoragePlace& p, bool writes) {
    if (unit.nodes[p.node].op == INDEX) return storageIndex(*p.buffer, p.node, writes);
    if (!p.buffer->binding.workgroupElements && !serialDispatch && orderedScratch < 0) return unsupported();
    return integer(0);
  }
  int storageLeaf(const StoragePlace& place) {
    const auto& leaves = place.buffer->binding.layout.leaves;
    for (size_t i = 0; i < leaves.size(); ++i) if (leaves[i].offset == place.offset) return (int)i;
    return unsupported();
  }
  void checkDispatchIndex(int place, int value, int length) {
    int bad = compare(O_LT, value, length, U64);
    int good = ir.jumpFwd();
    ir.label(std::array<int, 1>{bad});
    uint64_t function = frames.back().fn - unit.fns.data();
    meeting(CPU_SYNC_BOUNDS | function << 32 | (uint32_t)place, {value, length});
    ir.add({.op = ir::RET, .a = ir.konst(NIL)});
    ir.label(std::array<int, 1>{good});
  }
  int orderedFaultOrder() {
    if (orderedCommitting) return integer(0);
    int site = textureFaultSite >= 0 ? textureFaultSite : nextFaultSite++;
    return bits(O_BOR, integer(int64_t(site) * CPU_DISPATCH_LANES), orderedLane);
  }
  void stopOrderedLane() {
    if (orderedCommitting) ir.add({.op = ir::RET, .a = ir.konst(NIL)});
    else orderedFaultEdges.push_back(ir.jumpFwd());
  }
  void recordOrderedFault(int place, int value, int length, uint64_t kind = 0) {
    uint64_t function = frames.back().fn - unit.fns.data();
    int order = orderedFaultOrder();
    uint64_t mode = CPU_SYNC_ORDERED_BOUNDS | kind | function << 32 | (uint32_t)place;
    ir.add({.op = ir::COLLECT, .sub = H_GPUSYNC, .k = (int64_t)mode,
            .args = {orderedFault, value, length, order}});
    stopOrderedLane();
  }
  void checkOrderedIndex(int place, int value, int length) {
    int bad = compare(O_LT, value, length, U64);
    int good = ir.jumpFwd();
    ir.label(std::array<int, 1>{bad});
    recordOrderedFault(place, value, length);
    ir.label(std::array<int, 1>{good});
  }
  bool orderedMayDeferFault() const {
    if (orderedScratch < 0) return false;
    if (orderedCommitting) return true;
    // A helper that returns one expression has the same expression order in
    // the compiled phase and in the evaluator. Loops and early returns need
    // separate phases to rank failures across lanes.
    for (size_t i = 1; i < frames.size(); ++i)
      if (!singleReturn(*frames[i].fn)) return false;
    return true;
  }
  bool singleReturn(const Fn& fn) const {
    const Node& body = unit.nodes[fn.body];
    return body.nk == 1 && unit.nodes[unit.kid(body, 0)].op == RETURN;
  }
  int storageIndex(Buffer& buffer, int place, bool writes) {
    if (profileContext >= 0 && !orderedCommitting) {
      const Node& resource = unit.nodes[unit.kid(unit.nodes[place], 0)];
      profileExpression(unit.kid(resource, 0));
    }
    int subscript = unit.kid(unit.nodes[place], 1);
    int v = scalarExpression(subscript);
    if (!supported) return 0;
    if (invocation < 0) {
      if (writes) return unsupported();
      require(compare(O_LT, v, buffer.length, U64));
      return v;
    }
    if (buffer.binding.workgroupElements || serialDispatch) {
      checkDispatchIndex(place, v, buffer.length);
      return v;
    }
    if (orderedMayDeferFault()) {
      checkOrderedIndex(place, v, buffer.length);
      return v;
    }
    if (ir.R(v) == ir.R(orderedGlobalX >= 0 ? orderedGlobalX : invocation)) {
      buffer.atInvocation = true;
      return v;
    }
    if (orderedScratch >= 0) return unsupported();
    const auto& b = buffer.binding;
    if (writes || unit.groups[b.group].bindings[b.field].written) return unsupported();
    const Node& index = unit.nodes[subscript];
    uint64_t prefix = 0;
    if (index.op == LIT && index.ty == U32) prefix = (uint64_t)index.n + 1;
    if (index.op == BIN && index.a == '%' && index.ty == U32) {
      const Node& divisor = unit.nodes[unit.kid(index, 1)];
      if (divisor.op == LIT && divisor.ty == U32) prefix = std::max<uint64_t>(1, (uint64_t)divisor.n);
    }
    if (!prefix) return unsupported();
    buffer.prefix = std::max(buffer.prefix, prefix);
    return v;
  }
  int storageStart(const Buffer& buffer, int index) {
    int stride = buffer.binding.layout.stride / buffer.binding.layout.addressUnit();
    return stride == 1 ? index : bits(O_MUL, index, integer(stride));
  }
  int storageOffset(const Buffer& buffer, int start, int offset) {
    return offset ? bits(O_ADD, start, integer(offset / buffer.binding.layout.addressUnit())) : start;
  }
  StoragePlace scalarF32Storage(int target) {
    if (unit.nodes[target].ty != F32) return {};
    StoragePlace place = storagePlace(target);
    Buffer* buffer = place.buffer;
    if (!buffer || buffer->binding.uniform) return {};
    if (unit.nodes[place.node].op == INDEX || serialDispatch || orderedScratch >= 0 ||
        buffer->binding.workgroupElements || buffer->boxed >= 0)
      return place;
    return {};
  }
  static uint8_t storageType(int type) { return type == F32 ? 'f' : type == I32 ? 'i' : 'u'; }
  int meeting(uint64_t mode, std::vector<int> args = {}) {
    args.insert(args.begin(), {meetingContext, workgroupLane});
    return ir.add({.op = ir::COLLECT, .sub = H_GPUSYNC, .k = (int64_t)mode, .args = std::move(args)});
  }
  int loadStorage(const Buffer& buffer, int type, int at) {
    int value;
    if (type == F16) value = typedArgument(helper(H_GPUMATH, {buffer.base, at, -1, integer(MATH_LOAD_HALF)}), F16);
    else {
      if (buffer.binding.layout.hasHalf) at = bits(O_SHR, at, integer(2), true);
      uint8_t et = storageType(type);
      auto word = [&](int index) {
        int v = ir.add({.op = ir::ELEM, .ty = ir::NUM, .sub = et, .flags = 1, .a = buffer.base, .b = index});
        return et == 'f' ? v : unary(ir::INTOF, v);
      };
      value = word(at);
      if (isWide(type)) {
        int hi = word(bits(O_ADD, at, integer(1)));
        value = bits(O_BOR, value, bits(O_SHL, hi, integer(32)));
      }
    }
    if (!coordinated) return value;
    return typedArgument(meeting(CPU_SYNC_READ, {value}), type);
  }
  void storeStorage(const Buffer& buffer, int type, int at, int value) {
    int muted = !coordinated && !fragmentEffects ? -1 : canStore();
    if (type == F16) helper(H_GPUMATH, {buffer.base, at, value, integer(MATH_STORE_HALF)});
    else {
      if (buffer.binding.layout.hasHalf) at = bits(O_SHR, at, integer(2), true);
      auto word = [&](int index, int v) {
        ir.add({.op = ir::SETELEM, .sub = storageType(type), .flags = 1,
                .a = buffer.base, .b = index, .args = {v}});
      };
      word(at, value);
      if (isWide(type)) word(bits(O_ADD, at, integer(1)), bits(O_SHR, value, integer(32), true));
    }
    if (muted >= 0) ir.label(std::array<int, 1>{muted});
  }
  int canStore() { return ir.branch({.sub = ir::C_NEBITS, .a = meeting(CPU_SYNC_WRITE), .k = 0}); }
  Value synchronize(const Node& n, int node) {
    Value args;
    for (int i = 0; i < n.nk; ++i) {
      Value value = expression(unit.kid(n, i));
      args.insert(args.end(), value.begin(), value.end());
    }
    if (!supported) return {0};
    int result = meeting((uint32_t)node, std::move(args));
    nextLane.push_back(ir.branch({.sub = ir::C_NEBITS, .a = result, .k = (int64_t)ABSENT}));
    Value out;
    cpuLeaves(unit, n.ty, [&](int type) {
      int v = ir.add({.op = ir::ELEM, .flags = 1, .a = result, .b = integer((int)out.size())});
      out.push_back(typedArgument(v, type));
      return true;
    });
    return out;
  }
  Value soloSubgroup(const Node& n) {
    if (n.b == S_ELECT) return {ir.konst(TRUE_)};
    Value args;
    for (int i = 0; i < n.nk; ++i) {
      Value value = expression(unit.kid(n, i));
      args.insert(args.end(), value.begin(), value.end());
    }
    if (!supported) return {0};
    uint64_t mode = CPU_SYNC_SOLO | (uint64_t)n.nk << 16 | n.ty << 8 | n.b;
    int result = ir.add({.op = ir::COLLECT, .sub = H_GPUSYNC, .k = (int64_t)mode, .args = std::move(args)});
    Value out;
    cpuLeaves(unit, n.ty, [&](int type) {
      int v = ir.add({.op = ir::ELEM, .flags = 1, .a = result, .b = integer((int)out.size())});
      out.push_back(typedArgument(v, type));
      return true;
    });
    return out;
  }
  Value atomic(const Node& n) {
    int target = unit.kid(n, 0);
    const Node& place = unit.nodes[target];
    if (invocation < 0 || !isAtomic(place.ty)) return unsupportedValue();
    StoragePlace path = storagePlace(target);
    Buffer* resource = path.buffer;
    if (!resource) return unsupportedValue();
    int a = n.nk > 1 ? scalarExpression(unit.kid(n, 1)) : -1;
    int b = n.nk > 2 ? scalarExpression(unit.kid(n, 2)) : -1;
    int element = storageElement(path, true);
    if (!supported) return {0};
    int type = atomicOf(place.ty);
    int leaf = path.node == target ? -1 : storageLeaf(path);
    auto write = [&](int value) {
      writeStorage(*resource, element, path.node, {value}, false, leaf);
    };
    if (n.b == A_STORE) {
      if (leaf < 0 && resource->boxed >= 0) readStorage(*resource, element, path.node);
      write(a);
      return {};
    }
    int old = readStorage(*resource, element, path.node, false, leaf).front();
    int next = a, exchanged = -1;
    switch (n.b) {
      case A_LOAD: return {old};
      case A_EXCHANGE: break;
      case A_ADD: next = arithmetic(O_ADD, old, a, type, false); break;
      case A_SUB: next = arithmetic(O_SUB, old, a, type, false); break;
      case A_AND: next = bits(O_BAND, old, a); break;
      case A_OR: next = bits(O_BOR, old, a); break;
      case A_XOR: next = bits(O_BXOR, old, a); break;
      case A_MAX: case A_MIN:
        next = choose(compare(n.b == A_MAX ? O_GT : O_LT, a, old, type), [&] { return a; }, [&] { return old; });
        break;
      case A_COMPARE_EXCHANGE:
        exchanged = compareValue(O_EQ, old, a, type);
        next = choose(test(exchanged), [&] { return b; }, [&] { return old; });
        break;
      default: return unsupportedValue();
    }
    // Only independent or workgroup-private storage can run on multiple workers.
    write(next);
    if (n.ty == VOID) return {};
    return exchanged < 0 ? Value{old} : Value{old, exchanged};
  }
  Value floatParts(int pointer, int count, bool raw = false) {
    Value values;
    for (int i = 0; i < count; ++i) {
      int part = ir.add({.op = ir::ELEM, .flags = 1, .a = pointer, .b = integer(i)});
      values.push_back(raw ? part : typedArgument(part, F32));
    }
    return values;
  }
  int storageValue(const Buffer& resource, int index, int site, const Value* write, bool rawF32, int leaf) {
    Value args{resourceUnit, resource.base, index};
    uint64_t mode = (uint32_t)resource.binding.element;
    if (unit.nodes[site].op == INDEX) mode |= CPU_VALUE_INDEXED;
    if (rawF32) mode |= CPU_VALUE_F32_BITS;
    if (serialDispatch || (orderedScratch >= 0 && write)) {
      args.push_back(coordinated || fragmentEffects ? meetingContext : integer(0));
      args.push_back(coordinated || fragmentEffects ? workgroupLane : integer(0));
      mode |= ((uint64_t)site + 1) << CPU_VALUE_SITE_SHIFT;
    }
    if (leaf >= 0) {
      mode |= CPU_VALUE_FIELD;
      args.resize(5, index);
      args.push_back(integer(leaf));
    }
    if (write) {
      mode |= CPU_VALUE_WRITE;
      args.insert(args.end(), write->begin(), write->end());
    } else args.resize(std::max(args.size(), resource.binding.layout.leaves.size()), index);
    return ir.add({.op = ir::COLLECT, .sub = H_GPUVALUE, .k = (int64_t)mode, .args = std::move(args)});
  }
  Value readPackedLeaves(const Buffer& resource, int index, int first, int count, bool rawF32) {
    const auto& leaves = resource.binding.layout.leaves;
    if (!supported || first + count > (int)leaves.size()) return unsupportedValue();
    int start = storageStart(resource, index);
    Value out;
    for (int i = first; i < first + count; ++i) {
      const auto& part = leaves[i];
      int type = rawF32 && part.type == F32 ? U32 : part.type;
      out.push_back(loadStorage(resource, type, storageOffset(resource, start, part.offset)));
    }
    return out;
  }
  bool uniformWords(const Buffer& resource) const {
    return dispatching && resource.binding.uniform && resource.binding.layout.stride;
  }
  Value readUniform(const Buffer& resource, int first, int count, bool rawF32 = false) {
    if (!supported) return {0};
    auto snapshot = [&] {
      return part(rawF32 ? resource.uniformBits : resource.uniformValue, first, count);
    };
    if (orderedScratch < 0 || !uniformWords(resource)) return snapshot();
    return select(compare(O_NE, resource.base, integer(0), U64), count,
                  [&] { return readPackedLeaves(resource, integer(0), first, count, rawF32); }, snapshot);
  }
  Value readStorage(const Buffer& resource, int index, int site, bool rawF32 = false, int leaf = -1) {
    const auto& leaves = resource.binding.layout.leaves;
    int first = std::max(0, leaf), count = leaf < 0 ? (int)leaves.size() : 1;
    auto packed = [&] { return readPackedLeaves(resource, index, first, count, rawF32); };
    if (resource.boxed < 0) return packed();
    return select(compare(O_EQ, resource.boxed, integer(0), U32), count, packed, [&] {
      int result = storageValue(resource, index, site, nullptr, rawF32, leaf);
      if (!serialDispatch) {
        int bad = ir.branch({.sub = ir::C_NEBITS, .a = result, .k = (int64_t)ABSENT});
        if (orderedScratch >= 0) {
          int good = ir.jumpFwd();
          ir.label(std::array<int, 1>{bad});
          recordOrderedFault(site, resource.base, index, CPU_SYNC_ORDERED_TYPE);
          ir.label(std::array<int, 1>{good});
        } else require(bad);
      }
      Value out;
      for (int i = 0; i < count; ++i) {
        int v = ir.add({.op = ir::ELEM, .flags = 1, .a = result, .b = integer(i)});
        out.push_back(typedArgument(v, rawF32 ? U32 : leaves[first + i].type));
      }
      return out;
    });
  }
  void writeStorage(const Buffer& resource, int index, int site, const Value& value, bool rawF32 = false, int leaf = -1) {
    const auto& leaves = resource.binding.layout.leaves;
    int first = std::max(0, leaf), count = leaf < 0 ? (int)leaves.size() : 1;
    if (count != (int)value.size()) { unsupported(); return; }
    auto packed = [&] {
      int start = storageStart(resource, index);
      for (int i = 0; i < count; ++i) {
        const auto& part = leaves[first + i];
        storeStorage(resource, rawF32 ? U32 : part.type, storageOffset(resource, start, part.offset), value[i]);
      }
    };
    if (resource.boxed < 0) return packed();
    int boxed = compare(O_EQ, resource.boxed, integer(0), U32);
    packed();
    int done = ir.jumpFwd();
    ir.label(std::array<int, 1>{boxed});
    storageValue(resource, index, site, &value, rawF32, leaf);
    ir.label(std::array<int, 1>{done});
  }
  Value derivative(int node, const Value& input, int count) {
    if (dispatching) return unsupportedValue();
    if (derivativeContext < 0) return Value(count, number(0));
    std::vector<int> args{derivativeContext, fragmentLane};
    args.insert(args.end(), input.begin(), input.end());
    uint64_t mode = (uint32_t)node | (uint64_t(input.size()) << 32) | (uint64_t(count) << 40);
    int result = ir.add({.op = ir::COLLECT, .sub = H_GPUDERIV, .k = (int64_t)mode, .args = std::move(args)});
    nextLane.push_back(ir.branch({.sub = ir::C_NEBITS, .a = result, .k = (int64_t)ABSENT}));
    return floatParts(result, count);
  }
  Value readTexture(const Node& n, int node, bool raw = false) {
    const Node& source = unit.nodes[unit.kid(n, 0)];
    const Buffer* resource = storage(source.op == INDEX ? unit.nodes[unit.kid(source, 0)] : source);
    if (!resource) return unsupportedValue();
    int image = resource->base, slot = -1;
    bool ordered = orderedScratch >= 0, strict = serialDispatch || ordered;
    if (ordered && !orderedMayDeferFault()) return unsupportedValue();
    uint64_t mode = n.a | (n.b << 8) | ((source.ty == UTEXTURE) << 16);
    if (raw) mode |= TEXTURE_FLOAT_BITS;
    if (source.op == INDEX ? resource->binding.element != TEXTURES :
        resource->binding.element != TEXTURE && resource->binding.element != UTEXTURE) return unsupportedValue();
    // The evaluator runs a texture operation, including its arguments, one lane at a time.
    int parentFaultSite = textureFaultSite;
    if (ordered && !orderedCommitting && textureFaultSite < 0) textureFaultSite = nextFaultSite++;
    if (source.op == INDEX) {
      slot = scalarExpression(unit.kid(source, 1));
      image = ir.add({.op = ir::COLLECT, .sub = H_GPUTEX, .k = TEXTURE_LOOKUP, .args = {image, slot}});
      if (!strict) require(ir.branch({.sub = ir::C_NEBITS, .a = image, .k = (int64_t)ABSENT}));
      mode |= TEXTURE_TABLE_SLOT;
    }
    std::vector<int> args{image};
    if (n.a == B_TSAMPLE_LEVEL || n.a == B_TSAMPLE_GRAD || implicitLod(n.a)) {
      const Buffer* sampler = storage(unit.nodes[unit.kid(n, 1)]);
      if (!sampler || sampler->binding.element != SAMPLER) return unsupportedValue();
      args.push_back(sampler->base);
      Value uv = expression(unit.kid(n, 2));
      args.insert(args.end(), uv.begin(), uv.end());
      if (implicitLod(n.a) && derivativeContext >= 0) {
        Value slopes = derivative(node, uv, 4);
        args.insert(args.end(), slopes.begin(), slopes.end());
        mode |= QUAD_GRADIENT;
      }
      for (int i = 3; i < n.nk; ++i) {
        Value parts = expression(unit.kid(n, i));
        args.insert(args.end(), parts.begin(), parts.end());
      }
    } else for (int i = 1; i < n.nk; ++i) args.push_back(scalarExpression(unit.kid(n, i)));
    if (strict) {
      args.resize(TEXTURE_INDEX_SLOT + 1, integer(0));
      args[TEXTURE_CONTEXT_SLOT] = resourceUnit;
      args[TEXTURE_FN_SLOT] = integer(frames.back().fn - unit.fns.data());
      if (slot >= 0) args[TEXTURE_INDEX_SLOT] = slot;
      mode |= ((uint64_t)node + 1) << 32;
    }
    if (ordered) {
      mode |= TEXTURE_ORDERED;
      args.push_back(orderedFault);
      args.push_back(orderedFaultOrder());
      textureFaultSite = parentFaultSite;
    }
    if (!supported) return {0};
    int result = ir.add({.op = ir::COLLECT, .sub = H_GPUTEX, .k = (int64_t)mode, .args = std::move(args)});
    if (ordered) {
      int bad = ir.branch({.sub = ir::C_NEBITS, .a = result, .k = (int64_t)ABSENT});
      int clean = ir.jumpFwd();
      ir.label(std::array<int, 1>{bad});
      stopOrderedLane();
      ir.label(std::array<int, 1>{clean});
    } else if (!strict) require(ir.branch({.sub = ir::C_NEBITS, .a = result, .k = (int64_t)ABSENT}));
    return n.ty == V4 ? floatParts(result, 4, raw) : Value{result};
  }
  int scalarExpression(int index) { return expression(index).front(); }
  bool constantFloat(int index) const {
    const Node& n = unit.nodes[index];
    return n.ty == F32 && (n.op == LIT || n.op == GVAR || unit.folds[index]);
  }
  bool integerToFloat(const Node& n) const {
    if (n.op != CONV || n.ty != F32) return false;
    int from = unit.nodes[unit.kid(n, 0)].ty;
    return isInt(from) || isWide(from);
  }
  bool hasFloatLeaves(int type) const {
    bool hasFloat = false;
    return cpuLeaves(unit, type, [&](int leaf) { hasFloat |= leaf == F32; return true; }) && hasFloat;
  }
  bool rawFloatLocal(int id) const {
    return frames.size() <= 1 && (size_t)id < rawFloatLocals.size() && rawFloatLocals[id];
  }
  bool hasParameterBits(int id) const {
    return frames.size() <= 1 && (size_t)id < parameterBits.size() && !parameterBits[id].empty();
  }
  Value readRawFloatLocal(int id, int type) {
    if (hasParameterBits(id)) return parameterBits[id];
    if (orderedLane < 0 || id < (int)frames.back().fn->types.size()) return read(slot(id), width(type));
    int column = orderedLocalColumn(id);
    Value out;
    cpuLeaves(unit, type, [&](int leaf) { out.push_back(loadOrdered(column++, leaf == F32 ? U32 : leaf)); return true; });
    return out;
  }
  bool packedProjection(const Node& n) const {
    if (n.op == SWIZZLE) return true;
    if (n.op != FIELD && n.op != INDEX) return false;
    int base = unit.nodes[unit.kid(n, 0)].ty;
    return n.op == FIELD ? isStruct(base) : isVec(base) || isMat(base);
  }
  bool packedConstructor(const Node& n) const {
    return n.op == STRUCT_ || (n.op == BUILTIN && (n.a == B_VEC || n.a == B_MAT));
  }
  bool packedTexture(const Node& n) const {
    return n.ty == V4 && n.op == BUILTIN && isTextureOp(n.a);
  }
  bool orderedPackedRead(const StoragePlace& place) const {
    return orderedScratch >= 0 && place.buffer && !place.buffer->binding.uniform && !place.buffer->binding.layout.hasAtomic;
  }
  bool canReadPackedFloat(int index) {
    const Node& n = unit.nodes[index];
    if (n.ty == F32) return canReadFloatBits(index, true);
    if (!hasFloatLeaves(n.ty)) return true;
    if (n.op == LOCAL) return rawFloatLocal(n.a) || hasParameterBits(n.a);
    if (n.op == SELECT) return canReadPackedFloat(unit.kid(n, 1)) && canReadPackedFloat(unit.kid(n, 2));
    if (packedTexture(n)) return true;
    StoragePlace place = storagePlace(index);
    if (place.buffer && (uniformWords(*place.buffer) || orderedPackedRead(place))) return true;
    if (packedProjection(n)) return canReadPackedFloat(unit.kid(n, 0));
    if (!packedConstructor(n)) return false;
    for (int i = 0; i < n.nk; ++i)
      if (!canReadPackedFloat(unit.kid(n, i))) return false;
    return true;
  }
  // Lower bit-preserving operations in integer registers. Widening a signaling NaN to f64 would quiet it.
  bool canReadFloatBits(int index, bool observed = false) {
    const Node& n = unit.nodes[index];
    if (n.ty != F32) return false;
    if (constantFloat(index)) return observed;
    if (n.op == LOCAL) return rawFloatLocal(n.a) || hasParameterBits(n.a);
    if (n.op == BUILTIN) {
      if (n.a == B_FROM_BITS) return true;
      if (!observed || !isMath(n.a)) return false;
      for (int i = 0; i < n.nk; ++i)
        if (!canReadFloatBits(unit.kid(n, i), true)) return false;
      return true;
    }
    if (observed && integerToFloat(n)) return true;
    if (n.op == NEG) return canReadFloatBits(unit.kid(n, 0), observed);
    if (n.op == SELECT) return canReadFloatBits(unit.kid(n, 1), observed) && canReadFloatBits(unit.kid(n, 2), observed);
    if (observed && n.op == BIN) {
      int left = unit.kid(n, 0), right = unit.kid(n, 1), op = operatorOf(n.a);
      return op >= O_ADD && op <= O_MOD && canReadFloatBits(left, true) && canReadFloatBits(right, true);
    }
    StoragePlace place = storagePlace(index);
    if (place.buffer && uniformWords(*place.buffer)) return true;
    return scalarF32Storage(index).buffer || (packedProjection(n) && canReadPackedFloat(unit.kid(n, 0)));
  }
  int readFloatBits(int index) {
    if (!supported || --remaining < 0) return unsupported();
    int outer = profileParent;
    if (profileContext >= 0 && !orderedCommitting) profileParent = profileExpression(index);
    int result = evaluateFloatBits(index);
    profileParent = outer;
    return result;
  }
  int evaluateFloatBits(int index) {
    const Node& n = unit.nodes[index];
    ir.line = n.line;
    if (constantFloat(index))
      return integer(std::bit_cast<uint32_t>((float)std::bit_cast<double>(cpuScalarConstant(unit, index))));
    if (n.op == LOCAL) return readRawFloatLocal(n.a, F32).front();
    if (n.op == BUILTIN) {
      int operand = unit.kid(n, 0);
      if (n.a == B_FROM_BITS) return scalarExpression(operand);
      int a = readFloatBits(operand);
      int b = n.nk > 1 ? readFloatBits(unit.kid(n, 1)) : integer(0);
      int c = n.nk > 2 ? readFloatBits(unit.kid(n, 2)) : integer(0);
      return helper(H_GPUMATH, {a, b, c, integer(MATH_F32_BUILTIN_BITS | n.a)});
    }
    if (n.op == CONV) {
      // An integer conversion cannot produce a NaN. The rounded number can
      // pass through the ordinary float representation before its bitcast.
      int value = evaluate(index).front();
      return helper(H_GPUMATH, {value, -1, -1, integer(B_BITS)});
    }
    if (n.op == NEG) return bits(O_BXOR, readFloatBits(unit.kid(n, 0)), integer(0x80000000));
    if (n.op == BIN) {
      int left = readFloatBits(unit.kid(n, 0)), right = readFloatBits(unit.kid(n, 1));
      return helper(H_GPUMATH, {left, right, integer(n.b), integer(MATH_F32_BITS | n.a)});
    }
    if (n.op == SELECT) {
      int other = test(scalarExpression(unit.kid(n, 0)));
      return choose(other, [&] { return readFloatBits(unit.kid(n, 1)); },
                           [&] { return readFloatBits(unit.kid(n, 2)); });
    }
    StoragePlace place = storagePlace(index);
    if (place.buffer && uniformWords(*place.buffer)) return readUniform(*place.buffer, storageLeaf(place), 1, true).front();
    place = scalarF32Storage(index);
    if (!place.buffer) return projectPackedFloat(index, 1).front();
    int element = unit.nodes[place.node].op == INDEX ? storageIndex(*place.buffer, place.node, false) : integer(0);
    if (!supported) return 0;
    int leaf = place.node == index ? -1 : storageLeaf(place);
    return readStorage(*place.buffer, element, place.node, true, leaf).front();
  }
  bool prepareFloatLocals(const Fn& root) {
    rawFloatLocals.resize(root.slots.size());
    for (size_t i = rawResult ? 0 : root.types.size(); i < root.slots.size(); ++i)
      rawFloatLocals[i] = hasFloatLeaves(root.slots[i].ty);
    std::vector<std::pair<int, int>> writes;
    std::vector<int> todo{root.body};
    while (!todo.empty()) {
      const Node& n = unit.nodes[todo.back()];
      todo.pop_back();
      if (n.op == VAR && rawFloatLocals[n.a]) writes.push_back({n.a, unit.kid(n, 0)});
      if (n.op == FOR) rawFloatLocals[n.a] = false;  // Its increment is emitted by the loop.
      if (n.op == ASSIGN) {
        const Node* target = &unit.nodes[unit.kid(n, 0)];
        if (target->op == LOCAL) writes.push_back({target->a, unit.kid(n, 1)});
        else if (!storageTarget(unit.kid(n, 0))) {
          while (packedProjection(*target)) target = &unit.nodes[unit.kid(*target, 0)];
          if (target->op == LOCAL) rawFloatLocals[target->a] = false;
        }
      }
      for (int i = 0; i < n.nk; ++i) todo.push_back(unit.kid(n, i));
    }
    // Keep raw words only for locals whose every assignment preserves them.
    // A loop may refer to its own slot or another slot assigned later.
    for (bool changed = true; changed;) {
      changed = false;
      for (auto [slot, rhs] : writes) if (rawFloatLocals[slot] && !canReadPackedFloat(rhs))
        rawFloatLocals[slot] = false, changed = true;
    }
    // The raw entry's parameters must agree with its ABI even if a shader writes to one.
    if (rawResult) for (size_t i = 0; i < root.types.size(); ++i)
      if (hasFloatLeaves(root.types[i]) && !rawFloatLocals[i]) return false;
    return true;
  }
  Value projectPackedFloat(int index, int count) {
    const Node& n = unit.nodes[index];
    int base = unit.kid(n, 0);
    Value in = packedFloatValue(base);
    if (!supported) return {0};
    if (n.op == FIELD) return part(in, field(unit.nodes[base].ty, n.a), count);
    if (n.op == INDEX) {
      int subscript = scalarExpression(unit.kid(n, 1));
      if (!supported) return {0};
      return indexed(in, subscript, (int)in.size() / count, count, index);
    }
    Value out;
    for (char c : n.s) out.push_back(in[component(c)]);
    return out;
  }
  // Stage f32 leaves as words. Widening them for an ordinary value operation
  // would change signaling NaNs before a byte-backed aggregate store.
  Value packedFloatValue(int index) {
    const Node& n = unit.nodes[index];
    bool hasFloat = false;
    if (!cpuLeaves(unit, n.ty, [&](int type) { hasFloat |= type == F32; return true; })) return unsupportedValue();
    if (!hasFloat) return expression(index);
    if (n.ty == F32) {
      if (!canReadFloatBits(index, true)) return unsupportedValue();
      return {readFloatBits(index)};
    }
    if (!supported || --remaining < 0) return unsupportedValue();
    int count = width(n.ty);
    if (!supported) return {0};
    auto child = [&](int i) { return packedFloatValue(unit.kid(n, i)); };
    if (n.op == LOCAL && (rawFloatLocal(n.a) || hasParameterBits(n.a))) return readRawFloatLocal(n.a, n.ty);
    if (packedTexture(n)) return readTexture(n, index, true);
    if (n.op == SELECT) {
      int other = test(scalarExpression(unit.kid(n, 0)));
      return select(other, count, [&] { return child(1); }, [&] { return child(2); });
    }
    StoragePlace place = storagePlace(index);
    if (place.buffer && uniformWords(*place.buffer)) return readUniform(*place.buffer, storageLeaf(place), count, true);
    if (orderedPackedRead(place)) {
      int first = storageLeaf(place), element = storageElement(place, false);
      return readPackedLeaves(*place.buffer, element, first, count, true);
    }
    if (packedProjection(n)) return projectPackedFloat(index, count);
    if (!packedConstructor(n)) return unsupportedValue();
    Value out;
    for (int i = 0; i < n.nk && supported; ++i) {
      Value v = child(i);
      out.insert(out.end(), v.begin(), v.end());
    }
    if (n.op == BUILTIN && out.size() == 1) out.resize(count, out.front());
    return out;
  }
  void require(int bad) {
    int done = ir.jumpFwd();
    ir.label(std::array<int, 1>{bad});
    ir.add({.op = ir::RET, .a = ir.konst(ABSENT)});
    ir.label(std::array<int, 1>{done});
  }
  int indexOf(int width, int v, int place) {
    int length = integer(width);
    if (serialDispatch) checkDispatchIndex(place, v, length);
    else if (orderedMayDeferFault()) {
      const Node& base = unit.nodes[unit.kid(unit.nodes[place], 0)];
      if (base.ty == TABLE || (isArray(base.ty) && base.op != LOCAL)) return unsupported();
      checkOrderedIndex(place, v, length);
    } else if (invocation >= 0) return unsupported();
    else require(compare(O_LT, v, length, U64));
    return v;
  }
  Value indexed(const Value& v, int i, int count, int stride, int place) {
    i = indexOf(count, i, place);
    auto get = [&](auto&& self, int at) -> Value {
      if (at + 1 == count) return part(v, at * stride, stride);
      return select(compare(O_EQ, i, integer(at), U32), stride,
                    [&] { return part(v, at * stride, stride); }, [&] { return self(self, at + 1); });
    };
    return get(get, 0);
  }
  Value tableIndex(int index) {
    std::vector<int> subscripts;
    const Node* n = &unit.nodes[index];
    while (n->op == INDEX) {
      subscripts.push_back((int)(n - unit.nodes.data()));
      n = &unit.nodes[unit.kid(*n, 0)];
    }
    if (n->op != GVAR) return unsupportedValue();
    const Table& table = unit.tables[n->a];
    int count = (int)table.vals.size();
    if (!count || subscripts.size() != table.dims.size()) return unsupportedValue();
    int flat = integer(0);
    for (size_t i = 0; i < subscripts.size(); ++i) {
      int dim = (int)table.dims[i];
      int place = subscripts[subscripts.size() - 1 - i];
      int sub = indexOf(dim, scalarExpression(unit.kid(unit.nodes[place], 1)), place);
      flat = bits(O_ADD, bits(O_MUL, flat, integer(dim)), sub);
    }
    if (!supported) return {0};
    if (count > CPU_INLINE_TABLE_SIZE) {
      int v = helper(H_GPUMATH, {resourceUnit, integer(n->a), flat, integer(MATH_TABLE)});
      return {typedArgument(v, table.elem)};
    }
    if ((remaining -= count) < 0) return unsupportedValue("its inlined body exceeds the CPU compiler's size limit");
    Value values;
    for (int i = 0; i < count; ++i) {
      uint64_t k = cpuTableConstant(table, i);
      values.push_back(isInt(table.elem) ? integer((int64_t)k) : ir.konst(k));
    }
    return indexed(values, flat, count, 1, index);
  }
  int dot(const Value& a, const Value& b, int start, int step, int offset, int count) {
    int sum = fp(O_MUL, a[start], b[offset]);
    for (int i = 1; i < count; ++i) sum = fp(O_ADD, sum, fp(O_MUL, a[start + i * step], b[offset + i]));
    return sum;
  }
  Value product(const Value& a, const Value& b, int left, int right) {
    bool lm = isMat(left), rm = isMat(right);
    int count = size(lm ? left : right);
    Value out;
    if (a.size() == 1 || b.size() == 1) {
      for (int i = 0; i < count * count; ++i)
        out.push_back(fp(O_MUL, a[lm ? i : 0], b[rm ? i : 0]));
    } else {
      for (int col = 0; col < (lm && rm ? count : 1); ++col)
        for (int row = 0; row < count; ++row)
          out.push_back(dot(a, b, lm ? row : 0, lm ? count : 1, rm ? (lm ? col : row) * count : 0, count));
    }
    return out;
  }
  int sqrt(int v) { return asFloat(unary(ir::FSQRT, v)); }
  Value method(const Node& n, Value a, const Value& b) {
    int count = (int)a.size();
    if (n.s == "dot") return {dot(a, b, 0, 1, 0, count)};
    if (n.s == "distance")
      for (int i = 0; i < count; ++i) a[i] = fp(O_SUB, a[i], b[i]);
    if (n.s == "length" || n.s == "distance") return {sqrt(dot(a, a, 0, 1, 0, count))};
    if (n.s == "normalize") {
      int length = sqrt(dot(a, a, 0, 1, 0, count));
      for (int& c : a) c = fp(O_DIV, c, length);
      return a;
    }
    if (n.s != "cross" || count != 3) return unsupportedValue();
    Value out;
    for (int i = 0; i < 3; ++i) {
      int j = (i + 1) % 3, k = (i + 2) % 3;
      out.push_back(fp(O_SUB, fp(O_MUL, a[j], b[k]), fp(O_MUL, a[k], b[j])));
    }
    return out;
  }
  int profileExpression(int node) {
    int site = profileSites++;
    ir.add({.op = ir::COLLECT, .sub = H_GPUSYNC, .k = (int64_t)(CPU_PROFILE_NODE | (uint32_t)node),
            .args = {profileContext, orderedLane, integer(site), integer(profileParent)}});
    return site;
  }
  void profileLoop(int node, int active, CpuProfileLoop step) {
    if (profileContext >= 0) ir.add({.op = ir::COLLECT, .sub = H_GPUSYNC, .k = (int64_t)(CPU_PROFILE_LOOP | (uint32_t)node),
                                    .args = {profileContext, active, integer((int)step)}});
  }

  Value expression(int index) {
    if (!supported) return {0};
    if (--remaining < 0) return unsupportedValue("its inlined body exceeds the CPU compiler's size limit");
    const Node& n = unit.nodes[index];
    int outer = profileParent;
    if (profileContext >= 0 && !orderedCommitting) profileParent = profileExpression(index);
    Value out = evaluate(index);
    profileParent = outer;
    if (supported && isHalf(n.ty) && n.op == METHOD)
      for (int& v : out) v = asHalf(v);
    return out;
  }
  Value math(const Node& n, int count) {
    std::array<Value, 3> args;
    for (int i = 0; i < n.nk; ++i) args[i] = expression(unit.kid(n, i));
    if (!supported) return {0};
    int zero = number(0), key = integer(n.a | (n.ty == I32 ? MATH_I32 : 0));
    auto get = [&](int i, int c) {
      return i >= n.nk ? zero : args[i][args[i].size() == 1 ? 0 : c];
    };
    Value out;
    for (int i = 0; i < count; ++i) {
      int v = helper(H_GPUMATH, {get(0, i), get(1, i), get(2, i), key});
      if (isHalf(n.ty)) v = asHalf(v);
      out.push_back(v);
    }
    return out;
  }
  Value evaluate(int index) {
    const Node& n = unit.nodes[index];
    ir.line = n.line;
    int count = width(n.ty);
    if (!supported) return {0};
    if ((remaining -= count / 4) < 0) return unsupportedValue();
    auto child = [&](int at) { return expression(unit.kid(n, at)); };
    auto one = [&](int at) { return scalarExpression(unit.kid(n, at)); };
    auto type = [&](int at) { return unit.nodes[unit.kid(n, at)].ty; };
    if (n.op == LIT || n.op == GVAR || unit.folds[index]) {
      uint64_t constant = cpuScalarConstant(unit, index);
      return {isInt(n.ty) || isWide(n.ty) ? integer((int64_t)constant) : ir.konst(constant)};
    }
    switch (n.op) {
      case LOCAL:
        if (rawFloatLocal(n.a)) {
          Value out = readRawFloatLocal(n.a, n.ty);
          size_t at = 0;
          cpuLeaves(unit, n.ty, [&](int leaf) {
            if (leaf == F32) out[at] = fromFloatBits(out[at]);
            ++at;
            return true;
          });
          return out;
        }
        if (orderedLane >= 0 && frames.size() == 1 && n.a >= (int)frames.back().fn->types.size())
          return readOrderedLocal(n.a, n.ty);
        return read(slot(n.a), count);
      case CONV: return {convert(one(0), type(0), n.ty)};
      case NEG: {
        Value a = child(0);
        if (isInt(n.ty) || isWide(n.ty)) return {arithmetic(O_SUB, integer(0), a.front(), n.ty, false)};
        for (int& v : a) v = unary(ir::FNEG, v);
        return a;
      }
      case NOT: return {unary(ir::NOT, one(0))};
      case SELECT: return select(test(one(0)), count, [&] { return child(1); }, [&] { return child(2); });
      case BIN: {
        Value a = child(0);
        if (n.a == T_AND) return {choose(test(a.front()), [&] { return one(1); }, [&] { return ir.konst(FALSE_); })};
        if (n.a == T_OR) return {choose(test(a.front()), [&] { return ir.konst(TRUE_); }, [&] { return one(1); })};
        Value b = child(1);
        int op = operatorOf(n.a);
        if (!supported || op < 0) return unsupportedValue();
        if (op == O_LT && clippedLength >= 0 && ir.R(a.front()) == ir.R(invocation) && ir.R(b.front()) == clippedLength)
          return {ir.konst(TRUE_)};
        if (op >= O_EQ && op <= O_GE) return {compareValue(op, a.front(), b.front(), type(0))};
        if (isMat(type(0)) || isMat(type(1))) return product(a, b, type(0), type(1));
        if (isVec(n.ty) && !isHalf(n.ty) && op <= O_DIV && ir::packedFloats()) {
          if (a.size() == 1) a.resize(count, a.front());
          if (b.size() == 1) b.resize(count, b.front());
          return ir.packedBinary(op, a, b);
        }
        Value out;
        int t = isVec(n.ty) ? elemOf(n.ty) : n.ty;
        for (int i = 0; i < count; ++i)
          out.push_back(arithmetic(op, a[a.size() == 1 ? 0 : i], b[b.size() == 1 ? 0 : i], t, n.b));
        return out;
      }
      case SWIZZLE: {
        Value v = child(0);
        if (!supported) return {0};
        Value out;
        for (char c : n.s) out.push_back(v[component(c)]);
        return out;
      }
      case FIELD: {
        if (const Buffer* resource = storage(n)) {
          if (resource->binding.uniform) return readUniform(*resource, 0, count);
          if ((resource->binding.workgroupElements || serialDispatch || orderedScratch >= 0 || resource->boxed >= 0) && !isArray(n.ty))
            return readStorage(*resource, integer(0), index);
        }
        if (count == 1 && cpuScalar(n.ty) && isStruct(type(0))) {
          StoragePlace place = storagePlace(index);
          if (place.buffer && place.buffer->binding.layout.hasAtomic) {
            int element = storageElement(place, false);
            if (!supported) return {0};
            return readStorage(*place.buffer, element, place.node, false, storageLeaf(place));
          }
        }
        if (!isStruct(type(0))) return unsupportedValue();
        Value v = child(0);
        return part(v, field(type(0), n.a), count);
      }
      case INDEX: {
        int t = type(0);
        if (t == TABLE) return tableIndex(index);
        if (Buffer* resource = storage(unit.nodes[unit.kid(n, 0)])) {
          int at = storageIndex(*resource, index, false);
          if (!supported) return {0};
          return readStorage(*resource, at, index);
        }
        if (!count || (!isVec(t) && !isMat(t) && !isArray(t))) return unsupportedValue();
        Value v = child(0);
        int subscript = one(1);
        if (!supported) return {0};
        return indexed(v, subscript, (int)v.size() / count, count, index);
      }
      case METHOD: {
        Value a = child(0), b = n.nk > 1 ? child(1) : Value{};
        return supported ? method(n, std::move(a), b) : Value{0};
      }
      case CALL: {
        std::vector<Value> args;
        for (int i = 0; i < n.nk; ++i) args.push_back(child(i));
        return call(n.a, args);
      }
      case STRUCT_: case ARRAY_:
      case BUILTIN:
        if (n.op != BUILTIN || n.a == B_VEC || n.a == B_MAT) {
          Value out;
          for (int i = 0; i < n.nk; ++i) {
            Value v = child(i);
            out.insert(out.end(), v.begin(), v.end());
          }
          if (n.op == BUILTIN && out.size() == 1) out.resize(count, out.front());
          if (n.op == ARRAY_ && out.empty()) {
            const Array& a = unit.arrays[n.ty - ARRAY];
            Value elem;
            if (!cpuLeaves(unit, a.elem, [&](int t) {
              elem.push_back(t == BOOL ? ir.konst(FALSE_) : integer(0));
              return true;
            })) return unsupportedValue();
            for (uint32_t i = 0; i < a.n; ++i) out.insert(out.end(), elem.begin(), elem.end());
          }
          if (n.op == BUILTIN && isHalf(n.ty) && supported)
            for (int& v : out) v = asHalf(v);
          return out;
        }
        if (n.a == B_FLOOR || n.a == B_SQRT || n.a == B_FRACT) {
          Value out = child(0);
          for (int& v : out) {
            if (n.a == B_SQRT) v = sqrt(v);
            else {
              int floored = unary(ir::FFLOOR, v);
              v = n.a == B_FRACT ? fp(O_SUB, v, floored) : floored;
            }
            if (isHalf(n.ty)) v = asHalf(v);
          }
          return out;
        }
        if (n.a == B_UNPACK) {
          int v = one(0), mask = integer(255), scale = number(255);
          Value out;
          for (int i = 0; i < 4; ++i) {
            int byte = bits(O_BAND, bits(O_SHR, v, integer(8 * i), true), mask);
            out.push_back(fp(O_DIV, unary(ir::FOFI, byte), scale));
          }
          return out;
        }
        if (n.a == B_BITS || n.a == B_FROM_BITS) {
          int operand = unit.kid(n, 0);
          if (n.a == B_BITS && canReadFloatBits(operand, true)) return {readFloatBits(operand)};
          if (invocation >= 0) return unsupportedValue("dispatch uses a bitcast that can expose an f32 NaN payload");
          int v = one(0);
          // The evaluator retains the original f32 NaN bits, including signaling payloads.
          int valid = n.a == B_BITS ? compare(O_EQ, v, v, F32)
              : compare(O_LE, bits(O_BAND, v, integer(0x7fffffff)), integer(0x7f800000), U32);
          require(valid);
          int cast = helper(H_GPUMATH, {v, -1, -1, integer(n.a)});
          return {n.a == B_FROM_BITS ? asFloat(cast) : cast};
        }
        if (n.a == B_LENGTH)
          if (const Buffer* resource = storage(unit.nodes[unit.kid(n, 0)])) return {resource->length};
        if (n.a == B_ATOMIC) return atomic(n);
        if (isDerivative(n.a)) return derivative(index, child(0), count);
        if (isTextureOp(n.a)) return readTexture(n, index);
        if (n.a == B_BARRIER) return coordinated ? synchronize(n, index) : Value{};
        if (n.a == B_SUBGROUP) {
          if (!dispatching) return soloSubgroup(n);
          // Every invocation's checked storage range is independent.
          if (n.b == S_ELECT) return {compareValue(O_EQ, subgroupLane, integer(0), U32)};
          if (cpuIndependentSubgroup(unit, n)) return child(0);
          return synchronize(n, index);
        }
        if (isMath(n.a) || n.a == B_COUNT_ONES || n.a == B_LEADING_ZEROS) return math(n, count);
        return unsupportedValue();
      default: return unsupportedValue();
    }
  }

  void store(int target, const Value& value) {
    if (!supported) return;
    const Node& n = unit.nodes[target];
    if (n.op == LOCAL) {
      if (orderedLane >= 0 && frames.size() == 1) saveOrderedLocal(n.a, value);
      else write(slot(n.a), value);
      return;
    }
    int base = unit.kid(n, 0);
    int type = unit.nodes[base].ty;
    if (n.op == FIELD)
      if (const Buffer* resource = storage(n); resource && (resource->binding.workgroupElements || serialDispatch) &&
          !resource->binding.uniform && !isArray(n.ty)) {
        writeStorage(*resource, integer(0), target, value);
        return;
      }
    if (n.op == INDEX)
      if (Buffer* resource = storage(unit.nodes[base])) {
        int at = storageIndex(*resource, target, true);
        if (!supported) return;
        writeStorage(*resource, at, target, value);
        return;
      }
    if (n.op == FIELD && value.size() == 1 && cpuScalar(n.ty) && isStruct(type)) {
      StoragePlace place = storagePlace(target);
      if (place.buffer && place.buffer->binding.layout.hasAtomic) {
        int element = storageElement(place, true);
        if (!supported) return;
        writeStorage(*place.buffer, element, place.node, value, false, storageLeaf(place));
        return;
      }
    }
    if ((n.op == FIELD && !isStruct(type)) ||
        (n.op == INDEX && !isVec(type) && !isMat(type) && !isArray(type))) { unsupported(); return; }
    if (n.op != FIELD && n.op != INDEX && n.op != SWIZZLE) { unsupported(); return; }
    Value whole = expression(base);
    if (!supported) return;
    if (n.op == SWIZZLE) {
      for (size_t i = 0; i < n.s.size(); ++i) whole[component(n.s[i])] = value[i];
    } else if (n.op == FIELD) {
      std::copy(value.begin(), value.end(), whole.begin() + field(type, n.a));
    } else {
      int at = scalarExpression(unit.kid(n, 1));
      if (!supported) return;
      int stride = (int)value.size();
      if (!stride) { unsupported(); return; }
      int count = (int)whole.size() / stride;
      at = indexOf(count, at, target);
      for (int i = 0; i < count; ++i) {
        Value old = part(whole, i * stride, stride);
        Value next = select(compare(O_EQ, at, integer(i), U32), stride, [&] { return value; }, [&] { return old; });
        std::copy(next.begin(), next.end(), whole.begin() + i * stride);
      }
    }
    store(base, whole);
  }
  bool storageTarget(int target) {
    for (;;) {
      const Node& n = unit.nodes[target];
      if (n.op == LOCAL || !n.nk) return false;
      if (n.op == FIELD && isGroup(unit.nodes[unit.kid(n, 0)].ty)) return true;
      target = unit.kid(n, 0);
    }
  }
  bool writesStorage(int index) {
    const Node& n = unit.nodes[index];
    if (n.op == ASSIGN && storageTarget(unit.kid(n, 0))) return true;
    for (int i = 0; i < n.nk; ++i)
      if (writesStorage(unit.kid(n, i))) return true;
    return false;
  }
  bool writesLocal(int index, int slot) const {
    const Node& n = unit.nodes[index];
    if (n.op == ASSIGN) {
      const Node* target = &unit.nodes[unit.kid(n, 0)];
      while (target->nk) target = &unit.nodes[unit.kid(*target, 0)];
      if (target->op == LOCAL && target->a == slot) return true;
    }
    for (int i = 0; i < n.nk; ++i)
      if (writesLocal(unit.kid(n, i), slot)) return true;
    return false;
  }
  void match(const Node& n) {
    int first = unit.kid(n, 0);
    int v = scalarExpression(first), type = unit.nodes[first].ty, fallback = -1;
    std::vector<int> done;
    for (int i = 1; i < n.nk && supported; ++i) {
      const Node& arm = unit.nodes[unit.kid(n, i)];
      int body = unit.kid(arm, 0);
      if (arm.b < 0) { fallback = body; continue; }
      if ((remaining -= arm.b) < 0) { unsupported(); return; }
      std::vector<int> matches;
      for (int j = 0; j < arm.b; ++j) {
        int next = compare(O_EQ, v, integer((int64_t)unit.vals[arm.a + j]), type);
        matches.push_back(ir.jumpFwd());
        ir.label(std::array<int, 1>{next});
      }
      int skip = ir.jumpFwd();
      ir.label(matches);
      statement(body);
      if (live()) done.push_back(ir.jumpFwd());
      ir.label(std::array<int, 1>{skip});
    }
    if (fallback >= 0) statement(fallback);
    ir.label(done);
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
        write(slot(n.a), rawFloatLocal(n.a) ? packedFloatValue(child(0)) : expression(child(0)));
        return;
      case ASSIGN: {
        const Node& targetNode = unit.nodes[child(0)];
        if (targetNode.op == LOCAL && rawFloatLocal(targetNode.a)) {
          write(slot(targetNode.a), packedFloatValue(child(1)));
          return;
        }
        if (canReadFloatBits(child(1))) {
          int target = child(0);
          StoragePlace place = scalarF32Storage(target);
          if (place.buffer) {
            int value = readFloatBits(child(1));
            if (!supported) return;
            int muted = fragmentEffects ? canStore() : -1;
            int index = storageElement(place, true);
            int leaf = place.node == target ? -1 : storageLeaf(place);
            if (supported) writeStorage(*place.buffer, index, place.node, {value}, true, leaf);
            if (muted >= 0) ir.label(std::array<int, 1>{muted});
            return;
          }
        }
        Value v = expression(child(1));
        if (!supported) return;
        int muted = fragmentEffects && storageTarget(child(0)) ? canStore() : -1;
        store(child(0), v);
        if (muted >= 0) ir.label(std::array<int, 1>{muted});
        return;
      }
      case RETURN: {
        if (n.nk) {
          Value value = rawResult && frames.size() == 1 ? packedFloatValue(child(0)) : expression(child(0));
          if (supported) write(frames.back().result, value);
        }
        if (live()) frames.back().returns.push_back(ir.jumpFwd());
        return;
      }
      case DISCARD: {
        if (discardFlags < 0) {
          if (unit.fns.back().stage) unsupported();
          else ir.add({.op = ir::RET, .a = ir.konst(END)});
          return;
        }
        ir.add({.op = ir::SETELEM, .flags = 1, .a = discardFlags, .b = fragmentLane, .args = {integer(1)}});
        // In a quad, discarded pixels continue as helpers for neighboring derivatives.
        nextLane.push_back(ir.branch({.sub = ir::C_NONZERO, .a = derivativeContext}));
        return;
      }
      case IF: {
        std::vector<int> done;
        for (int i = 0; i + 1 < n.nk; i += 2) {
          int condition = scalarExpression(child(i));
          const ir::Ins& known = ir.ins[ir.R(condition)];
          if (known.op == ir::CONST) {
            if (!truthy((V)known.k)) continue;
            statement(child(i + 1));
            ir.label(done);
            return;
          }
          int otherwise = test(condition);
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
        int indexSlot = forLoop ? slot(n.a) : -1, bound = 0;
        if (forLoop) {
          int first = scalarExpression(child(0));
          bound = scalarExpression(child(1));
          ir.write(indexSlot, first);
        }
        int head = ir.label(std::array<int, 0>{}, false);
        int done = forLoop ? compare(O_LT, ir.read(indexSlot), bound, n.ty) : test(scalarExpression(child(0)));
        loops.push_back({});
        statement(child(forLoop ? 2 : 1));
        Loop loop = std::move(loops.back());
        loops.pop_back();
        ir.label(loop.continues);
        if (live()) {
          if (forLoop) {
            int one = isInt(n.ty) ? integer(1) : number(1);
            ir.write(indexSlot, arithmetic(O_ADD, ir.read(indexSlot), one, n.ty, false));
          }
          // Shader batches also run while the CPU rasterizer holds its scratch space.
          if (pollLoops && invocation < 0 && !unit.fns.back().stage && !readsResources) ir.add({.op = ir::POLL});
          ir.jumpTo(head);
        }
        ir.seal(head);
        loop.breaks.push_back(done);
        ir.label(loop.breaks);
        return;
      }
      case BREAK: loops.back().breaks.push_back(ir.jumpFwd()); return;
      case CONTINUE: loops.back().continues.push_back(ir.jumpFwd()); return;
      case SWITCH: return match(n);
      case CALL: case BUILTIN: expression(index); return;
      default: unsupported(); return;
    }
  }
  Value call(int id, const std::vector<Value>& args) {
    const Fn& f = unit.fns[id];
    if (!supported || frames.size() >= 12) return unsupportedValue();
    int count = width(f.result);
    if (!supported) return {0};
    int base = allocate(f.frame.back()), result = allocate(count);
    frames.push_back({&f, base, result, {}});
    for (size_t i = 0; i < args.size(); ++i) write(slot((int)i), args[i]);
    statement(f.body);
    if (live() && count) {
      frames.pop_back();
      return unsupportedValue();
    }
    ir.label(frames.back().returns);
    frames.pop_back();
    return read(result, count);
  }

  bool buildRawMap() {
    rawMap = true;
    pollLoops = false;
    return build(false, true);
  }
  bool build(bool effects = false, bool raw = false) {
    if (unit.fns.empty()) return false;
    const Fn& root = unit.fns.back();
    if (effects && root.stage == GPU_VERTEX) return false;
    fragmentEffects = effects && root.stage == GPU_FRAGMENT;
    rawResult = raw && (root.stage == GPU_FRAGMENT || rawMap);
    bool writes = false;
    int resultLeaves = 0;
    if (!cpuLeaves(unit, root.result, [&](int) { return ++resultLeaves <= MAX_CPU_LEAVES; })) return false;
    int leaves = 0;
    auto countLeaves = [&](int type) { return cpuLeaves(unit, type, [&](int) { return ++leaves <= MAX_CPU_LEAVES; }); };
    for (int type : root.types) {
      if (isGroup(type)) {
        if (!cpuReadBindings(unit, type, [&](int, const Binding& b, const CpuPackedLayout&) {
          if (fragmentEffects && !cpuStorageBinding(b)) return false;
          writes |= b.written;
          if (b.space == UNIFORM && !effects) return countLeaves(b.ty);
          readsResources = true;
          leaves += cpuTextureBinding(b) ? 1 : 2;
          return leaves <= MAX_CPU_LEAVES;
        }, effects)) return false;
      } else if (!countLeaves(type)) return false;
    }
    ir.line = root.line;
    bool expanded = rawMap || cpuExpanded(unit, root);
    if (cpuUsesLargeTable(unit)) resourceUnit = ir.param(5);
    int input = expanded ? ir.param(0) : -1, output = expanded ? ir.param(1) : -1;
    if (effects) {
      if (!writes) return false;
      serialDispatch = true;
      meetingContext = ir.param(6);
      workgroupLane = subgroupLane = invocation = integer(0);
    }
    int laneSlot = root.stage ? allocate(1) : -1, stop = -1, head = -1, lane = -1;
    if (root.stage) {
      int lanes = ir.param(2);
      if (root.stage == GPU_FRAGMENT) discardFlags = ir.param(3), derivativeContext = ir.param(4);
      ir.write(laneSlot, integer(0));
      head = ir.label(std::array<int, 0>{}, false);
      lane = ir.read(laneSlot);
      fragmentLane = lane;
      if (fragmentEffects) workgroupLane = lane;
      stop = compare(O_LT, lane, lanes, U32);
    }
    auto offset = [&](int stride) { return root.stage ? bits(O_MUL, lane, integer(stride)) : -1; };
    auto index = [&](int base, int at) { return base < 0 ? integer(at) : bits(O_ADD, base, integer(at)); };
    int inputAt = offset(leaves), outputAt = offset(resultLeaves);
    int at = 0;
    std::vector<Value> args;
    auto argument = [&] {
      int slot = at++;
      return expanded ? ir.add({.op = ir::ELEM, .flags = 1, .a = input, .b = index(inputAt, slot)}) : ir.param(slot);
    };
    auto take = [&](int type, bool raw = false) {
      Value parts;
      cpuLeaves(unit, type, [&](int leaf) {
        parts.push_back(typedArgument(argument(), raw && leaf == F32 ? U32 : leaf));
        return true;
      });
      return parts;
    };
    for (int t : root.types) {
      if (isGroup(t)) {
        cpuReadBindings(unit, t, [&](int field, const Binding& b, CpuPackedLayout layout) {
          if (b.space == UNIFORM && !effects) buffers.push_back({{t - GROUP, field, b.ty, true}, -1, -1, take(b.ty)});
          else if (cpuTextureBinding(b)) buffers.push_back({{t - GROUP, field, b.ty, false}, argument(), -1});
          else {
            if (resourceUnit < 0) resourceUnit = ir.param(5);
            int base = argument(), info = argument(), length = width32(U32, info);
            int element = isArray(b.ty) ? unit.arrays[b.ty - ARRAY].elem : b.ty;
            buffers.push_back({{t - GROUP, field, element, false, std::move(layout)}, base, length});
            buffers.back().boxed = bits(O_SHR, info, integer(32), true);
          }
          return true;
        }, effects);
        args.push_back({ir.konst(NIL)});
      } else args.push_back(take(t, rawResult));
    }
    ir.npar = effects ? 7 : resourceUnit >= 0 ? 6 : root.stage ? (discardFlags >= 0 ? 5 : 3) : expanded ? 2 : at;
    if (rawResult && !prepareFloatLocals(root)) return false;
    Value result = call((int)unit.fns.size() - 1, args);
    if (!supported) return false;
    int ret = ir.konst(NIL);
    if (expanded && live()) {
      for (int i = 0; i < (int)result.size(); ++i)
        ir.add({.op = ir::SETELEM, .flags = 1, .a = output, .b = index(outputAt, i), .args = {result[i]}});
    } else if (!expanded && !result.empty()) {
      ret = result.front();
      if (isInt(root.result)) ret = unary(ir::FOFI, ret);
      if (isWide(root.result)) ret = helper(H_WIDE, {ret, integer(root.result == I64)});
    }
    if (root.stage) {
      if (!nextLane.empty()) ir.label(nextLane);
      ir.write(laneSlot, bits(O_ADD, lane, integer(1)));
      ir.jumpTo(head);
      ir.seal(head);
      ir.label(std::array<int, 1>{stop});
    }
    ir.add({.op = ir::RET, .a = ret});
    return true;
  }

  // Each phase visits the active lanes of a batch in order. Its scratch columns
  // keep local values across phases and stage a storage assignment's RHS.
  template <class Lanes, class Predicate>
  int selectLanes(int active, Lanes& lanes, Predicate predicate) {
    int selected = allocate(1);
    ir.write(selected, integer(0));
    lanes(active, [&] {
      int condition = predicate(), before = ir.read(selected);
      ir.write(selected, choose(test(condition), [&] {
        return bits(O_BOR, before, bits(O_SHL, integer(1), orderedLane));
      }, [&] { return before; }));
    });
    return ir.read(selected);
  }
  int removeLanes(int active, int removed) {
    return bits(O_BAND, active, bits(O_BXOR, removed, integer(-1)));
  }
  template <class Lanes>
  int orderedStatement(int index, int active, Lanes& lanes) {
    if (!supported || --remaining < 0) { unsupported(); return active; }
    const Node& n = unit.nodes[index];
    auto child = [&](int i) { return unit.kid(n, i); };
    switch (n.op) {
      case BLOCK:
        for (int i = 0; i < n.nk && supported; ++i) active = orderedStatement(child(i), active, lanes);
        return active;
      case VAR:
        lanes(active, [&] { writeOrderedLocal(n.a, child(0)); });
        return active;
      case IF: {
        int rest = active, finished = integer(0);
        for (int i = 0; i < n.nk - n.b && supported; i += 2) {
          int yes = selectLanes(rest, lanes, [&] { return scalarExpression(child(i)); });
          finished = bits(O_BOR, finished, orderedStatement(child(i + 1), yes, lanes));
          rest = removeLanes(rest, yes);
        }
        if (n.b) rest = orderedStatement(child(n.nk - 1), rest, lanes);
        return bits(O_BOR, finished, rest);
      }
      case SWITCH: {
        int selector = nextOrderedColumn++, type = unit.nodes[child(0)].ty;
        lanes(active, [&] { saveOrdered(selector, scalarExpression(child(0))); });
        int rest = active, finished = integer(0), fallback = -1;
        for (int i = 1; i < n.nk && supported; ++i) {
          const Node& arm = unit.nodes[child(i)];
          if (arm.b < 0) { fallback = unit.kid(arm, 0); continue; }
          if ((remaining -= arm.b) < 0) return unsupported();
          int yes = selectLanes(rest, lanes, [&] {
            int value = loadOrdered(selector, type), match = allocate(1);
            std::vector<int> hits;
            for (int j = 0; j < arm.b; ++j) {
              int unequal = compare(O_EQ, value, integer((int64_t)unit.vals[arm.a + j]), type);
              hits.push_back(ir.jumpFwd());
              ir.label(std::array<int, 1>{unequal});
            }
            ir.write(match, ir.konst(FALSE_));
            int done = ir.jumpFwd();
            ir.label(hits);
            ir.write(match, ir.konst(TRUE_));
            ir.label(std::array<int, 1>{done});
            return ir.read(match);
          });
          finished = bits(O_BOR, finished, orderedStatement(unit.kid(arm, 0), yes, lanes));
          rest = removeLanes(rest, yes);
        }
        if (fallback >= 0) rest = orderedStatement(fallback, rest, lanes);
        return bits(O_BOR, finished, rest);
      }
      case ASSIGN: {
        int target = child(0), rhs = child(1);
        const Node& dst = unit.nodes[target];
        if (dst.op == LOCAL) {
          lanes(active, [&] { writeOrderedLocal(dst.a, rhs); });
          return active;
        }
        if (!storageTarget(target)) {
          lanes(active, [&] { store(target, expression(rhs)); });
          return active;
        }
        std::vector<int> subscripts;
        StoragePlace place = storagePlace(target, &subscripts);
        if (!place.buffer || place.buffer->binding.uniform || place.buffer->binding.layout.hasHalf) return unsupported();
        std::vector<int> types;
        if (!cpuLeaves(unit, dst.ty, [&](int type) {
          if (!isInt(type) && !isWide(type) && type != F32) return false;
          types.push_back(type == F32 ? U32 : type);
          return true;
        }) || types.empty() || (int)types.size() > orderedStoreLeaves) return unsupported();
        int leaf = storageLeaf(place);
        if (!supported) return active;
        const auto& leaves = place.buffer->binding.layout.leaves;
        if (leaf + types.size() > leaves.size()) return unsupported();
        lanes(active, [&] {
          Value value = packedFloatValue(rhs);
          if (!supported) return;
          if (value.size() != types.size()) { unsupported(); return; }
          for (size_t i = 0; i < value.size(); ++i) saveOrdered((int)i, value[i]);
        });
        if (!supported) return active;
        lanes(active, [&] {
          Buffer& buffer = *place.buffer;
          orderedCommitting = true;
          int at = storageElement(place, true);
          if (!supported) return;
          int start = storageStart(buffer, at);
          // Resolve the place from the resource outward, checking the outer
          // storage index before a vector component or a matrix column.
          for (auto it = subscripts.rbegin(); it != subscripts.rend() && supported; ++it) {
            const Node& sub = unit.nodes[*it];
            int type = unit.nodes[unit.kid(sub, 0)].ty;
            CpuPackedLayout layout;
            if (!cpuPackedLayout(unit, sub.ty, layout)) { unsupported(); break; }
            int i = indexOf(size(type), scalarExpression(unit.kid(sub, 1)), *it);
            int stride = layout.stride / buffer.binding.layout.addressUnit();
            start = bits(O_ADD, start, stride == 1 ? i : bits(O_MUL, i, integer(stride)));
          }
          orderedCommitting = false;
          if (!supported) return;
          if (buffer.boxed >= 0) {
            writeStorage(buffer, at, place.node, {loadOrdered(0, types[0])});
            return;
          }
          for (size_t i = 0; i < types.size(); ++i) {
            int offset = storageOffset(buffer, start, leaves[leaf + i].offset);
            storeStorage(buffer, types[i], offset, loadOrdered((int)i, types[i]));
          }
        });
        return active;
      }
      case WHILE: case FOR: {
        profileLoop(index, active, CpuProfileLoop::Enter);
        bool counted = n.op == FOR;
        int bound = counted ? nextOrderedColumn++ : -1;
        if (counted) {
          lanes(active, [&] { saveOrdered(bound, scalarExpression(child(1))); });
          lanes(active, [&] { writeOrderedLocal(n.a, child(0)); });
        }
        int remainingLanes = allocate(1), continued = allocate(1);
        ir.write(remainingLanes, active);
        int head = ir.label(std::array<int, 0>{}, false);
        int go = selectLanes(ir.read(remainingLanes), lanes, [&] {
          if (!counted) return scalarExpression(child(0));
          int counter = loadOrdered(orderedLocalColumn(n.a), n.ty), stop = loadOrdered(bound, n.ty);
          return compareValue(O_LT, counter, stop, n.ty);
        });
        int done = ir.branch({.sub = ir::C_NONZERO, .a = go});
        profileLoop(index, go, CpuProfileLoop::Iterate);
        ir.write(continued, integer(0));
        orderedContinues.push_back(continued);
        int next = orderedStatement(child(counted ? 2 : 1), go, lanes);
        orderedContinues.pop_back();
        next = bits(O_BOR, next, ir.read(continued));
        if (counted) lanes(next, [&] {
          int column = orderedLocalColumn(n.a);
          int one = isInt(n.ty) ? integer(1) : number(1);
          saveOrdered(column, arithmetic(O_ADD, loadOrdered(column, n.ty), one, n.ty, false));
        });
        ir.write(remainingLanes, next);
        ir.jumpTo(head);
        ir.seal(head);
        ir.label(std::array<int, 1>{done});
        profileLoop(index, active, CpuProfileLoop::Leave);
        return removeLanes(active, ir.read(orderedReturn));
      }
      case BREAK: return integer(0);
      case CONTINUE: {
        int slot = orderedContinues.back();
        ir.write(slot, bits(O_BOR, ir.read(slot), active));
        return integer(0);
      }
      case RETURN:
        if (n.nk) return unsupported();
        ir.write(orderedReturn, bits(O_BOR, ir.read(orderedReturn), active));
        return integer(0);
      default: return unsupported();
    }
  }

  bool buildDispatch(CpuDispatchMode mode = CpuDispatchMode::Range, bool hasRange = false, bool profile = false) {
    bool serial = mode == CpuDispatchMode::Serial, ordered = mode == CpuDispatchMode::Ordered;
    bool grid = serial || ordered;
    const Fn& root = unit.fns.back();
    std::vector<CpuDispatchBinding> bindings;
    if (root.stage != GPU_COMPUTE || (!grid && (root.size[1] != 1 || root.size[2] != 1)) ||
        !cpuDispatchBindings(unit, bindings, serial || ordered)) return false;
    if (profile && !canProfileDispatch(bindings)) return false;
    serialDispatch = serial;
    dispatching = true;
    coordinated = cpuCoordinated(unit, serial);
    const Node& body = unit.nodes[root.body];
    if (ordered) {
      if (coordinated || (hasRange && std::count_if(bindings.begin(), bindings.end(),
                     [](const auto& binding) { return !binding.uniform; }) < 2)) return false;
      if (std::none_of(bindings.begin(), bindings.end(), [&](const auto& binding) {
            return unit.groups[binding.group].bindings[binding.field].written;
          })) return false;
      orderedStoreLeaves = cpuOrderedStoreLeaves(unit);
      if (cpuOrderedScratchColumns(unit, orderedStoreLeaves) > (size_t)orderedStoreLeaves + MAX_CPU_LEAVES) return false;
      for (size_t i = 0; i + 1 < unit.fns.size(); ++i)
        if (writesStorage(unit.fns[i].body)) return false;
      int assignments = 0;
      for (const Node& n : unit.nodes) {
        if (isSync(n) || (n.op == BUILTIN && n.a == B_ATOMIC)) return false;
        assignments += n.op == ASSIGN || n.op == FOR || n.op == WHILE;
      }
      if (hasRange && assignments < 2) return false;
    }
    ir.line = root.line;
    int resources = ir.param(0), count = ir.param(1), first = ir.param(2), subgroup = ir.param(3);
    if (serial || coordinated) meetingContext = ir.param(4);
    if (ordered) orderedScratch = ir.param(4), orderedFault = ir.param(6);
    if (profile) profileContext = ir.param(7);
    int config = ir.param(5), nextArg = CPU_CONFIG_LEAVES;
    auto configAt = [&](int offset) { return ir.add({.op = ir::ELEM, .flags = 1, .a = config, .b = integer(offset)}); };
    int gridX = grid ? configAt(0) : -1, gridY = grid ? configAt(1) : -1;
    int linearGrid = ordered && root.size[1] == 1 && root.size[2] == 1 ? configAt(3) : -1;
    bool orderedBoxed = ordered && !profile && cpuOrderedBoxedLists(unit);
    if (serial || ordered) resourceUnit = configAt(2);
    std::vector<Value> parameters(root.types.size());
    parameterBits.resize(root.types.size());
    for (int i = 0; i < (int)root.types.size(); ++i) {
      if (i != root.immediate && !root.consts[i]) continue;
      // Numeric uses keep the ordinary decoded argument. Only an immutable
      // parameter can expose the original words throughout the shader.
      bool keepBits = hasFloatLeaves(root.types[i]) && (root.consts[i] || !writesLocal(root.body, i));
      cpuLeaves(unit, root.types[i], [&](int type) {
        int value = configAt(nextArg++);
        int decoded = type == F32 ? fromFloatBits(value) : typedArgument(value, type);
        parameters[i].push_back(decoded);
        if (keepBits) parameterBits[i].push_back(type == F32 ? value : decoded);
        return true;
      });
    }
    for (size_t i = 0; i < bindings.size(); ++i) {
      int value = ir.add({.op = ir::ELEM, .flags = 1, .a = resources, .b = integer(2 * (int64_t)i)});
      int length = -1;
      Value uniform, uniformBits;
      if (bindings[i].uniform) {
        cpuLeaves(unit, bindings[i].element, [&](int type) {
          int v = ir.add({.op = ir::ELEM, .flags = 1, .a = value, .b = integer((int64_t)uniform.size())});
          if (bindings[i].layout.stride) {
            int raw = type == F32 ? v : typedArgument(v, type);
            uniformBits.push_back(raw);
            uniform.push_back(type == F32 ? fromFloatBits(raw) : raw);
          } else uniform.push_back(typedArgument(v, type));
          return true;
        });
        if (ordered && bindings[i].layout.stride)
          value = ir.add({.op = ir::ELEM, .flags = 1, .a = resources, .b = integer(2 * (int64_t)i + 1)});
      } else {
        length = ir.add({.op = ir::ELEM, .flags = 1, .a = resources, .b = integer(2 * (int64_t)i + 1)});
      }
      const auto& binding = bindings[i];
      const auto& source = unit.groups[binding.group].bindings[binding.field];
      int boxed = -1;
      if ((serial || (orderedBoxed && isArray(source.ty) && isInt(binding.element))) && source.space == STORAGE) {
        boxed = bits(O_SHR, length, integer(32), true);
        length = width32(U32, length);
      }
      buffers.push_back({binding, value, length, std::move(uniform), false, 0, boxed, std::move(uniformBits)});
    }
    // A leading bounds guard can exclude a padded workgroup tail.
    if (!serial && !ordered && body.nk == 1) {
      const Node& stmt = unit.nodes[unit.kid(body, 0)];
      if (stmt.op == IF && stmt.nk == 2) {
        const Node& cond = unit.nodes[unit.kid(stmt, 0)];
        if (cond.op == BIN && cond.a == '<') {
          const Node& field = unit.nodes[unit.kid(cond, 0)];
          const Node& len = unit.nodes[unit.kid(cond, 1)];
          if (field.op == FIELD && field.s == "x" && len.op == BUILTIN && len.a == B_LENGTH) {
            const Node& id = unit.nodes[unit.kid(field, 0)];
            const Buffer* guarded = storage(unit.nodes[unit.kid(len, 0)]);
            if (guarded && id.op == LOCAL && id.a < (int)root.types.size() &&
                isStruct(id.ty) && unit.structs[id.ty - STRUCT].name == "ComputeIn") {
              int length = guarded->length;
              clippedLength = length;
              count = choose(compare(O_LE, count, length, U32), [&] { return count; }, [&] { return length; });
            }
          }
        }
      }
    }
    int counter = allocate(1), zero = integer(0);
    // The loop records the ranges it actually accesses before the entry checks are emitted.
    int preflight = ir.cur, firstHead = -1;
    auto subgroupType = [&](int t) { return isStruct(t) && unit.structs[t - STRUCT].name == "SubgroupIn"; };
    bool needsSubgroup = std::any_of(root.types.begin(), root.types.end(), subgroupType) ||
      std::any_of(unit.nodes.begin(), unit.nodes.end(), [](const Node& n) { return n.op == BUILTIN && n.a == B_SUBGROUP && n.b == S_ELECT; });
    bool needsLocal = serial || coordinated || needsSubgroup ||
      std::any_of(unit.nodes.begin(), unit.nodes.end(), [](const Node& n) { return n.op == FIELD && n.s == "local"; });
    auto divide = [&](int a, int b) { return helper(H_WDIV, {a, b, zero}); };
    auto remainder = [&](int a, int b) { return helper(H_WDIV, {a, b, integer(2)}); };
    int sx = root.size[0], sy = root.size[1], sz = root.size[2];
    int groupSize = integer(sx * sy * sz);
    auto range = [&](auto run) {
      ir.write(counter, first);
      int head = ir.newBlock(false, true);
      if (firstHead < 0) firstHead = head;
      if (ordered) ir.jumpTo(head);
      ir.cur = head;
      invocation = ir.read(counter);
      int done = compare(O_LT, invocation, count, U32);
      int local = needsLocal ? remainder(invocation, groupSize) : zero;
      workgroupLane = local;
      if (needsSubgroup) subgroupLane = bits(O_BAND, local, bits(O_SUB, subgroup, integer(1)));
      int x = invocation, y = zero, z = zero;
      auto coordinates = [&]() -> Value {
        int group = divide(invocation, groupSize), row = divide(group, gridX);
        int offset = needsLocal ? local : remainder(invocation, groupSize);
        int localRow = divide(offset, integer(sx));
        return {
          bits(O_ADD, bits(O_MUL, remainder(group, gridX), integer(sx)), remainder(offset, integer(sx))),
          bits(O_ADD, bits(O_MUL, remainder(row, gridY), integer(sy)), remainder(localRow, integer(sy))),
          bits(O_ADD, bits(O_MUL, divide(row, gridY), integer(sz)), divide(localRow, integer(sy)))
        };
      };
      if (grid) {
        Value ids = linearGrid < 0 ? coordinates() : select(compare(O_NE, linearGrid, zero, U32), 3,
            [&] { return Value{invocation, zero, zero}; }, coordinates);
        x = ids[0], y = ids[1], z = ids[2];
        if (ordered) orderedGlobalX = x;
      }
      std::vector<Value> args;
      for (int i = 0; i < (int)root.types.size(); ++i) {
        int type = root.types[i];
        if (i == root.immediate || root.consts[i]) args.push_back(parameters[i]);
        else if (isGroup(type)) args.push_back({zero});
        else if (subgroupType(type)) args.push_back({subgroupLane, subgroup});
        else args.push_back({x, y, z, local});
      }
      run(args);
      if (!nextLane.empty()) ir.label(nextLane), nextLane.clear();
      ir.write(counter, ir.add({.op = ir::IADD, .a = invocation, .b = integer(1)}));
      ir.jumpTo(head);
      if (ordered) ir.seal(head);
      ir.label(std::array<int, 1>{done});
    };
    int entry = -1;
    if (!ordered) {
      range([&](const auto& args) { call((int)unit.fns.size() - 1, args); });
      entry = firstHead;
    }
    else {
      ir.cur = entry = ir.newBlock(false, true);
      if (!prepareFloatLocals(root)) return false;
      int all = integer(-1);
      orderedReturn = allocate(1);
      ir.write(orderedReturn, integer(0));
      nextOrderedColumn = orderedStoreLeaves + cpuDispatchLocalWords(root);
      auto lanes = [&](int active, auto run) {
        int empty = active == all ? -1 : ir.branch({.sub = ir::C_NONZERO, .a = active});
        int firstFaultSite = nextFaultSite;
        range([&](const std::vector<Value>& args) {
          orderedLane = bits(O_SUB, invocation, first);
          int idle = -1;
          if (active != all) {
            int bit = bits(O_SHL, integer(1), orderedLane);
            idle = ir.branch({.sub = ir::C_NONZERO, .a = bits(O_BAND, active, bit)});
          }
          frames.push_back({&root, allocate(root.frame.back()), 0, {}});
          for (size_t i = 0; i < args.size(); ++i) write(slot((int)i), args[i]);
          run();
          frames.pop_back();
          orderedLane = -1;
          if (idle >= 0) orderedFaultEdges.push_back(idle);
          if (!orderedFaultEdges.empty()) ir.label(orderedFaultEdges), orderedFaultEdges.clear();
        });
        if (nextFaultSite != firstFaultSite) {
          // Report the first expression's failure, then the first lane at that
          // expression, before the next phase can commit a store.
          int order = ir.add({.op = ir::ELEM, .flags = 1, .a = orderedFault, .b = zero});
          int clean = compare(O_NE, order, integer(-1), U64);
          ir.add({.op = ir::RET, .a = ir.konst(NIL)});
          ir.label(std::array<int, 1>{clean});
        }
        if (profile) ir.add({.op = ir::COLLECT, .sub = H_GPUSYNC, .k = (int64_t)CPU_PROFILE_FLUSH,
                            .args = {profileContext}});
        if (empty >= 0) ir.label(std::array<int, 1>{empty});
      };
      orderedStatement(root.body, all, lanes);
    }
    if (!supported || firstHead < 0) return false;
    ir.add({.op = ir::RET, .a = ir.konst(NIL)});
    ir.cur = preflight;
    ir.line = root.line;
    std::vector<int> reject;
    for (const Buffer& b : buffers) {
      if (b.atInvocation) {
        int used = ordered ? bits(O_MUL, gridX, integer(sx)) : count;
        reject.push_back(compare(O_LE, used, b.length, U32));
      }
      if (b.prefix) reject.push_back(compare(O_LE, integer((int64_t)b.prefix), b.length, U32));
    }
    reject.push_back(ir.branch({.sub = ir::C_ENTRY}));
    ir.jumpTo(entry);
    ir.seal(entry);
    ir.label(reject);
    ir.add({.op = ir::RET, .a = ir.konst(ABSENT)});
    ir.npar = profile ? 8 : ordered ? 7 : serial || nextArg > CPU_CONFIG_LEAVES ? 6 : coordinated ? 5 : 4;
    return true;
  }
  bool canProfileDispatch(const std::vector<CpuDispatchBinding>& bindings) const {
    if (std::any_of(bindings.begin(), bindings.end(), [&](const auto& b) {
      const Binding& source = unit.groups[b.group].bindings[b.field];
      return source.space != STORAGE || !isArray(source.ty) || (!isInt(b.element) && b.element != F32);
    })) return false;
    std::vector<int> todo;
    for (const Fn& fn : unit.fns) {
      if (&fn != &unit.fns.back() && !singleReturn(fn)) return false;
      todo.push_back(fn.body);
    }
    while (!todo.empty()) {
      const Node& n = unit.nodes[todo.back()];
      todo.pop_back();
      if (n.ty != VOID && n.ty != BOOL && n.ty != F32 && !isInt(n.ty) && !isGroup(n.ty) && !isArray(n.ty) &&
          !(isStruct(n.ty) && unit.structs[n.ty - STRUCT].name == "ComputeIn")) return false;
      switch (n.op) {
        case BLOCK: case VAR: case IF: case SWITCH: case ARM: case RETURN:
        case WHILE: case FOR: case BREAK: case CONTINUE:
        case LIT: case LOCAL: case FIELD: case NEG: case NOT: case BIN: case SELECT: case CONV: case CALL:
          break;
        case BUILTIN:
          if (!isMath(n.a) && n.a != B_BITS && n.a != B_FROM_BITS && n.a != B_COUNT_ONES && n.a != B_LEADING_ZEROS) return false;
          break;
        case INDEX: {
          const Node& base = unit.nodes[unit.kid(n, 0)];
          if (base.op != FIELD || !isGroup(unit.nodes[unit.kid(base, 0)].ty)) return false;
          break;
        }
        case ASSIGN: {
          int op = unit.nodes[unit.kid(n, 0)].op;
          if (op != LOCAL && op != INDEX) return false;
          break;
        }
        default: return false;
      }
      for (int i = 0; i < n.nk; ++i) todo.push_back(unit.kid(n, i));
    }
    return true;
  }
};
}  // namespace gpu
