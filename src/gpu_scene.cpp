// Ray scenes, in the levels GPUs trace them in: a geometry (gpuGeometry: a bottom level, a BLAS) of triangles, or of
// clusters (gpuCluster: up to 256 triangles each, built once and gathered quickly, as CLASes are); and a scene
// (gpuScene: the top level, a TLAS) of instances placing geometries. Each is packed in words a GPU reads; the CPU's
// rayScene methods (gpu_eval.cpp) walk them here, and a GPU without ray queries walks them in the WGSL gpuSceneWgsl gives
// std/gpu, step for step the same in f32 (a GPU may fuse a multiply and an add, so a hit's t may differ in its last
// bits, and a ray grazing an edge go either way). The words are this file's alone: a better structure changes them, its
// builder and both walks together, and nothing else. Each geometry says its kind and structure, so others (voxels in a
// sparse octree, ...) can sit beside triangles in a BVH, each walked its own way.
//
// The words, as vec4u (4 words; an address is a vec4's index):
//  - a geometry's (and a cluster's), its addresses its own (from its start): a header {kind, structure, root, triangles},
//    {lo.xyz, nodes}, {hi.xyz, 0}; then its nodes, each {lo.xyz, first}, {hi.xyz, count} (count 0: inner, its children
//    at first and first + 2; else a leaf of count triangles from first); then its triangles, each {a.xyz, its index in
//    the geometry}, {b - a}, {c - a}. A geometry of clusters holds them, each's nodes and triangles moved into its own
//    addresses, its top's leaves their roots.
//  - a scene's: a header {FUTS, version, the top's root, instances}; its geometries' words, each once; each instance
//    {its world-to-object rows (3 vec4f), {its geometry's start, mask, id, index}}; then the top's nodes, a leaf an
//    instance. The instances and the top come last, so a scene of the same geometries rewrites only them (and its
//    header) on a GPU: key and top say which.
// Trees split by the surface area heuristic over 16 bins (or, prefer: "build", at the middle of their centers), below
// SAH_DEPTH at the median, so a path down stays within the walk's stack of 64 (log2 of the items more at most).
#include "fut.h"
#include "gpu_ir.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
using W = uint32_t;
const W MAGIC = 0x53545546, VERSION = 2;  // "FUTS"
enum Kind : W { K_TRIANGLES = 1, K_CLUSTER = 2 };
enum Structure : W { S_BVH = 1 };
const int BINS = 16, HEAD = 3;  // a geometry's header: 3 vec4s
const W MAX_CLUSTER = 256;      // triangles in a cluster (a CLAS's most)
inline float F(W w) { return std::bit_cast<float>(w); }
inline W B(float f) { return std::bit_cast<W>(f); }

struct Box {
  float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY};
  void add(const float* p) { for (int k = 0; k < 3; k++) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]); }
  void add(const Box& b) { if (b.lo[0] <= b.hi[0]) add(b.lo), add(b.hi); }
  bool empty() const { return !(lo[0] <= hi[0]); }
  float area() const {
    if (empty()) return 0;
    float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
    return x * y + y * z + z * x;
  }
};
struct Item { Box box; float c[3]; W ref; };
struct Node { Box box; W first = 0, count = 0; };  // count 0: inner, children nodes[first], nodes[first + 1]; else items [first, first + count)

// a tree over items (reordered so each leaf's are together), its root nodes[0]: split by the surface area heuristic
// (sah) or at the middle of the centers, from sahDepth at the median
struct Tree {
  std::vector<Node> nodes;
  std::vector<Item>& items;
  int leaf, sahDepth;
  bool sah;
  Tree(std::vector<Item>& it, int leaf, bool sah, int sahDepth) : items(it), leaf(leaf), sahDepth(sahDepth), sah(sah) {
    if (items.empty()) return;
    nodes.push_back({});
    build(0, 0, (W)items.size(), 0);
  }
  void build(size_t at, W begin, W end, int depth) {
    Box box, cb;
    for (W i = begin; i < end; i++) box.add(items[i].box), cb.add(items[i].c);
    nodes[at].box = box;
    W n = end - begin;
    if (n <= (W)leaf) { nodes[at].first = begin, nodes[at].count = n; return; }
    int axis = 0;
    for (int k = 1; k < 3; k++) if (cb.hi[k] - cb.lo[k] > cb.hi[axis] - cb.lo[axis]) axis = k;
    float lo = cb.lo[axis], ext = cb.hi[axis] - cb.lo[axis];
    W mid = begin;
    if (ext > 0 && depth < sahDepth && sah) {  // the cheapest of the 15 places between 16 bins: each side's area times its count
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
      if (split > 0)
        mid = (W)(std::partition(items.begin() + begin, items.begin() + end, [&](const Item& it) { return binOf(it) < split; }) - items.begin());
    } else if (ext > 0 && depth < sahDepth) {  // the middle of the centers
      float m = lo + ext / 2;
      mid = (W)(std::partition(items.begin() + begin, items.begin() + end, [&](const Item& it) { return it.c[axis] < m; }) - items.begin());
    }
    if (mid == begin || mid == end) {  // the median, along the axis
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
void putNode(W* p, const Node& n, W first) {
  for (int k = 0; k < 3; k++) p[k] = B(n.box.lo[k]), p[4 + k] = B(n.box.hi[k]);
  p[3] = first, p[7] = n.count;
}
void putHead(std::vector<W>& w, W kind, W root, W tris, W nodes, const Box& b) {
  w[0] = kind, w[1] = S_BVH, w[2] = root, w[3] = tris;
  for (int k = 0; k < 3; k++) w[4 + k] = B(b.empty() ? 0 : b.lo[k]), w[8 + k] = B(b.empty() ? 0 : b.hi[k]);
  w[7] = nodes;
}

double numOf(V v, const char* what) {
  if (!isNum(v)) ERR("@argument %s is a number, got %s", what, typeName(v));
  return num(v);
}
V fieldNamed(V m, const char* name) {
  V f;
  bool method = false;
  return fieldOf(m, intern(name), &f, &method) && !method ? f : NIL;
}
std::string strField(V m, const char* name) {
  V v = is(m, K::Map) ? fieldNamed(m, name) : NIL;
  return is(v, K::Str) ? std::string(strViewArg(v, "gpuScene", name)) : "";
}
void point(V p, float* out, const char* what) {
  if (!is(p, K::Buf) || as<Buf>(p)->et != 'f' || as<Buf>(p)->n != 3) ERR("@argument %s is a vec3f, got %s", what, typeName(p));
  memcpy(out, bufLive(p)->p, 12);
  for (int k = 0; k < 3; k++) if (!std::isfinite(out[k])) ERR("@argument %s isn't finite", what);
}
// triangles: a list ([a, b, c] or {a, b, c}, vec3fs), or {positions: f32s (x y z each), indices: u32s (3 a triangle;
// left out: the positions' own order)}; 9 floats each
std::vector<float> trianglesOf(V m, const char* fn) {
  std::vector<float> out;
  std::string w = std::string(fn) + ": ";
  if (is(m, K::List)) {
    for (V t : as<List>(m)->v()) {
      float p[9];
      if (is(t, K::List) && as<List>(t)->v().size() == 3) for (int i = 0; i < 3; i++) point(as<List>(t)->v()[i], p + 3 * i, (w + "a triangle's corner").c_str());
      else if (is(t, K::Map)) point(fieldNamed(t, "a"), p, (w + "a triangle's a").c_str()), point(fieldNamed(t, "b"), p + 3, (w + "a triangle's b").c_str()), point(fieldNamed(t, "c"), p + 6, (w + "a triangle's c").c_str());
      else ERR("@argument %sa triangle is [a, b, c] or {a, b, c}, its corners vec3fs, got %s", w.c_str(), typeName(t));
      out.insert(out.end(), p, p + 9);
    }
    return out;
  }
  V pos = is(m, K::Map) ? fieldNamed(m, "positions") : NIL;
  if (!is(pos, K::Buf) || as<Buf>(pos)->et != 'f' || as<Buf>(pos)->n % 3)
    ERR("@argument %striangles are a list of them ([a, b, c] or {a, b, c}), or {positions: f32s (x, y, z each), indices: u32s}, got %s", w.c_str(), typeName(m));
  Buf* pb = bufLive(pos);
  const float* ps = (const float*)pb->p;
  size_t nv = pb->n / 3;
  for (size_t i = 0; i < pb->n; i++) if (!std::isfinite(ps[i])) ERR("@argument %spositions[%ld] isn't finite", w.c_str(), (long)i);
  V ix = fieldNamed(m, "indices");
  std::vector<W> idx;
  if (ix == NIL) for (size_t i = 0; i < nv; i++) idx.push_back((W)i);
  else {
    if (!is(ix, K::Buf) || as<Buf>(ix)->et != 'u') ERR("@argument %sindices are a u32s, got %s", w.c_str(), typeName(ix));
    Buf* ib = bufLive(ix);
    idx.assign((const W*)ib->p, (const W*)ib->p + ib->n);
  }
  if (idx.size() % 3) ERR("@argument %sindices are 3 a triangle, and there are %ld", w.c_str(), (long)idx.size());
  for (W i : idx) {
    if (i >= nv) ERR("@argument %sindex %ld is past the %ld positions", w.c_str(), (long)i, (long)nv);
    out.insert(out.end(), ps + 3 * i, ps + 3 * i + 3);
  }
  return out;
}
bool preferBuild(V d, const char* fn) {  // prefer: "trace" (the default: a tree rays walk quickest) or "build" (one made quickly)
  std::string p = strField(d, "prefer");
  if (p != "" && p != "trace" && p != "build") ERR("@argument %s: prefer is \"trace\" or \"build\", not %s", fn, p.c_str());
  std::string s = strField(d, "structure");
  if (s != "" && s != "bvh") ERR("@argument %s: a geometry of triangles is a bvh (its structure), not %s", fn, s.c_str());
  return p == "build";
}

// a geometry's (or cluster's) words: its triangles in a BVH
std::vector<W> buildTriangles(const std::vector<float>& t, W kind, bool fast, size_t& nodesOut) {
  std::vector<Item> items(t.size() / 9);
  for (size_t k = 0; k < items.size(); k++) {
    Item& it = items[k];
    for (int c = 0; c < 3; c++) it.box.add(&t[9 * k + 3 * c]);
    for (int a = 0; a < 3; a++) it.c[a] = (t[9 * k + a] + t[9 * k + 3 + a] + t[9 * k + 6 + a]) / 3;
    it.ref = (W)k;
  }
  Tree tree(items, 4, !fast, kind == K_CLUSTER ? 8 : 32);
  W triAt = HEAD + 2 * (W)tree.nodes.size();
  std::vector<W> w(4 * ((size_t)triAt + 3 * items.size()));
  putHead(w, kind, tree.nodes.empty() ? 0 : HEAD, (W)items.size(), (W)tree.nodes.size(), tree.nodes.empty() ? Box() : tree.nodes[0].box);
  for (size_t i = 0; i < tree.nodes.size(); i++) {
    const Node& n = tree.nodes[i];
    putNode(&w[4 * (HEAD + 2 * i)], n, n.count ? triAt + 3 * n.first : HEAD + 2 * n.first);
  }
  for (size_t j = 0; j < items.size(); j++) {
    W k = items[j].ref;
    W* p = &w[4 * (triAt + 3 * j)];
    for (int c = 0; c < 3; c++) {
      p[c] = B(t[9 * k + c]);
      p[4 + c] = B(t[9 * k + 3 + c] - t[9 * k + c]);
      p[8 + c] = B(t[9 * k + 6 + c] - t[9 * k + c]);
    }
    p[3] = k;
  }
  nodesOut = tree.nodes.size();
  return w;
}
// a geometry of clusters: a top over their boxes, each leaf a cluster's root, their nodes and triangles after it (each
// cluster's moved: its addresses from where it lands, its triangles numbered after the clusters' before it)
std::vector<W> buildClusters(const std::vector<const Buf*>& cs, bool fast, size_t& nodesOut, W& trisOut) {
  std::vector<Item> items;
  std::vector<W> triFirst(cs.size());
  W tris = 0;
  for (size_t i = 0; i < cs.size(); i++) {
    const W* c = (const W*)cs[i]->p;
    triFirst[i] = tris, tris += c[3];
    if (c[2] == 0) continue;  // (no triangles)
    Item it;
    float lo[3] = {F(c[4]), F(c[5]), F(c[6])}, hi[3] = {F(c[8]), F(c[9]), F(c[10])};
    it.box.add(lo), it.box.add(hi);
    for (int k = 0; k < 3; k++) it.c[k] = (lo[k] + hi[k]) / 2;
    it.ref = (W)i;
    items.push_back(it);
  }
  Tree top(items, 1, !fast, 24);
  W at = HEAD + 2 * (W)top.nodes.size();
  std::vector<W> base(cs.size());
  for (size_t i = 0; i < cs.size(); i++) base[i] = at, at += (W)(cs[i]->n / 4);
  std::vector<W> w(4 * (size_t)at);
  size_t nodes = top.nodes.size();
  for (size_t i = 0; i < cs.size(); i++) {  // each cluster, moved
    const W* c = (const W*)cs[i]->p;
    W* p = &w[4 * (size_t)base[i]];
    memcpy(p, c, cs[i]->n * 4);
    for (W j = 0; j < c[7]; j++) p[4 * (HEAD + 2 * j) + 3] += base[i];
    W triAt = HEAD + 2 * c[7];
    for (W j = 0; j < c[3]; j++) p[4 * (triAt + 3 * j) + 3] += triFirst[i];
    nodes += c[7];
  }
  for (size_t i = 0; i < top.nodes.size(); i++) {
    const Node& n = top.nodes[i];
    W* p = &w[4 * (HEAD + 2 * i)];
    if (n.count) {  // a cluster: its root, as moved
      W ci = items[n.first].ref;
      memcpy(p, &w[4 * (size_t)(base[ci] + ((const W*)cs[ci]->p)[2])], 32);
    } else putNode(p, n, HEAD + 2 * n.first);
  }
  putHead(w, K_TRIANGLES, top.nodes.empty() ? 0 : HEAD, tris, (W)nodes, top.nodes.empty() ? Box() : top.nodes[0].box);
  nodesOut = nodes, trisOut = tris;
  return w;
}
W serial = 0;  // each geometry's own number (a scene's key: which geometries, where)
V geometryValue(const std::vector<W>& words, const char* kind, size_t tris, size_t nodes, size_t clusters) {
  Buf* b = newBuf('u', words.size());
  volatile V keep[2] = {box(b)};
  (void)keep;
  memcpy(b->p, words.data(), 4 * words.size());
  Map* m = make<Map>();
  keep[1] = box(m);
  mapPut(m, "kind", box(newStr(kind))), mapPut(m, "structure", box(newStr("bvh"))), mapPut(m, "words", box(b));
  mapPut(m, "triangles", box((double)tris)), mapPut(m, "nodes", box((double)nodes));
  if (clusters) mapPut(m, "clusters", box((double)clusters));
  mapPut(m, "serial", box((double)++serial));
  return box(m);
}
const Buf* wordsOf(V g, const char* what, const char* kind) {
  V w = is(g, K::Map) ? fieldNamed(g, "words") : NIL;
  if (!is(w, K::Buf) || as<Buf>(w)->et != 'u' || as<Buf>(w)->n < 4 * HEAD || strField(g, "kind") != kind)
    ERR("@argument %s is a %s, got %s", what, !strcmp(kind, "cluster") ? "cluster (gpuCluster's)" : "geometry (gpuGeometry's)", is(g, K::Map) ? ("a " + strField(g, "kind")).c_str() : typeName(g));
  return bufLive(w);
}

// gpuGeometry(triangles | {triangles | positions, indices | clusters: [gpuCluster's], prefer: "trace" | "build",
// structure: "bvh"}): a bottom level, which a scene's instances place: {kind, structure, words, triangles, nodes}
V n_gpuGeometry(V d) {
  bool fast = is(d, K::Map) && preferBuild(d, "gpuGeometry");
  size_t nodes = 0;
  if (V cl = is(d, K::Map) ? fieldNamed(d, "clusters") : NIL; cl != NIL) {
    if (!is(cl, K::List)) ERR("@argument gpuGeometry: clusters is a list of gpuCluster's, got %s", typeName(cl));
    std::vector<const Buf*> cs;
    for (V c : as<List>(cl)->v()) cs.push_back(wordsOf(c, "gpuGeometry: a cluster", "cluster"));
    if (cs.size() >= (1u << 24)) ERR("@argument gpuGeometry: at most 2^24 clusters, got %ld", (long)cs.size());
    W tris = 0;
    std::vector<W> w = buildClusters(cs, fast, nodes, tris);
    return geometryValue(w, "triangles", tris, nodes, cs.size());
  }
  V t = is(d, K::Map) && fieldNamed(d, "triangles") != NIL ? fieldNamed(d, "triangles") : d;
  std::vector<float> tris = trianglesOf(t, "gpuGeometry");
  std::vector<W> w = buildTriangles(tris, K_TRIANGLES, fast, nodes);
  return geometryValue(w, "triangles", tris.size() / 9, nodes, 0);
}
// gpuCluster(triangles | {triangles | positions, indices, prefer}): up to 256 triangles, built once, which
// gpuGeometry({clusters}) gathers quickly (a CLAS)
V n_gpuCluster(V d) {
  bool fast = is(d, K::Map) && preferBuild(d, "gpuCluster");
  V t = is(d, K::Map) && fieldNamed(d, "triangles") != NIL ? fieldNamed(d, "triangles") : d;
  std::vector<float> tris = trianglesOf(t, "gpuCluster");
  if (tris.size() / 9 > MAX_CLUSTER) ERR("@argument gpuCluster: a cluster holds at most %ld triangles, got %ld", (long)MAX_CLUSTER, (long)(tris.size() / 9));
  size_t nodes = 0;
  std::vector<W> w = buildTriangles(tris, K_CLUSTER, fast, nodes);
  return geometryValue(w, "cluster", tris.size() / 9, nodes, 0);
}

struct Instance { const Buf* g; W serial, mask, id; double m[12]; };  // m: object-to-world rows (3 x 4)
// gpuScene(triangles | {instances: [{geometry, transform, mask, id}], prefer}): the top level, rays' way into its
// geometries: {words, instances, geometries, triangles, nodes, key, top}. An instance places a geometry by transform (a
// mat4x4f, affine; left out: as it is), seen by rays whose mask shares a bit with its mask (0..255, 255 when left out),
// a hit on it giving id (below 2^24, its index when left out). key and top: the geometries (by their serial numbers, and
// where they are), and where the instances begin, which a scene of the same geometries shares
V n_gpuScene(V d) {
  std::vector<Instance> insts;
  bool fast = false;
  V made = NIL;  // a list of triangles' own geometry
  volatile V keep[3] = {NIL};
  (void)keep;
  auto identity = [](Instance& in) { double m[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; memcpy(in.m, m, sizeof m); };
  if (is(d, K::List)) {
    keep[0] = made = n_gpuGeometry(d);
    Instance in{wordsOf(made, "", "triangles"), (W)num(fieldNamed(made, "serial")), 255, 0, {}};
    identity(in);
    insts.push_back(in);
  } else if (is(d, K::Map)) {
    std::string p = strField(d, "prefer");
    if (p != "" && p != "trace" && p != "build") ERR("@argument gpuScene: prefer is \"trace\" or \"build\", not %s", p.c_str());
    fast = p == "build";
    V is_ = fieldNamed(d, "instances");
    if (!is(is_, K::List)) ERR("@argument gpuScene: a scene is a list of triangles, or {instances: [{geometry, transform, mask, id}]}, got %s", typeName(is_));
    if (as<List>(is_)->v().size() >= (1u << 24)) ERR("@argument gpuScene: at most 2^24 instances");
    for (V x : as<List>(is_)->v()) {
      if (!is(x, K::Map)) ERR("@argument gpuScene: an instance is {geometry, transform, mask, id}, got %s", typeName(x));
      V gv = fieldNamed(x, "geometry");
      if (strField(gv, "kind") == "cluster") ERR("@argument gpuScene: an instance's geometry is gpuGeometry's, and this is a cluster: gather clusters with gpuGeometry({clusters: [...]})");
      Instance in{wordsOf(gv, "gpuScene: an instance's geometry", "triangles"), (W)numOf(fieldNamed(gv, "serial"), "a geometry's serial"), 255, (W)insts.size(), {}};
      if (V m = fieldNamed(x, "mask"); m != NIL) {
        double v = numOf(m, "gpuScene: an instance's mask");
        if (v < 0 || v > 255 || v != std::floor(v)) ERR("@argument gpuScene: an instance's mask is 0..255 (8 bits, as a GPU's), got %g", v);
        in.mask = (W)v;
      }
      if (V m = fieldNamed(x, "id"); m != NIL) {
        double v = numOf(m, "gpuScene: an instance's id");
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
  } else ERR("@argument gpuScene: a scene is a list of triangles, or {instances: [{geometry, transform, mask, id}]}, got %s", typeName(d));

  // its geometries, each once, in the order instances first use them
  std::vector<const Buf*> geoms;
  std::vector<W> gAt, instGeom(insts.size());
  std::string key;
  W at = 1;
  size_t tris = 0, nodes = 0;
  for (size_t i = 0; i < insts.size(); i++) {
    size_t g = 0;
    while (g < geoms.size() && geoms[g] != insts[i].g) g++;
    if (g == geoms.size()) {
      geoms.push_back(insts[i].g), gAt.push_back(at);
      key += std::to_string(insts[i].serial) + "@" + std::to_string(at) + " ";
      at += (W)(insts[i].g->n / 4);
      const W* h = (const W*)insts[i].g->p;
      tris += h[3], nodes += h[7];
    }
    instGeom[i] = (W)g;
  }
  std::vector<Item> titems;  // the instances of geometries with triangles, each its geometry's box placed in the world
  for (size_t i = 0; i < insts.size(); i++) {
    const W* h = (const W*)insts[i].g->p;
    if (h[2] == 0) continue;
    Item it;
    double lo[3] = {F(h[4]), F(h[5]), F(h[6])}, hi[3] = {F(h[8]), F(h[9]), F(h[10])};
    const double* m = insts[i].m;
    for (int c = 0; c < 8; c++) {
      double p[3] = {c & 1 ? hi[0] : lo[0], c & 2 ? hi[1] : lo[1], c & 4 ? hi[2] : lo[2]};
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
  Tree top(titems, 1, !fast, 32);
  W instAt = at, topAt = at + 4 * (W)titems.size();
  std::vector<W> w(4 * ((size_t)topAt + 2 * top.nodes.size()));
  w[0] = MAGIC, w[1] = VERSION, w[2] = topAt, w[3] = (W)titems.size();
  for (size_t g = 0; g < geoms.size(); g++) memcpy(&w[4 * (size_t)gAt[g]], geoms[g]->p, 4 * geoms[g]->n);
  for (size_t j = 0; j < titems.size(); j++) {  // in the top's leaves' order; world-to-object: the inverse of its rows
    size_t i = titems[j].ref;
    const double* m = insts[i].m;
    double a = m[0], b = m[1], c = m[2], dd = m[4], e = m[5], f = m[6], g = m[8], h = m[9], k = m[10];
    double det = a * (e * k - f * h) - b * (dd * k - f * g) + c * (dd * h - e * g);
    double inv[9] = {(e * k - f * h) / det, (c * h - b * k) / det, (b * f - c * e) / det,
                     (f * g - dd * k) / det, (a * k - c * g) / det, (c * dd - a * f) / det,
                     (dd * h - e * g) / det, (b * g - a * h) / det, (a * e - b * dd) / det};
    W* r = &w[4 * (size_t)(instAt + 4 * j)];
    for (int row = 0; row < 3; row++) {
      double t = -(inv[3 * row] * m[3] + inv[3 * row + 1] * m[7] + inv[3 * row + 2] * m[11]);
      for (int col = 0; col < 3; col++) r[4 * row + col] = B((float)inv[3 * row + col]);
      r[4 * row + 3] = B((float)t);
    }
    r[12] = gAt[instGeom[i]], r[13] = insts[i].mask, r[14] = insts[i].id, r[15] = (W)i;
  }
  for (size_t i = 0; i < top.nodes.size(); i++) {
    const Node& n = top.nodes[i];
    putNode(&w[4 * (topAt + 2 * i)], n, n.count ? instAt + 4 * n.first : topAt + 2 * n.first);
  }
  Buf* b = newBuf('u', w.size());
  keep[1] = box(b);
  memcpy(b->p, w.data(), 4 * w.size());
  Map* m = make<Map>();
  keep[2] = box(m);
  mapPut(m, "words", box(b));
  mapPut(m, "instances", box((double)insts.size())), mapPut(m, "geometries", box((double)geoms.size()));
  mapPut(m, "triangles", box((double)tris)), mapPut(m, "nodes", box((double)(nodes + top.nodes.size())));
  mapPut(m, "key", box(newStr(key))), mapPut(m, "top", box((double)instAt));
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
  // the ray, and the nearest hit so far
  P3 o, d, inv;
  float tmin, best;
  bool any, hit = false, front = false;
  float bu = 0, bv = 0;
  W inst = 0, id = 0, tri = 0;
  const W* at(W a, W k) {  // vec4 a and the k after it, if it has them
    if ((size_t)a + k > n) { err = "its words end before a part they point to (are they gpuScene's, unchanged?)"; return nullptr; }
    return w + 4 * (size_t)a;
  }
  static P3 v3(const W* p) { return {F(p[0]), F(p[1]), F(p[2])}; }
  static float box(const W* p, P3 o, P3 inv, float near, float far) {  // where the ray enters the node's box, or -1
    P3 lo = v3(p), hi = v3(p + 4);
    P3 a = {(lo.x - o.x) * inv.x, (lo.y - o.y) * inv.y, (lo.z - o.z) * inv.z};
    P3 b = {(hi.x - o.x) * inv.x, (hi.y - o.y) * inv.y, (hi.z - o.z) * inv.z};
    P3 nn = {mn(a.x, b.x), mn(a.y, b.y), mn(a.z, b.z)}, ff = {mx(a.x, b.x), mx(a.y, b.y), mx(a.z, b.z)};
    float t0 = mx(mx(nn.x, nn.y), mx(nn.z, near)), t1 = mn(mn(ff.x, ff.y), mn(ff.z, far));
    return t0 <= t1 ? t0 : -1.0f;
  }
  // a BVH from root (base: its addresses' start), with ray o, d (inv: 1 / d); leaf(first, count) tests a leaf's items,
  // false to stop
  template <class Leaf> bool bvh(W base, W root, P3 o, P3 inv, Leaf leaf) {
    W stack[64], top = 0;
    stack[top++] = base + root;
    while (top > 0) {
      const W* nd = at(stack[--top], 2);
      if (!nd) return false;
      if (box(nd, o, inv, tmin, best) < 0) continue;
      if (nd[7] != 0) {
        if (!leaf(base + nd[3], nd[7])) return false;
        continue;
      }
      W first = base + nd[3];
      const W* l = at(first, 2);
      const W* r = at(first + 2, 2);
      if (!l || !r) return false;
      float tl = box(l, o, inv, tmin, best), tr = box(r, o, inv, tmin, best);
      if (top + 2 > 64) { err = "its tree is deeper than a walk's stack (are they gpuScene's words?)"; return false; }
      if (tl >= 0 && tr >= 0) {  // both: the farther first, so the nearer comes off the stack next
        bool lnear = tl <= tr;
        stack[top++] = lnear ? first + 2 : first;
        stack[top++] = lnear ? first : first + 2;
      } else if (tl >= 0) stack[top++] = first;
      else if (tr >= 0) stack[top++] = first + 2;
    }
    return true;
  }
  // an instance's geometry of triangles in a BVH, the ray in its space (mo, md): false to stop
  bool triangles(const W* m, W gb, const W* gh, P3 mo, P3 md) {
    return bvh(gb, gh[2], mo, invOf(md), [&](W first, W count) {
      for (W j = 0; j < count; j++) {  // Moller and Trumbore's test
        const W* t = at(first + 3 * j, 3);
        if (!t) return false;
        P3 a = v3(t), e1 = v3(t + 4), e2 = v3(t + 8);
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
        if (any) return false;
      }
      return true;
    });
  }
};
}  // namespace

namespace gpu {
std::string sceneTrace(const uint32_t* words, size_t nw, const uint32_t* ray, uint32_t mask, bool any, uint32_t* out) {
  Walk wk{words, nw / 4, ""};
  wk.o = {F(ray[0]), F(ray[1]), F(ray[2])}, wk.d = {F(ray[3]), F(ray[4]), F(ray[5])};
  wk.tmin = mx(F(ray[6]), 0.0f), wk.best = F(ray[7]), wk.any = any;
  const W* h = wk.at(0, 1);
  if (!h || h[0] != MAGIC) return "its words aren't a scene's (gpuScene's)";
  if (h[1] != VERSION) return "its words are another version's (made by another fut's gpuScene)";
  if (h[3] != 0) {
    wk.inv = invOf(wk.d);
    wk.bvh(0, h[2], wk.o, wk.inv, [&](W first, W count) {
      for (W k = 0; k < count; k++) {  // its instances: the ray in each's geometry's space (t the same: dir isn't normalized)
        const W* m = wk.at(first + 4 * k, 4);
        if (!m) return false;
        if ((m[13] & mask) == 0) continue;
        P3 r0 = Walk::v3(m), r1 = Walk::v3(m + 4), r2 = Walk::v3(m + 8);
        P3 mo = {dot(r0, wk.o) + F(m[3]), dot(r1, wk.o) + F(m[7]), dot(r2, wk.o) + F(m[11])};
        P3 md = {dot(r0, wk.d), dot(r1, wk.d), dot(r2, wk.d)};
        const W* gh = wk.at(m[12], HEAD);
        if (!gh) return false;
        if (gh[0] == K_TRIANGLES && gh[1] == S_BVH) {
          if (!wk.triangles(m, m[12], gh, mo, md)) return false;
        } else {
          wk.err = "a geometry of a kind this walk doesn't know (are they gpuScene's words?)";
          return false;
        }
      }
      return true;
    });
  }
  if (!wk.err.empty()) return wk.err;
  if (any) { out[0] = wk.hit; return ""; }
  out[0] = wk.hit, out[1] = B(wk.best), out[2] = B(wk.bu), out[3] = B(wk.bv), out[4] = wk.front, out[5] = wk.inst, out[6] = wk.id, out[7] = wk.tri;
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
// an instance's geometry of triangles in a BVH (gb: its start), the ray in its space; res the nearest hit so far
fn fut_scene_triangles__$S(gb: u32, mi: vec4u, mo: vec3f, md: vec3f, tmin: f32, res: ptr<function, RayHit>, anyHit: bool) -> bool {
  let minv = fut_scene_inv__$S(md);
  var stack: array<u32, 64>;
  stack[0] = gb + $S[gb].z;
  var top = 1u;
  while (top > 0u) {
    top = top - 1u;
    let na = stack[top];
    if (fut_scene_box__$S(na, mo, minv, tmin, (*res).t) < 0.0) { continue; }
    let nd = $S[na + 1u];
    let first = gb + $S[na].w;
    if (nd.w != 0u) {
      for (var j = 0u; j < nd.w; j = j + 1u) {
        let ta = first + 3u * j;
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
        if (!(t > tmin && t < (*res).t)) { continue; }
        *res = RayHit(true, t, u, v, det > 0.0, mi.w, mi.z, t0.w);
        if (anyHit) { return false; }
      }
      continue;
    }
    let tl = fut_scene_box__$S(first, mo, minv, tmin, (*res).t);
    let tr = fut_scene_box__$S(first + 2u, mo, minv, tmin, (*res).t);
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
  }
  return true;
}
fn fut_scene_walk__$S(r: Ray, mask: u32, anyHit: bool) -> RayHit {
  var res = RayHit(false, r.tmax, 0.0, 0.0, false, 0u, 0u, 0u);
  let h = $S[0];
  if (h.w == 0u) { return res; }
  let o = r.origin;
  let d = r.dir;
  let tmin = max(r.tmin, 0.0);
  let inv = fut_scene_inv__$S(d);
  var stack: array<u32, 64>;
  stack[0] = h.z;
  var top = 1u;
  while (top > 0u) {
    top = top - 1u;
    let na = stack[top];
    if (fut_scene_box__$S(na, o, inv, tmin, res.t) < 0.0) { continue; }
    let nd = $S[na + 1u];
    let first = $S[na].w;
    if (nd.w != 0u) {
      for (var k = 0u; k < nd.w; k = k + 1u) {
        let ma = first + 4u * k;
        let mi = $S[ma + 3u];
        if ((mi.y & mask) == 0u) { continue; }
        let r0 = bitcast<vec4f>($S[ma]);
        let r1 = bitcast<vec4f>($S[ma + 1u]);
        let r2 = bitcast<vec4f>($S[ma + 2u]);
        let mo = vec3f(fut_scene_dot__$S(r0.xyz, o) + r0.w, fut_scene_dot__$S(r1.xyz, o) + r1.w, fut_scene_dot__$S(r2.xyz, o) + r2.w);
        let md = vec3f(fut_scene_dot__$S(r0.xyz, d), fut_scene_dot__$S(r1.xyz, d), fut_scene_dot__$S(r2.xyz, d));
        let gh = $S[mi.x];
$KINDS
      }
      continue;
    }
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
  }
  return res;
}
fn fut_scene_trace__$S(r: Ray, mask: u32) -> RayHit { return fut_scene_walk__$S(r, mask, false); }
fn fut_scene_occluded__$S(r: Ray, mask: u32) -> bool { return fut_scene_walk__$S(r, mask, true).hit; }
)";
// each kind's step at an instance (gh its geometry's header, mi its record's last vec4), as sceneTrace's
const char* const TRIANGLES = R"(        if (gh.x == 1u && gh.y == 1u) {
          if (!fut_scene_triangles__$S(mi.x, mi, mo, md, tmin, &res, anyHit)) { return res; }
        }
)";

// gpuSceneWgsl(id, group, binding): the WGSL of a rayScene's methods where the device has no ray queries (std/gpu's):
// its scene's words a read-only storage buffer at that group and binding, walked as the CPU walks them
V n_gpuSceneWgsl(V id, V group, V binding) {
  if (!is(id, K::Str) || !isNum(group) || !isNum(binding)) ERR("@argument gpuSceneWgsl(id, group, binding): a WGSL name and two numbers");
  std::string s = WALK, name(strViewArg(id, "gpuSceneWgsl", "id"));
  s.replace(s.find("$KINDS\n"), 7, TRIANGLES);
  for (auto [k, v] : {std::pair<std::string, std::string>{"$S", name}, {"$G", std::to_string((long)num(group))}, {"$B", std::to_string((long)num(binding))}})
    for (size_t p; (p = s.find(k)) != std::string::npos;) s.replace(p, k.size(), v);
  return box(newStr(s));
}
}  // namespace

void gpuSceneInit() {
  native<n_gpuScene>("gpuScene"), native<n_gpuGeometry>("gpuGeometry"), native<n_gpuCluster>("gpuCluster");
  native<n_gpuSceneWgsl>("gpuSceneWgsl");
}
