// Buffers: f64s, f32s, u32s, i32s and u8s hold numbers packed as C and the GPU want them: 64- and 32-bit floats,
// 32-bit whole numbers (unsigned or signed), bytes. `f32s(n)` makes n zeros, `f32s(list)` or `f32s(buffer)` its
// numbers. The length is fixed, and a store is checked: a non-number, or a number a whole-number buffer can't hold,
// raises (an f32 store rounds). The numbers live outside every heap, so the GC never scans or moves them, and
// isolates hand them to each other without copying (docs/isolates.md, phase 6). An isolate holds a handle (a Buf, in
// its heap) on refcounted memory (BufData). Compiled code indexes each type inline (index() in gen_a64.h and
// gen_wasm.h) through the handle's p and n.
#include "wika.h"
#include <atomic>
#include <cmath>
#include <cstring>

static_assert(std::endian::native == std::endian::little);
struct BufData {
  std::atomic<int> rc{1};
  Mutex transfer;
  const void* holder;  // null while a message carries it
  uint64_t move = 0;   // a task may retain old results after the receiver has moved the buffer again
  Buf* handles = nullptr;  // owning isolate only; borrowed worker handles retain the data without joining this list
  char et;
  size_t n;
  uint8_t* d;
  bool borrowed = false;
};

namespace {
enum { LIVE, SENT, ELSEWHERE, AT, AT_ALIAS, READONLY, HOST_EXPIRED };
void unlink(Buf* b) {
  if (!b->previous) return;
  *b->previous = b->next;
  if (b->next) b->next->previous = b->previous;
  b->previous = nullptr;
  b->next = nullptr;
}
BufData* alloc(char et, size_t n) {
  if (n > (1ull << 31)) ERR("@argument %s(): %zu elements is more than a buffer holds (2^31)", bufName(et), n);
  uint8_t* d = (uint8_t*)calloc(n ? n : 1, bufElem(et));
  if (!d) ERR("@host %s(): out of memory for %zu elements", bufName(et), n);
  BufData* s = new BufData;
  s->et = et, s->n = n, s->d = d, s->holder = isolateId();
  return s;
}
void release(BufData* s) {
  if (s && s->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    if (!s->borrowed) free(s->d);
    delete s;
  }
}
V handle(BufRef ref, bool owner = true) {
  Buf* b = make<Buf>();
  BufData* s = ref.data;
  b->et = ref.et, b->s = s, b->p = s->d + ref.offset, b->n = ref.length;
  uint64_t hash = (uintptr_t)s + 0x9E3779B97F4A7C15ull * (ref.offset + 1);
  hash ^= ref.length * 0xBF58476D1CE4E5B9ull + (unsigned char)ref.et;
  b->hash = (u32)(hash ^ (hash >> 32));
  if (owner) {
    b->next = s->handles;
    if (b->next) b->next->previous = &b->next;
    b->previous = &s->handles;
    s->handles = b;
  }
  return box(b);
}
V handle(BufData* s) { return handle({s, 0, s->n, s->et}); }
Buf* live(V v) {  // a handle that still reaches its buffer
  Buf* b = as<Buf>(v);
  if (b->gone == AT) ERR("@parallel a parallel for's body writes this buffer, so it may reach it only at [i] (its own iteration's element)");
  if (b->gone == AT_ALIAS) ERR("@parallel this view overlaps a buffer written by the parallel for at a different offset or element width");
  if (b->gone == SENT) ERR("@send this buffer was sent to another isolate: sending a buffer moves it (send back what you still need)");
  if (b->gone == ELSEWHERE) ERR("@send this buffer belongs to another isolate: a spawned isolate's globals don't take their buffers (pass one as an argument to move it)");
  if (b->gone == HOST_EXPIRED) ERR("@host this buffer's host call has ended");
  return b;
}
size_t whole(V i, size_t n) {  // b[i]: as a list's index (rt.cpp's INDEX)
  if (isNum(i) && num(i) >= 0 && num(i) < (double)n) return (size_t)num(i);
  ERR("@index index %s out of range (len %zu)%s", toStr(i).c_str(), n,
      isNum(i) && num(i) < 0 ? "; use b[b.len() - 1] for the last element" : "");
}
template <class T> T readElement(const uint8_t* p, size_t i) {
  T result;
  memcpy(&result, p + i * sizeof(T), sizeof(T));
  return result;
}
template <class T> void writeElement(uint8_t* p, size_t i, T value) {
  memcpy(p + i * sizeof(T), &value, sizeof(T));
}
V read(char et, const uint8_t* p, size_t i) {
  switch (et) {
    case 'd': case 'f': {
      double value = et == 'd' ? readElement<double>(p, i) : readElement<float>(p, i);
      // A byte view can supply any NaN payload, including payloads reserved for tagged values.
      return std::isnan(value) ? 0x7ff8000000000000ull : box(value);
    }
    case 'u': return box((double)readElement<uint32_t>(p, i));
    case 'i': return box((double)readElement<int32_t>(p, i));
    default: return box((double)p[i]);
  }
}
void put(char et, uint8_t* p, size_t i, V v) {  // checked
  if (!isNum(v)) ERR("@type cannot store %s in %s: it holds numbers", typeName(v), bufName(et));
  double d = num(v);
  if (et == 'd') return writeElement(p, i, d);
  if (et == 'f') return writeElement(p, i, (float)d);
  double lo = et == 'i' ? -2147483648.0 : 0, hi = et == 'u' ? 4294967295.0 : et == 'i' ? 2147483647.0 : 255;
  if (!(d >= lo && d <= hi && d == std::trunc(d)))
    ERR("@type cannot store %s in %s: it holds whole numbers from %.0f to %.0f", toStr(v).c_str(), bufName(et), lo, hi);
  if (et == 'u') writeElement(p, i, (uint32_t)d);
  else if (et == 'i') writeElement(p, i, (int32_t)d);
  else p[i] = (uint8_t)d;
}
size_t own(Buf* h, V i) {  // a parallel for's handle on a buffer its body writes: b[i] only at the iteration's i
  size_t at = whole(i, h->lentLength);
  if (num(i) != parAt)
    ERR("@parallel a parallel for's body writes this buffer, so it may reach it only at [i] (here i is %s, and the index %s)",
        toStr(box(parAt)).c_str(), toStr(i).c_str());
  return at;
}
size_t clamp(V v, size_t n, const char* fn) {  // as rt.cpp's clampIx
  if (!isNum(v)) ERR("@argument %s expects numbers, got %s", fn, typeName(v));
  double d = num(v);
  if (d != std::trunc(d)) ERR("@index %s: an index must be a whole number, got %g", fn, d);
  return d < 0 ? 0 : d > (double)n ? n : (size_t)d;
}

// f32s(n): n zeros; f32s(list) or f32s(buffer): its numbers, each checked as it is stored
template <char ET> V n_buf(V a) {
  if (isNum(a)) {
    double d = num(a);
    if (!(d >= 0 && d == std::trunc(d))) ERR("@argument %s() expects a length (a whole number, 0 or more), a list or a buffer, got %s", bufName(ET), toStr(a).c_str());
    return handle(alloc(ET, (size_t)d));
  }
  volatile V held = a;
  (void)held;
  if (is(a, K::List)) {
    auto& l = as<List>(a)->v();
    V h = handle(alloc(ET, l.size()));
    for (size_t i = 0; i < l.size(); i++) put(ET, as<Buf>(h)->p, i, l[i]);
    return h;
  }
  if (is(a, K::Buf)) {
    Buf* s = live(a);
    V h = handle(alloc(ET, s->n));
    for (size_t i = 0; i < s->n; i++) put(ET, as<Buf>(h)->p, i, bufGet(s, i));
    return h;
  }
  if (is(a, K::Vec)) {  // f32s(v): a vector's components
    V h = handle(alloc(ET, as<Vec>(a)->n()));
    for (int i = 0; i < as<Vec>(a)->n(); i++) put(ET, as<Buf>(h)->p, (size_t)i, box((double)as<Vec>(a)->c[i]));
    return h;
  }
  if (ET == 'b' && is(a, K::Str)) {  // u8s(s): its bytes, as they are
    std::string_view t = as<Str>(a)->sv();
    V h = handle(alloc(ET, t.size()));
    if (!t.empty()) memcpy(as<Buf>(h)->p, as<Str>(a)->s(), t.size());
    return h;
  }
  ERR("@argument %s() expects a length, a list%s or a buffer, got %s", bufName(ET), ET == 'b' ? ", a str" : "", typeName(a));
}
void repeatBytes(uint8_t* bytes, size_t filled, size_t length) {
  while (filled < length) {
    size_t count = std::min(filled, length - filled);
    memcpy(bytes + filled, bytes, count);
    filled += count;
  }
}
V b_fill(V b, V v, V at, V end) {  // b.fill(x, start?, end?) -> b
  Buf* h = live(b);
  size_t first = at == NIL ? 0 : clamp(at, h->n, "fill()");
  size_t last = end == NIL ? h->n : clamp(end, h->n, "fill()");
  touch(h);
  if (first >= last) return b;
  size_t count = last - first;
  size_t element = bufElem(h->et);
  uint8_t* bytes = h->p + first * element;
  put(h->et, bytes, 0, v);
  if (element == 1) memset(bytes + 1, bytes[0], count - 1);
  else if (element == 4 && count <= 64) {
    const uint32_t word = readElement<uint32_t>(bytes, 0);
    for (size_t i = 1; i < count; ++i) writeElement(bytes, i, word);
  } else repeatBytes(bytes, element, count * element);
  return b;
}
V b_fillStrided(V b, V v, V at, V end, V stride) {
  double distance = isNum(stride) ? num(stride) : 0;
  if (distance < 1 || !std::isfinite(distance) || distance != std::trunc(distance))
    ERR("@argument fillStrided(): stride must be a positive whole number");
  if (distance == 1) return b_fill(b, v, at, end);
  Buf* h = live(b);
  size_t first = at == NIL ? 0 : clamp(at, h->n, "fillStrided()");
  size_t last = end == NIL ? h->n : clamp(end, h->n, "fillStrided()");
  touch(h);
  if (first >= last) return b;
  size_t count = last - first;
  size_t step = (size_t)std::min(distance, double(count));
  size_t element = bufElem(h->et);
  uint8_t* bytes = h->p + first * element;
  put(h->et, bytes, 0, v);
  if (element == 4) {
    const uint32_t word = readElement<uint32_t>(bytes, 0);
    for (size_t i = step; i < count; i += step) writeElement(bytes, i, word);
  } else {
    for (size_t i = step; i < count; i += step) memcpy(bytes + i * element, bytes, element);
  }
  return b;
}
V b_fillPattern(V b, V pattern) {
  Buf* dst = live(b);
  if (!is(pattern, K::Buf)) ERR("@argument fillPattern() expects a buffer of the same type");
  const Buf* src = live(pattern);
  if (src->et != dst->et) ERR("@argument fillPattern() expects a buffer of the same type");
  if (dst->n && !src->n) ERR("@argument fillPattern() expects a nonempty pattern for a nonempty buffer");
  touch(dst);
  if (!dst->n) return b;
  size_t element = bufElem(dst->et), length = dst->n * element;
  size_t head = std::min(src->n, dst->n) * element;
  if (head == 1) memset(dst->p, src->p[0], length);
  else {
    memmove(dst->p, src->p, head);  // the pattern can overlap its destination
    repeatBytes(dst->p, head, length);
  }
  return b;
}
V b_copyTo(V b, V target, V from, V to, V count) {
  const Buf* src = live(b);
  if (!is(target, K::Buf)) ERR("@argument copyTo() expects a buffer of the same type");
  Buf* dst = live(target);
  if (src->et != dst->et) ERR("@argument copyTo() expects a buffer of the same type");
  auto index = [](V v, size_t limit, const char* label) {
    double n = isNum(v) ? num(v) : -1;
    if (!(n >= 0 && n <= (double)limit && n == std::trunc(n)))
      ERR("@argument copyTo(): %s must be a whole number from 0 to %zu", label, limit);
    return (size_t)n;
  };
  size_t start = index(from, src->n, "source offset");
  size_t stop = index(to, dst->n, "destination offset");
  size_t n = index(count, std::min(src->n - start, dst->n - stop), "element count");
  touch(dst);
  size_t elem = bufElem(src->et);
  if (n) memmove(dst->p + stop * elem, src->p + start * elem, n * elem);
  return target;
}
template<class T> bool allEqual(const Buf& b) {
  if (!b.n) return true;
  const T first = readElement<T>(b.p, 0);
  // Check a batch at a time so a dense comparison can use SIMD and still
  // bail early when the data varies.
  constexpr size_t batch = 128;
  size_t i = 0;
  for (size_t limit = b.n / batch * batch; i < limit; i += batch) {
    bool differs = false;
    for (size_t j = 0; j < batch; ++j) differs |= readElement<T>(b.p, i + j) != first;
    if (differs) return false;
  }
  for (; i < b.n; ++i) if (readElement<T>(b.p, i) != first) return false;
  return true;
}
V b_allEqual(V b) {
  const Buf& h = *live(b);
  switch (h.et) {
    case 'd': return boxb(allEqual<double>(h));
    case 'f': return boxb(allEqual<float>(h));
    case 'u': case 'i': return boxb(allEqual<uint32_t>(h));
    default: return boxb(allEqual<uint8_t>(h));
  }
}
V b_toList(V b) {
  volatile V held = b;
  (void)held;
  live(b);
  List* l = make<List>();
  Buf* h = as<Buf>(b);
  l->v().resize(h->n);
  for (size_t i = 0; i < h->n; i++) l->v()[i] = bufGet(h, i);
  return box(l);
}
V b_slice(V b, V a, V z) {  // a copy of b[a..z] (clamped), of b's type
  Buf* h = live(b);
  size_t i = clamp(a, h->n, "slice()"), j = clamp(z, h->n, "slice()"), e = bufElem(h->et);
  BufData* s = alloc(h->et, i < j ? j - i : 0);
  if (i < j) memcpy(s->d, h->p + i * e, (j - i) * e);
  return handle(s);
}
V b_text(V b) {  // b.text(): a str of b's bytes, as they are (no decoding)
  Buf* h = live(b);
  return box(newStr(std::string_view((const char*)h->p, h->n * bufElem(h->et))));
}
V b_bytes(V b) { Buf* h = live(b); return box((double)(h->n * bufElem(h->et))); }
V b_as(V b, V kind, V at, V length) {
  Buf* source = live(b);
  BufRef ref = bufView(b);
  char et = 0;
  for (char candidate : {'b', 'i', 'u', 'f', 'd'}) {
    Global* builtin = findGlobal(intern(bufName(candidate)));
    if (kind == box(builtin->o)) { et = candidate; break; }
  }
  if (!et) ERR("@argument as() expects a buffer constructor: u8s, i32s, u32s, f32s or f64s");
  size_t bytes = ref.length * bufElem(ref.et), elem = bufElem(et);
  auto count = [](V v, size_t limit, const char* what) {
    if (!isNum(v) || !(num(v) >= 0 && num(v) <= (double)limit && num(v) == std::trunc(num(v))))
      ERR("@argument as(): %s must be a whole number from 0 to %zu, got %s", what, limit, toStr(v, true).c_str());
    return (size_t)num(v);
  };
  size_t offset = at == NIL ? 0 : count(at, bytes, "byte offset");
  if ((ref.offset + offset) % elem) ERR("@argument as(): the start of a %s view must be aligned to %zu bytes", bufName(et), elem);
  size_t remaining = bytes - offset;
  if (length == NIL && remaining % elem)
    ERR("@argument as(): %zu bytes remain, which isn't a whole number of %s elements; pass the element count", remaining, bufName(et));
  size_t n = length == NIL ? remaining / elem : count(length, remaining / elem, "element count");
  if (n > (1ull << 31)) ERR("@argument as(): %zu elements is more than a buffer holds (2^31)", n);
  bool readonly = source->typed & FROZEN;
  bool frozen = source->frozenView || gcFrozen(source);
  ref.data->rc.fetch_add(1, std::memory_order_relaxed);
  V result = handle({ref.data, ref.offset + offset, n, et}, !readonly);
  if (readonly) obj(result)->typed |= FROZEN;
  as<Buf>(result)->frozenView = frozen;
  return result;
}
}  // namespace

Buf* newBuf(char et, size_t n) { return as<Buf>(handle(alloc(et, n))); }
V borrowHostBytes(uint8_t* bytes, size_t n) {
  if (n > (1ull << 31)) ERR("@host the borrowed buffer is larger than 2^31 bytes");
  static uint8_t empty;
  BufData* s = new BufData;
  s->et = 'b', s->n = n, s->d = n ? bytes : &empty, s->holder = isolateId(), s->borrowed = true;
  return handle(s);
}
const char* bufName(char et) { return et == 'd' ? "f64s" : et == 'f' ? "f32s" : et == 'u' ? "u32s" : et == 'i' ? "i32s" : "u8s"; }
V bufGet(const Buf* b, size_t i) { return read(b->et, b->p, i); }
V bufIndex(V b, V i) {
  Buf* h = as<Buf>(b);
  if (h->gone == AT) return read(h->et, h->p, own(h, i));
  h = live(b);
  return bufGet(h, whole(i, h->n));
}
V bufStore(V b, V i, V v) {
  Buf* h = as<Buf>(b);
  if (h->gone == AT) {
    size_t at = own(h, i);
    if (vm->txn) ERR("@parallel a parallel for's body can't write its buffer inside atomic { } (write it after the block)");
    return put(h->et, h->p, at, v), v;
  }
  h = live(b);
  return put(h->et, h->p, whole(i, h->n), v), v;
}
Buf* bufLive(V b) { return live(b); }
size_t bufLength(V b) {
  Buf* h = as<Buf>(b);
  return h->gone == AT || h->gone == AT_ALIAS ? h->lentLength : live(b)->n;
}
uint8_t* bufBytes(V b) { return live(b)->p; }
void bufFree(Obj* o) {
  Buf* b = (Buf*)o;
  unlink(b);
  release(std::exchange(b->s, nullptr));
}
void releaseHostBytes(V borrowed) {
  BufData* s = as<Buf>(borrowed)->s;
  s->rc.fetch_add(1, std::memory_order_relaxed);
  while (Buf* alias = s->handles) {
    bufFree(alias);
    alias->p = nullptr, alias->n = 0, alias->gone = HOST_EXPIRED;
  }
  release(s);
}
BufRef bufView(V v) {
  Buf* b = live(v);
  return {b->s, (size_t)(b->p - b->s->d), b->n, b->et};
}
BufRef bufTake(Obj* o) {
  Buf* b = live(box(o));
  if (b->s->borrowed) ERR("@host a buffer borrowed from a host call can't be sent to another isolate");
  if (o->typed & FROZEN) ERR("@parallel a parallel for's body can't send a buffer from outside it");
  if (vm->txn) ERR("@atomic a buffer can't be sent inside atomic { }: sending moves it, which can't be undone (send it after the block)");
  b->s->rc.fetch_add(1, std::memory_order_relaxed);
  BufRef ref = bufView(box(o));
  Locked lock(ref.data->transfer);
  ref.move = ref.data->move + 1;
  return ref;
}
void bufSent(Obj* o) {
  Buf* b = (Buf*)o;
  if (b->gone) return;  // another view in the message already moved this backing
  BufData* s = b->s;
  Locked lock(s->transfer);
  while (Buf* alias = s->handles) {
    bufFree(alias);
    alias->p = nullptr, alias->n = 0, alias->gone = SENT;
  }
  s->move++;
  s->holder = nullptr;
}
V bufGive(BufRef ref) {
  BufData* s = ref.data;
  const void* me = isolateId();
  bool claim;
  {
    Locked lock(s->transfer);
    claim = ref.move == s->move && (!s->holder || s->holder == me);
    if (claim) s->holder = me;
  }
  if (!claim)
    ERR("@send this buffer was already received by another isolate (a task's result holding one can be joined by one isolate)");
  s->rc.fetch_add(1, std::memory_order_relaxed);
  return handle(ref);
}
V bufElsewhere() {
  Buf* b = make<Buf>();
  b->gone = ELSEWHERE;
  return box(b);
}
void bufRelease(BufData* s) { release(s); }
bool bufEqual(const Buf* a, const Buf* b) {
  return a->s && a->s == b->s && a->p == b->p && a->et == b->et
         && (a->gone ? a->lentLength : a->n) == (b->gone ? b->lentLength : b->n);
}
static bool overlaps(BufRef a, BufRef b) {
  return a.data == b.data && a.length && b.length && a.offset < b.offset + b.length * bufElem(b.et)
         && b.offset < a.offset + a.length * bufElem(a.et);
}
bool bufParallelCompatible(BufRef a, BufRef b) {
  return !overlaps(a, b) || (a.offset == b.offset && bufElem(a.et) == bufElem(b.et));
}
BufRef bufShare(Obj* o, const std::vector<BufRef>& writes) {
  BufRef ref = bufView(box(o));
  if (ref.data->borrowed) ERR("@host a buffer borrowed from a host call can't be shared with parallel iterations");
  ref.access = READONLY;
  for (BufRef w : writes) {
    if (!overlaps(ref, w)) continue;
    if (!bufParallelCompatible(ref, w)) {
      ref.access = AT_ALIAS;
      break;
    }
    ref.access = AT;
  }
  ref.data->rc.fetch_add(1, std::memory_order_relaxed);
  return ref;
}
V bufLend(BufRef ref) {
  ref.data->rc.fetch_add(1, std::memory_order_relaxed);
  V result = handle(ref, false);
  Buf* b = as<Buf>(result);
  if (ref.access == READONLY) b->typed |= FROZEN;
  else {
    b->gone = ref.access;
    b->lentLength = b->n;
    b->n = 0;  // compiled indexing takes the checked path
  }
  return result;
}
void bufInit() {
  native<n_buf<'d'>>("f64s"), native<n_buf<'f'>>("f32s"), native<n_buf<'u'>>("u32s"), native<n_buf<'i'>>("i32s"), native<n_buf<'b'>>("u8s");
  method<b_fill>(K::Buf, intern("fill"), 2), method<b_fillStrided>(K::Buf, intern("fillStrided")),
      method<b_fillPattern>(K::Buf, intern("fillPattern")), method<b_copyTo>(K::Buf, intern("copyTo")),
      method<b_allEqual>(K::Buf, intern("allEqual")),
      method<b_toList>(K::Buf, intern("toList")), method<b_slice>(K::Buf, intern("slice")),
      method<b_bytes>(K::Buf, intern("bytes")), method<b_text>(K::Buf, intern("text"));
  method<b_as>(K::Buf, intern("as"), 2);
}
