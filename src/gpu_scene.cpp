// Ray scenes: gpuScene builds one of triangles (meshes, placed by instances), packed in words a GPU reads; the CPU's
// rayScene methods (gpu_eval.cpp) walk them here, and a GPU without ray queries walks them in the WGSL gpuSceneWgsl
// gives std/gpu, step for step the same in f32 (a GPU may fuse a multiply and an add, so a hit's t may differ in its last
// bits, and a ray grazing an edge go either way). The words are this file's alone: a better structure changes them, the
// builder and both walks together, and nothing else.
//
// The words, as vec4u (4 words; an address is a vec4's index): a header {FUTS, version, the top's root, instances}; each
// instance {its world-to-object rows (3 vec4f), {its mesh's root, mask, id, index}}; boxes, a node each {lo.xyz, first},
// {hi.xyz, count}: count 0 an inner node, its children at first and first + 2 (nodes), else a leaf of count items from
// first (the top's: instances; a mesh's: triangles); and each triangle {a.xyz, its index in its mesh}, {b - a}, {c - a}.
// The top's boxes hold the instances (each its mesh's box, placed), a mesh's its triangles; both split by the surface
// area heuristic over 16 bins, at most 48 deep (so the walk's stack of 64 holds a path down).
#include "fut.h"
#include "gpu_ir.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
using W = uint32_t;
const W MAGIC = 0x53545546, VERSION = 1;  // "FUTS"
const int LEAF = 4, DEPTH = 48, BINS = 16;
inline float F(W w) { return std::bit_cast<float>(w); }
inline W B(float f) { return std::bit_cast<W>(f); }

struct Box {
  float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY};
  void add(const float* p) { for (int k = 0; k < 3; k++) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]); }
  void add(const Box& b) { if (b.lo[0] <= b.hi[0]) add(b.lo), add(b.hi); }
  float area() const {
    if (lo[0] > hi[0]) return 0;
    float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
    return x * y + y * z + z * x;
  }
};
struct Item { Box box; float c[3]; W ref; };
struct Node { Box box; W first = 0, count = 0; };  // count 0: inner, children nodes[first], nodes[first + 1]; else items [first, first + count)

// a tree over items (reordered so each leaf's are together), its root nodes[0]
struct Tree {
  std::vector<Node> nodes;
  std::vector<Item>& items;
  int leaf;
  Tree(std::vector<Item>& it, int leaf) : items(it), leaf(leaf) {
    if (items.empty()) return;
    nodes.push_back({});
    build(0, 0, (W)items.size(), 0);
  }
  void build(size_t at, W begin, W end, int depth) {
    Box box, cb;
    for (W i = begin; i < end; i++) box.add(items[i].box), cb.add(items[i].c);
    nodes[at].box = box;
    W n = end - begin;
    if (n <= (W)leaf || depth >= DEPTH) { nodes[at].first = begin, nodes[at].count = n; return; }
    int axis = 0;
    for (int k = 1; k < 3; k++) if (cb.hi[k] - cb.lo[k] > cb.hi[axis] - cb.lo[axis]) axis = k;
    float lo = cb.lo[axis], ext = cb.hi[axis] - cb.lo[axis];
    W mid = begin + n / 2;
    if (ext > 0) {  // the cheapest of the 15 places between 16 bins: each side's area times its count
      Box bins[BINS];
      W counts[BINS] = {};
      auto binOf = [&](const Item& it) { return std::min(BINS - 1, (int)((it.c[axis] - lo) / ext * BINS)); };
      for (W i = begin; i < end; i++) { int b = binOf(items[i]); bins[b].add(items[i].box), counts[b]++; }
      float right[BINS];
      Box acc;
      W cnt = 0;
      for (int b = BINS - 1; b > 0; b--) acc.add(bins[b]), cnt += counts[b], right[b] = acc.area() * (float)cnt;
      acc = Box(), cnt = 0;
      float best = INFINITY;
      int split = -1;
      for (int b = 0; b < BINS - 1; b++) {
        acc.add(bins[b]), cnt += counts[b];
        float cost = acc.area() * (float)cnt + right[b + 1];
        if (cnt > 0 && cnt < n && cost < best) best = cost, split = b + 1;
      }
      if (split > 0) {
        auto m = std::partition(items.begin() + begin, items.begin() + end, [&](const Item& it) { return binOf(it) < split; });
        mid = (W)(m - items.begin());
      }
    }
    if (mid == begin || mid == end || ext <= 0) {  // their centers at one place: halves, along the axis
      mid = begin + n / 2;
      std::nth_element(items.begin() + begin, items.begin() + mid, items.begin() + end, [&](const Item& a, const Item& b) { return a.c[axis] < b.c[axis]; });
    }
    W first = (W)nodes.size();
    nodes.push_back({}), nodes.push_back({});
    nodes[at].first = first, nodes[at].count = 0;
    build(first, begin, mid, depth + 1);
    build(first + 1, mid, end, depth + 1);
  }
};

double numOf(V v, const char* what) {
  if (!isNum(v)) ERR("@argument gpuScene: %s is a number, got %s", what, typeName(v));
  return num(v);
}
V fieldNamed(V m, const char* name) {
  V f;
  bool method = false;
  return fieldOf(m, intern(name), &f, &method) && !method ? f : NIL;
}
void point(V p, float* out, const char* what) {
  if (!is(p, K::Buf) || as<Buf>(p)->et != 'f' || as<Buf>(p)->n != 3) ERR("@argument gpuScene: %s is a vec3f, got %s", what, typeName(p));
  memcpy(out, bufLive(p)->p, 12);
  for (int k = 0; k < 3; k++) if (!std::isfinite(out[k])) ERR("@argument gpuScene: %s isn't finite", what);
}
struct Mesh { std::vector<float> tri; };  // 9 floats a triangle: a, b, c
// a mesh: a list of triangles ([a, b, c] or {a, b, c}, vec3fs), or {positions: f32s (x y z each), indices: u32s (3 a
// triangle; left out: the positions' own order)}
Mesh meshOf(V m) {
  Mesh out;
  if (is(m, K::List)) {
    for (V t : as<List>(m)->v()) {
      float p[9];
      if (is(t, K::List) && as<List>(t)->v().size() == 3) for (int i = 0; i < 3; i++) point(as<List>(t)->v()[i], p + 3 * i, "a triangle's corner");
      else if (is(t, K::Map)) point(fieldNamed(t, "a"), p, "a triangle's a"), point(fieldNamed(t, "b"), p + 3, "a triangle's b"), point(fieldNamed(t, "c"), p + 6, "a triangle's c");
      else ERR("@argument gpuScene: a triangle is [a, b, c] or {a, b, c}, its corners vec3fs, got %s", typeName(t));
      out.tri.insert(out.tri.end(), p, p + 9);
    }
    return out;
  }
  V pos = is(m, K::Map) ? fieldNamed(m, "positions") : NIL;
  if (!is(pos, K::Buf) || as<Buf>(pos)->et != 'f' || as<Buf>(pos)->n % 3)
    ERR("@argument gpuScene: a mesh is a list of triangles, or {positions: f32s (x, y, z each), indices: u32s}, got %s", typeName(m));
  Buf* pb = bufLive(pos);
  const float* ps = (const float*)pb->p;
  size_t nv = pb->n / 3;
  for (size_t i = 0; i < pb->n; i++) if (!std::isfinite(ps[i])) ERR("@argument gpuScene: a mesh's positions[%ld] isn't finite", (long)i);
  V ix = fieldNamed(m, "indices");
  std::vector<W> idx;
  if (ix == NIL) for (size_t i = 0; i < nv; i++) idx.push_back((W)i);
  else {
    if (!is(ix, K::Buf) || as<Buf>(ix)->et != 'u') ERR("@argument gpuScene: a mesh's indices are a u32s, got %s", typeName(ix));
    Buf* ib = bufLive(ix);
    idx.assign((const W*)ib->p, (const W*)ib->p + ib->n);
  }
  if (idx.size() % 3) ERR("@argument gpuScene: a mesh's indices are 3 a triangle, and it has %ld", (long)idx.size());
  for (W i : idx) {
    if (i >= nv) ERR("@argument gpuScene: a mesh's index %ld is past its %ld positions", (long)i, (long)nv);
    out.tri.insert(out.tri.end(), ps + 3 * i, ps + 3 * i + 3);
  }
  return out;
}
struct Instance { W mesh, mask, id; double m[12]; };  // m: object-to-world rows (3 x 4)

// the words of meshes placed by instances
std::vector<W> pack(const std::vector<Mesh>& meshes, const std::vector<Instance>& insts, size_t& nodes) {
  std::vector<std::vector<Item>> mitems(meshes.size());
  std::vector<Tree> trees;
  trees.reserve(meshes.size());
  for (size_t i = 0; i < meshes.size(); i++) {
    const auto& t = meshes[i].tri;
    for (size_t k = 0; k < t.size() / 9; k++) {
      Item it;
      for (int c = 0; c < 3; c++) it.box.add(&t[9 * k + 3 * c]);
      for (int a = 0; a < 3; a++) it.c[a] = (t[9 * k + a] + t[9 * k + 3 + a] + t[9 * k + 6 + a]) / 3;
      it.ref = (W)k;
      mitems[i].push_back(it);
    }
    trees.emplace_back(mitems[i], LEAF);
  }
  std::vector<Item> titems;  // the instances of meshes with triangles, each its mesh's box placed in the world
  for (size_t i = 0; i < insts.size(); i++) {
    const Tree& t = trees[insts[i].mesh];
    if (t.nodes.empty()) continue;
    Item it;
    const Box& b = t.nodes[0].box;
    const double* m = insts[i].m;
    for (int c = 0; c < 8; c++) {
      double p[3] = {c & 1 ? b.hi[0] : b.lo[0], c & 2 ? b.hi[1] : b.lo[1], c & 4 ? b.hi[2] : b.lo[2]};
      float w[3];
      for (int r = 0; r < 3; r++) w[r] = (float)(m[4 * r] * p[0] + m[4 * r + 1] * p[1] + m[4 * r + 2] * p[2] + m[4 * r + 3]);
      it.box.add(w);
    }
    for (int k = 0; k < 3; k++) {  // a little wider, so rounding as the walk places the ray misses nothing at its edges
      float pad = (it.box.hi[k] - it.box.lo[k]) * 1e-5f + 1e-6f * std::max(std::fabs(it.box.lo[k]), std::fabs(it.box.hi[k]));
      it.box.lo[k] -= pad, it.box.hi[k] += pad;
      it.c[k] = (it.box.lo[k] + it.box.hi[k]) / 2;
    }
    it.ref = (W)i;
    titems.push_back(it);
  }
  Tree top(titems, 1);
  // addresses: the header, the placed instances (in the top's leaves' order), the top's nodes, then each mesh's nodes
  // and triangles
  W at = 1 + 4 * (W)titems.size();
  W topAt = at;
  at += 2 * (W)top.nodes.size();
  std::vector<W> meshAt(meshes.size()), triAt(meshes.size());
  nodes = top.nodes.size();
  for (size_t i = 0; i < meshes.size(); i++) {
    meshAt[i] = at, at += 2 * (W)trees[i].nodes.size();
    triAt[i] = at, at += 3 * (W)mitems[i].size();
    nodes += trees[i].nodes.size();
  }
  std::vector<W> w(4 * (size_t)at);
  w[0] = MAGIC, w[1] = VERSION, w[2] = topAt, w[3] = (W)titems.size();
  for (size_t j = 0; j < titems.size(); j++) {  // world-to-object: the inverse of its rows
    size_t i = titems[j].ref;
    const double* m = insts[i].m;
    double a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], k = m[10];
    double det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
    double inv[9] = {(e * k - f * h) / det, (c * h - b * k) / det, (b * f - c * e) / det,
                     (f * g - d * k) / det, (a * k - c * g) / det, (c * d - a * f) / det,
                     (d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det};
    W* r = &w[4 * (1 + 4 * j)];
    for (int row = 0; row < 3; row++) {
      double t = -(inv[3 * row] * m[3] + inv[3 * row + 1] * m[7] + inv[3 * row + 2] * m[11]);
      for (int col = 0; col < 3; col++) r[4 * row + col] = B((float)inv[3 * row + col]);
      r[4 * row + 3] = B((float)t);
    }
    r[12] = meshAt[insts[i].mesh], r[13] = insts[i].mask, r[14] = insts[i].id, r[15] = (W)i;
  }
  auto node = [&](W base, const Node& n, W child, W item, int itemSize) {  // base: its address
    W* p = &w[4 * (size_t)base];
    for (int k = 0; k < 3; k++) p[k] = B(n.box.lo[k]), p[4 + k] = B(n.box.hi[k]);
    p[3] = n.count ? item + itemSize * n.first : child + 2 * n.first;
    p[7] = n.count;
  };
  for (size_t i = 0; i < top.nodes.size(); i++) node(topAt + 2 * (W)i, top.nodes[i], topAt, 1, 4);
  for (size_t i = 0; i < meshes.size(); i++) {
    for (size_t j = 0; j < trees[i].nodes.size(); j++) node(meshAt[i] + 2 * (W)j, trees[i].nodes[j], meshAt[i], triAt[i], 3);
    const auto& t = meshes[i].tri;
    for (size_t j = 0; j < mitems[i].size(); j++) {
      W k = mitems[i][j].ref;
      W* p = &w[4 * (size_t)(triAt[i] + 3 * j)];
      for (int c = 0; c < 3; c++) {
        p[c] = B(t[9 * k + c]);
        p[4 + c] = B(t[9 * k + 3 + c] - t[9 * k + c]);
        p[8 + c] = B(t[9 * k + 6 + c] - t[9 * k + c]);
      }
      p[3] = k;
    }
  }
  return w;
}

// gpuScene(triangles | {meshes: [mesh], instances: [{mesh, transform, mask, id}]}): a scene for a group's rayScene,
// {words: u32s (its packed form), meshes, instances, triangles, nodes}. An instance places meshes[mesh] by transform (a
// mat4x4f, affine; left out: as it is), seen by rays whose mask shares a bit with its mask (0..255, 255 when left out),
// a hit on it giving id (below 2^24, its index when left out). instances left out: each mesh once, as it is.
V n_gpuScene(V d) {
  std::vector<Mesh> meshes;
  std::vector<Instance> insts;
  auto identity = [](Instance& in) { double m[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; memcpy(in.m, m, sizeof m); };
  if (is(d, K::List)) {  // one mesh, as it is
    meshes.push_back(meshOf(d));
    Instance in{0, 255, 0, {}};
    identity(in);
    insts.push_back(in);
  } else if (is(d, K::Map)) {
    V ms = fieldNamed(d, "meshes");
    if (!is(ms, K::List)) ERR("@argument gpuScene: meshes is a list of meshes (each a list of triangles, or {positions, indices}), got %s", typeName(ms));
    for (V m : as<List>(ms)->v()) meshes.push_back(meshOf(m));
    V is_ = fieldNamed(d, "instances");
    if (is_ != NIL && !is(is_, K::List)) ERR("@argument gpuScene: instances is a list of {mesh, transform, mask, id}, got %s", typeName(is_));
    if (is_ == NIL)
      for (size_t i = 0; i < meshes.size(); i++) { Instance in{(W)i, 255, (W)i, {}}; identity(in); insts.push_back(in); }
    else
      for (V x : as<List>(is_)->v()) {
        if (!is(x, K::Map)) ERR("@argument gpuScene: an instance is {mesh, transform, mask, id}, got %s", typeName(x));
        Instance in{0, 255, (W)insts.size(), {}};
        double mi = numOf(fieldNamed(x, "mesh"), "an instance's mesh");
        if (mi < 0 || mi >= (double)meshes.size() || mi != std::floor(mi)) ERR("@argument gpuScene: an instance's mesh is an index of meshes (of %ld), got %g", (long)meshes.size(), mi);
        in.mesh = (W)mi;
        if (V m = fieldNamed(x, "mask"); m != NIL) {
          double v = numOf(m, "an instance's mask");
          if (v < 0 || v > 255 || v != std::floor(v)) ERR("@argument gpuScene: an instance's mask is 0..255 (8 bits, as a GPU's), got %g", v);
          in.mask = (W)v;
        }
        if (V m = fieldNamed(x, "id"); m != NIL) {
          double v = numOf(m, "an instance's id");
          if (v < 0 || v >= 16777216 || v != std::floor(v)) ERR("@argument gpuScene: an instance's id is a whole number below 2^24 (as a GPU's), got %g", v);
          in.id = (W)v;
        }
        V t = fieldNamed(x, "transform");
        if (t == NIL) identity(in);
        else {
          if (!is(t, K::List) || as<List>(t)->v().size() != 4) ERR("@argument gpuScene: an instance's transform is a mat4x4f (4 columns), got %s", typeName(t));
          for (int c = 0; c < 4; c++) {
            V col = as<List>(t)->v()[c];
            if (!is(col, K::Buf) || as<Buf>(col)->et != 'f' || as<Buf>(col)->n != 4) ERR("@argument gpuScene: an instance's transform is a mat4x4f (4 columns of 4), got %s", typeName(col));
            const float* p = (const float*)bufLive(col)->p;
            for (int r = 0; r < 3; r++) in.m[4 * r + c] = p[r];
          }
          const double* m = in.m;
          double det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
          if (!(std::fabs(det) > 1e-30)) ERR("@argument gpuScene: instance %ld's transform flattens it (no inverse)", (long)insts.size());
        }
        insts.push_back(in);
      }
  } else ERR("@argument gpuScene: a scene is a list of triangles, or {meshes, instances}, got %s", typeName(d));
  size_t nodes = 0, tris = 0;
  for (auto& m : meshes) tris += m.tri.size() / 9;
  std::vector<W> words = pack(meshes, insts, nodes);
  Buf* b = newBuf('u', words.size());
  volatile V keep[2] = {box(b)};
  (void)keep;
  memcpy(b->p, words.data(), 4 * words.size());
  Map* m = make<Map>();
  keep[1] = box(m);
  mapPut(m, "words", box(b));
  mapPut(m, "meshes", box((double)meshes.size())), mapPut(m, "instances", box((double)insts.size()));
  mapPut(m, "triangles", box((double)tris)), mapPut(m, "nodes", box((double)nodes));
  return box(m);
}

// ---- the walk: the same steps as WALK's below, in f32 ----
struct P3 { float x, y, z; };
inline P3 sub(P3 a, P3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline P3 cross(P3 a, P3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float dot(P3 a, P3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float mn(float a, float b) { return a < b ? a : b; }
inline float mx(float a, float b) { return a > b ? a : b; }
inline float away(float d) { return std::fabs(d) < 1e-20f ? (d < 0 ? -1e-20f : 1e-20f) : d; }  // (no direction's part 0)
inline P3 invOf(P3 d) { return {1 / away(d.x), 1 / away(d.y), 1 / away(d.z)}; }
struct Walk {
  const W* w;
  size_t n;  // vec4s
  std::string err;
  const W* at(W a, W k) {  // vec4 a and the k after it, if it has them
    if ((size_t)a + k > n) { err = "its words end before a part they point to (they are gpuScene's words, unchanged?)"; return nullptr; }
    return w + 4 * (size_t)a;
  }
  P3 v3(const W* p) { return {F(p[0]), F(p[1]), F(p[2])}; }
  float box(const W* p, P3 o, P3 inv, float near, float far) {  // where the ray enters the node's box, or -1
    P3 lo = v3(p), hi = v3(p + 4);
    P3 a = {(lo.x - o.x) * inv.x, (lo.y - o.y) * inv.y, (lo.z - o.z) * inv.z};
    P3 b = {(hi.x - o.x) * inv.x, (hi.y - o.y) * inv.y, (hi.z - o.z) * inv.z};
    P3 nn = {mn(a.x, b.x), mn(a.y, b.y), mn(a.z, b.z)}, ff = {mx(a.x, b.x), mx(a.y, b.y), mx(a.z, b.z)};
    float t0 = mx(mx(nn.x, nn.y), mx(nn.z, near)), t1 = mn(mn(ff.x, ff.y), mn(ff.z, far));
    return t0 <= t1 ? t0 : -1.0f;
  }
};
}  // namespace

namespace gpu {
std::string sceneTrace(const uint32_t* words, size_t nw, const uint32_t* ray, uint32_t mask, bool any, uint32_t* out) {
  Walk wk{words, nw / 4, ""};
  P3 o = {F(ray[0]), F(ray[1]), F(ray[2])}, d = {F(ray[3]), F(ray[4]), F(ray[5])};
  float tmin = mx(F(ray[6]), 0.0f), best = F(ray[7]);
  bool hit = false, front = false;
  float bu = 0, bv = 0;
  W inst = 0, id = 0, tri = 0;
  auto done = [&]() {
    if (any) { out[0] = hit; return; }
    out[0] = hit, out[1] = B(best), out[2] = B(bu), out[3] = B(bv), out[4] = front, out[5] = inst, out[6] = id, out[7] = tri;
  };
  const W* h = wk.at(0, 1);
  if (!h || h[0] != MAGIC) return "its words aren't a scene's (gpuScene's)";
  if (h[1] != VERSION) return "its words are another version's (made by another fut's gpuScene)";
  if (h[3] == 0) { done(); return ""; }
  P3 inv = invOf(d);
  W stack[64], top = 0, sub_[64];
  stack[top++] = h[2];
  while (top > 0) {
    const W* nd = wk.at(stack[--top], 2);
    if (!nd) return wk.err;
    if (wk.box(nd, o, inv, tmin, best) < 0) continue;
    if (nd[7] == 0) {
      const W* l = wk.at(nd[3], 2);
      const W* r = wk.at(nd[3] + 2, 2);
      if (!l || !r) return wk.err;
      float tl = wk.box(l, o, inv, tmin, best), tr = wk.box(r, o, inv, tmin, best);
      if (top + 2 > 64) return "its tree is deeper than a walk's stack (gpuScene's?)";
      if (tl >= 0 && tr >= 0) {  // both: the farther first, so the nearer comes off the stack next
        bool lnear = tl <= tr;
        stack[top++] = lnear ? nd[3] + 2 : nd[3];
        stack[top++] = lnear ? nd[3] : nd[3] + 2;
      } else if (tl >= 0) stack[top++] = nd[3];
      else if (tr >= 0) stack[top++] = nd[3] + 2;
      continue;
    }
    for (W k = 0; k < nd[7]; k++) {  // its instances: the ray in each's mesh's space (t the same: dir isn't normalized)
      const W* m = wk.at(nd[3] + 4 * k, 4);
      if (!m) return wk.err;
      if ((m[13] & mask) == 0) continue;
      P3 r0 = wk.v3(m), r1 = wk.v3(m + 4), r2 = wk.v3(m + 8);
      P3 mo = {dot(r0, o) + F(m[3]), dot(r1, o) + F(m[7]), dot(r2, o) + F(m[11])};
      P3 md = {dot(r0, d), dot(r1, d), dot(r2, d)};
      P3 minv = invOf(md);
      W st = 0;
      sub_[st++] = m[12];
      while (st > 0) {
        const W* b = wk.at(sub_[--st], 2);
        if (!b) return wk.err;
        if (wk.box(b, mo, minv, tmin, best) < 0) continue;
        if (b[7] == 0) {
          const W* l = wk.at(b[3], 2);
          const W* r = wk.at(b[3] + 2, 2);
          if (!l || !r) return wk.err;
          float tl = wk.box(l, mo, minv, tmin, best), tr = wk.box(r, mo, minv, tmin, best);
          if (st + 2 > 64) return "its tree is deeper than a walk's stack (gpuScene's?)";
          if (tl >= 0 && tr >= 0) {
            bool lnear = tl <= tr;
            sub_[st++] = lnear ? b[3] + 2 : b[3];
            sub_[st++] = lnear ? b[3] : b[3] + 2;
          } else if (tl >= 0) sub_[st++] = b[3];
          else if (tr >= 0) sub_[st++] = b[3] + 2;
          continue;
        }
        for (W j = 0; j < b[7]; j++) {  // its triangles (Moller and Trumbore's test)
          const W* t = wk.at(b[3] + 3 * j, 3);
          if (!t) return wk.err;
          P3 a = wk.v3(t), e1 = wk.v3(t + 4), e2 = wk.v3(t + 8);
          P3 p = cross(md, e2);
          float det = dot(e1, p);
          if (std::fabs(det) < 1e-30f) continue;
          float id_ = 1 / det;
          P3 s = sub(mo, a);
          float u = dot(s, p) * id_;
          if (u < 0 || u > 1) continue;
          P3 q = cross(s, e1);
          float v = dot(md, q) * id_;
          if (v < 0 || u + v > 1) continue;
          float t_ = dot(e2, q) * id_;
          if (!(t_ > tmin && t_ < best)) continue;
          hit = true, best = t_, bu = u, bv = v, front = det > 0, inst = m[15], id = m[14], tri = t[3];
          if (any) { done(); return ""; }
        }
      }
    }
  }
  done();
  return "";
}
}  // namespace gpu

namespace {
// The walk in WGSL, for a scene whose words are the storage buffer $S (std/gpu's, where the device has no ray queries):
// fut_scene_trace__$S(ray, mask) and fut_scene_occluded__$S(ray, mask), as sceneTrace's steps
const char* const WALK = R"(@group($G) @binding($B) var<storage, read> $S: array<vec4u>;
fn fut_scene_box__$S(a: u32, o: vec3f, inv: vec3f, near: f32, far: f32) -> f32 {
  let lo = bitcast<vec3f>($S[a].xyz);
  let hi = bitcast<vec3f>($S[a + 1u].xyz);
  let x = (lo - o) * inv;
  let y = (hi - o) * inv;
  let n = min(x, y);
  let f = max(x, y);
  let t0 = max(max(n.x, n.y), max(n.z, near));
  let t1 = min(min(f.x, f.y), min(f.z, far));
  return select(-1.0, t0, t0 <= t1);
}
fn fut_scene_away__$S(d: f32) -> f32 { return select(d, select(1e-20, -1e-20, d < 0.0), abs(d) < 1e-20); }
fn fut_scene_inv__$S(d: vec3f) -> vec3f { return vec3f(1.0 / fut_scene_away__$S(d.x), 1.0 / fut_scene_away__$S(d.y), 1.0 / fut_scene_away__$S(d.z)); }
fn fut_scene_dot__$S(a: vec3f, b: vec3f) -> f32 { return a.x * b.x + a.y * b.y + a.z * b.z; }
fn fut_scene_cross__$S(a: vec3f, b: vec3f) -> vec3f { return vec3f(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
fn fut_scene_walk__$S(r: Ray, mask: u32, anyHit: bool) -> RayHit {
  var res = RayHit(false, r.tmax, 0.0, 0.0, false, 0u, 0u, 0u);
  let h = $S[0];
  if (h.w == 0u) { return res; }
  let o = r.origin;
  let d = r.dir;
  let tmin = max(r.tmin, 0.0);
  let inv = fut_scene_inv__$S(d);
  var stack: array<u32, 64>;
  var sub: array<u32, 64>;
  var top = 0u;
  stack[0] = h.z;
  top = 1u;
  while (top > 0u) {
    top = top - 1u;
    let na = stack[top];
    if (fut_scene_box__$S(na, o, inv, tmin, res.t) < 0.0) { continue; }
    let nd = $S[na + 1u];
    let first = $S[na].w;
    if (nd.w == 0u) {
      let tl = fut_scene_box__$S(first, o, inv, tmin, res.t);
      let tr = fut_scene_box__$S(first + 2u, o, inv, tmin, res.t);
      if (tl >= 0.0 && tr >= 0.0) {
        let lnear = tl <= tr;
        stack[top] = select(first, first + 2u, lnear);
        stack[top + 1u] = select(first + 2u, first, lnear);
        top = top + 2u;
      } else if (tl >= 0.0) {
        stack[top] = first;
        top = top + 1u;
      } else if (tr >= 0.0) {
        stack[top] = first + 2u;
        top = top + 1u;
      }
      continue;
    }
    for (var k = 0u; k < nd.w; k = k + 1u) {
      let ma = first + 4u * k;
      let mi = $S[ma + 3u];
      if ((mi.y & mask) == 0u) { continue; }
      let r0 = bitcast<vec4f>($S[ma]);
      let r1 = bitcast<vec4f>($S[ma + 1u]);
      let r2 = bitcast<vec4f>($S[ma + 2u]);
      let mo = vec3f(fut_scene_dot__$S(r0.xyz, o) + r0.w, fut_scene_dot__$S(r1.xyz, o) + r1.w, fut_scene_dot__$S(r2.xyz, o) + r2.w);
      let md = vec3f(fut_scene_dot__$S(r0.xyz, d), fut_scene_dot__$S(r1.xyz, d), fut_scene_dot__$S(r2.xyz, d));
      let minv = fut_scene_inv__$S(md);
      var st = 1u;
      sub[0] = mi.x;
      while (st > 0u) {
        st = st - 1u;
        let ba = sub[st];
        if (fut_scene_box__$S(ba, mo, minv, tmin, res.t) < 0.0) { continue; }
        let bd = $S[ba + 1u];
        let bf = $S[ba].w;
        if (bd.w == 0u) {
          let tl = fut_scene_box__$S(bf, mo, minv, tmin, res.t);
          let tr = fut_scene_box__$S(bf + 2u, mo, minv, tmin, res.t);
          if (tl >= 0.0 && tr >= 0.0) {
            let lnear = tl <= tr;
            sub[st] = select(bf, bf + 2u, lnear);
            sub[st + 1u] = select(bf + 2u, bf, lnear);
            st = st + 2u;
          } else if (tl >= 0.0) {
            sub[st] = bf;
            st = st + 1u;
          } else if (tr >= 0.0) {
            sub[st] = bf + 2u;
            st = st + 1u;
          }
          continue;
        }
        for (var j = 0u; j < bd.w; j = j + 1u) {
          let ta = bf + 3u * j;
          let t0 = $S[ta];
          let a = bitcast<vec3f>(t0.xyz);
          let e1 = bitcast<vec3f>($S[ta + 1u].xyz);
          let e2 = bitcast<vec3f>($S[ta + 2u].xyz);
          let p = fut_scene_cross__$S(md, e2);
          let det = fut_scene_dot__$S(e1, p);
          if (abs(det) < 1e-30) { continue; }
          let id = 1.0 / det;
          let s = mo - a;
          let u = fut_scene_dot__$S(s, p) * id;
          if (u < 0.0 || u > 1.0) { continue; }
          let q = fut_scene_cross__$S(s, e1);
          let v = fut_scene_dot__$S(md, q) * id;
          if (v < 0.0 || u + v > 1.0) { continue; }
          let t = fut_scene_dot__$S(e2, q) * id;
          if (!(t > tmin && t < res.t)) { continue; }
          res = RayHit(true, t, u, v, det > 0.0, mi.w, mi.z, t0.w);
          if (anyHit) { return res; }
        }
      }
    }
  }
  return res;
}
fn fut_scene_trace__$S(r: Ray, mask: u32) -> RayHit { return fut_scene_walk__$S(r, mask, false); }
fn fut_scene_occluded__$S(r: Ray, mask: u32) -> bool { return fut_scene_walk__$S(r, mask, true).hit; }
)";

// gpuSceneWgsl(id, group, binding): the WGSL of a rayScene's methods where the device has no ray queries (std/gpu's):
// its scene's words a read-only storage buffer at that group and binding, walked as the CPU walks them
V n_gpuSceneWgsl(V id, V group, V binding) {
  if (!is(id, K::Str) || !isNum(group) || !isNum(binding)) ERR("@argument gpuSceneWgsl(id, group, binding): a WGSL name and two numbers");
  std::string s = WALK, name(strViewArg(id, "gpuSceneWgsl", "id"));
  for (auto [k, v] : {std::pair<std::string, std::string>{"$S", name}, {"$G", std::to_string((long)num(group))}, {"$B", std::to_string((long)num(binding))}})
    for (size_t p; (p = s.find(k)) != std::string::npos;) s.replace(p, k.size(), v);
  return box(newStr(s));
}
}  // namespace

void gpuSceneInit() { native<n_gpuScene>("gpuScene"), native<n_gpuSceneWgsl>("gpuSceneWgsl"); }
