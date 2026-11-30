// Ray scenes, in the levels GPUs trace them in: a geometry (gpuGeometry: a bottom level, a BLAS) of triangles, or of
// clusters (gpuCluster: up to 256 triangles each, built once and gathered quickly, as CLASes are); and a scene
// (gpuScene: the top level, a TLAS) of instances placing geometries. Each is packed in words that std/rays' gpu fns
// walk, on the GPU and on the CPU. Each geometry says its kind and structure, so others (voxels in a sparse octree, ...)
// can sit beside triangles in a BVH, each walked its own way.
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
//  - a geometry of voxels: a header {kind, structure, root, voxels}, {lo.xyz, nodes}, {hi.xyz, levels} (lo and hi: the
//    filled voxels' box; its cube 0 to 2^levels on each side, a voxel 1); then its sparse octree's nodes, a vec4 each
//    {children, first, value, 0}: children a bit for each of its 8 octants that holds anything (bit 1 x, 2 y, 4 z: the
//    upper half), those octants' nodes together from first, in that order; children 0: its cube all one value (a voxel,
//    or 8 the same gathered into one).
#include "fut.h"
#include "gpu_ir.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
using W = uint32_t;
const W MAGIC = 0x53545546, VERSION = 2;  // "FUTS"
enum Kind : W { K_TRIANGLES = 1, K_CLUSTER = 2, K_VOXELS = 3 };
enum Structure : W { S_BVH = 1, S_SVO = 2 };
const W MAX_LEVELS = 10;  // a voxel geometry's at most 1024 on a side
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
void putHead(std::vector<W>& w, W kind, W root, W tris, W nodes, const Box& b, W structure = S_BVH) {
  w[0] = kind, w[1] = structure, w[2] = root, w[3] = tris;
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
// a geometry's words: voxels (each its place's Morton code, x's bits first, and its value) in a sparse octree of levels
struct Octree {
  struct ONode { W children = 0, first = 0, value = 0; };
  std::vector<ONode> nodes;
  const std::vector<std::pair<uint64_t, W>>& vox;
  explicit Octree(const std::vector<std::pair<uint64_t, W>>& v, W levels) : vox(v) {
    if (vox.empty()) return;
    nodes.push_back({});
    build(0, 0, vox.size(), levels);
  }
  // node at: the voxels [b, e) of a cube of level (2^level on a side); true if it is all one value (in .value)
  bool build(size_t at, size_t b, size_t e, W level) {
    if (level == 0) { nodes[at] = {0, 0, vox[b].second}; return true; }
    size_t from[9];
    from[0] = b;
    for (W c = 0; c < 8; c++) {  // (sorted by code: each octant's together)
      size_t i = from[c];
      while (i < e && ((vox[i].first >> (3 * (level - 1))) & 7) == c) i++;
      from[c + 1] = i;
    }
    W children = 0, k = 0;
    for (W c = 0; c < 8; c++) if (from[c + 1] > from[c]) children |= 1u << c, k++;
    W first = (W)nodes.size();
    nodes.resize(nodes.size() + k);
    bool solid = k == 8;
    W j = 0, value = 0;
    for (W c = 0; c < 8; c++) {
      if (!(children >> c & 1)) continue;
      bool one = build(first + j, from[c], from[c + 1], level - 1);
      if (j == 0) value = nodes[first].value;
      solid = solid && one && nodes[first + j].children == 0 && nodes[first + j].value == value;
      j++;
    }
    if (solid) {  // 8 the same: one cube of that value
      nodes.resize(first);
      nodes[at] = {0, 0, value};
      return true;
    }
    nodes[at] = {children, first, 0};
    return false;
  }
};
inline uint64_t morton(W x, W y, W z) {
  uint64_t m = 0;
  for (W i = 0; i < MAX_LEVELS; i++) m |= (uint64_t)(x >> i & 1) << (3 * i) | (uint64_t)(y >> i & 1) << (3 * i + 1) | (uint64_t)(z >> i & 1) << (3 * i + 2);
  return m;
}
// {voxels: {size, cells: u8s | u32s (size^3, x fastest, then y, then z; 0 empty) | points: u32s (x, y, z, value each)}}
std::vector<W> buildVoxels(V vx, size_t& nodesOut, size_t& countOut, W& levelsOut) {
  if (!is(vx, K::Map)) ERR("@argument gpuGeometry: voxels is {size, cells} or {size, points}, got %s", typeName(vx));
  double sz = numOf(fieldNamed(vx, "size"), "gpuGeometry: voxels' size");
  W levels = 0;
  while (levels < MAX_LEVELS && (double)(1u << levels) < sz) levels++;
  if ((double)(1u << levels) != sz) ERR("@argument gpuGeometry: voxels' size is a power of 2 from 1 to 1024, got %g", sz);
  W n = 1u << levels;
  std::vector<std::pair<uint64_t, W>> vox;
  V cells = fieldNamed(vx, "cells"), pts = fieldNamed(vx, "points");
  if (cells != NIL) {
    if (!is(cells, K::Buf) || (as<Buf>(cells)->et != 'b' && as<Buf>(cells)->et != 'u')) ERR("@argument gpuGeometry: voxels' cells are a u8s or u32s, got %s", typeName(cells));
    Buf* b = bufLive(cells);
    if (b->n != (size_t)n * n * n) ERR("@argument gpuGeometry: voxels' cells are size^3 (%ld), got %ld", (long)n * n * n, (long)b->n);
    for (W z = 0; z < n; z++)
      for (W y = 0; y < n; y++)
        for (W x = 0; x < n; x++) {
          size_t i = x + (size_t)n * (y + (size_t)n * z);
          W v = b->et == 'b' ? ((const uint8_t*)b->p)[i] : ((const W*)b->p)[i];
          if (v) vox.push_back({morton(x, y, z), v});
        }
  } else if (pts != NIL) {
    if (!is(pts, K::Buf) || as<Buf>(pts)->et != 'u' || as<Buf>(pts)->n % 4) ERR("@argument gpuGeometry: voxels' points are a u32s, x, y, z and value each, got %s", typeName(pts));
    Buf* b = bufLive(pts);
    const W* p = (const W*)b->p;
    for (size_t i = 0; i < b->n; i += 4) {
      if (p[i] >= n || p[i + 1] >= n || p[i + 2] >= n) ERR("@argument gpuGeometry: voxel (%ld, %ld, %ld) is outside size %ld", (long)p[i], (long)p[i + 1], (long)p[i + 2], (long)n);
      if (p[i + 3]) vox.push_back({morton(p[i], p[i + 1], p[i + 2]), p[i + 3]});
    }
    std::stable_sort(vox.begin(), vox.end(), [](auto& a, auto& b) { return a.first < b.first; });
    std::vector<std::pair<uint64_t, W>> one;  // (the last of a place's wins)
    for (auto& v : vox) { if (!one.empty() && one.back().first == v.first) one.back() = v; else one.push_back(v); }
    vox.swap(one);
  } else ERR("@argument gpuGeometry: voxels is {size, cells: u8s | u32s} or {size, points: u32s}");
  std::sort(vox.begin(), vox.end(), [](auto& a, auto& b) { return a.first < b.first; });
  Box box;
  for (auto& [m, _] : vox) {
    float p[3] = {0, 0, 0};
    for (W i = 0; i < MAX_LEVELS; i++) for (int k = 0; k < 3; k++) p[k] += (float)((m >> (3 * i + k) & 1) << i);
    float q[3] = {p[0] + 1, p[1] + 1, p[2] + 1};
    box.add(p), box.add(q);
  }
  Octree t(vox, levels);
  std::vector<W> w(4 * (HEAD + t.nodes.size()));
  putHead(w, K_VOXELS, t.nodes.empty() ? 0 : HEAD, (W)vox.size(), (W)t.nodes.size(), box, S_SVO);
  w[11] = levels;
  for (size_t i = 0; i < t.nodes.size(); i++) {
    W* p = &w[4 * (HEAD + i)];
    p[0] = t.nodes[i].children, p[1] = t.nodes[i].children ? HEAD + t.nodes[i].first : 0, p[2] = t.nodes[i].value;
  }
  nodesOut = t.nodes.size(), countOut = vox.size(), levelsOut = levels;
  return w;
}
W serial = 0;  // each geometry's own number (a scene's key: which geometries, where)
V geometryValue(const std::vector<W>& words, const char* kind, size_t tris, size_t nodes, size_t clusters, const char* structure = "bvh") {
  Buf* b = newBuf('u', words.size());
  volatile V keep[2] = {box(b)};
  (void)keep;
  memcpy(b->p, words.data(), 4 * words.size());
  Map* m = make<Map>();
  keep[1] = box(m);
  mapPut(m, "kind", box(newStr(kind))), mapPut(m, "structure", box(newStr(structure))), mapPut(m, "words", box(b));
  mapPut(m, !strcmp(kind, "voxels") ? "voxels" : "triangles", box((double)tris)), mapPut(m, "nodes", box((double)nodes));
  if (clusters) mapPut(m, "clusters", box((double)clusters));
  mapPut(m, "serial", box((double)++serial));
  return box(m);
}
const Buf* wordsOf(V g, const char* what, const char* kind) {
  V w = is(g, K::Map) ? fieldNamed(g, "words") : NIL;
  std::string k = strField(g, "kind");
  bool geometry = !strcmp(kind, "geometry") && (k == "triangles" || k == "voxels");
  if (!is(w, K::Buf) || as<Buf>(w)->et != 'u' || as<Buf>(w)->n < 4 * HEAD || (!geometry && k != kind))
    ERR("@argument %s is a %s, got %s", what, !strcmp(kind, "cluster") ? "cluster (gpuCluster's)" : "geometry (gpuGeometry's)", is(g, K::Map) ? ("a " + strField(g, "kind")).c_str() : typeName(g));
  return bufLive(w);
}

// gpuGeometry(triangles | {triangles | positions, indices | clusters: [gpuCluster's], prefer: "trace" | "build",
// structure: "bvh"} | {voxels: {size, cells | points}, structure: "svo"}): a bottom level, which a scene's instances
// place: {kind, structure, words, triangles | voxels, nodes}
V n_gpuGeometry(V d) {
  size_t nodes = 0;
  if (V vx = is(d, K::Map) ? fieldNamed(d, "voxels") : NIL; vx != NIL) {
    std::string st = strField(d, "structure");
    if (st != "" && st != "svo") ERR("@argument gpuGeometry: a geometry of voxels is an svo (its structure), not %s", st.c_str());
    size_t count = 0;
    W levels = 0;
    std::vector<W> w = buildVoxels(vx, nodes, count, levels);
    return geometryValue(w, "voxels", count, nodes, 0, "svo");
  }
  bool fast = is(d, K::Map) && preferBuild(d, "gpuGeometry");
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
// geometries: {words, instances, geometries, triangles, voxels, nodes, kinds, key, top}. An instance places a geometry by transform (a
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
      Instance in{wordsOf(gv, "gpuScene: an instance's geometry", "geometry"), (W)numOf(fieldNamed(gv, "serial"), "a geometry's serial"), 255, (W)insts.size(), {}};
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
  size_t tris = 0, voxels = 0, nodes = 0;
  bool kinds[4] = {};
  for (size_t i = 0; i < insts.size(); i++) {
    size_t g = 0;
    while (g < geoms.size() && geoms[g] != insts[i].g) g++;
    if (g == geoms.size()) {
      geoms.push_back(insts[i].g), gAt.push_back(at);
      key += std::to_string(insts[i].serial) + "@" + std::to_string(at) + " ";
      at += (W)(insts[i].g->n / 4);
      const W* h = (const W*)insts[i].g->p;
      (h[0] == K_VOXELS ? voxels : tris) += h[3], nodes += h[7];
      if (h[0] < 4) kinds[h[0]] = true;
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
  mapPut(m, "triangles", box((double)tris)), mapPut(m, "voxels", box((double)voxels)), mapPut(m, "nodes", box((double)(nodes + top.nodes.size())));
  std::string ks = std::string(kinds[K_TRIANGLES] ? "triangles " : "") + (kinds[K_VOXELS] ? "voxels " : "");
  mapPut(m, "kinds", box(newStr(ks.empty() ? "" : ks.substr(0, ks.size() - 1))));  // (the kinds a walk needs: rays.traceOnly's)
  mapPut(m, "key", box(newStr(key))), mapPut(m, "top", box((double)instAt));
  return box(m);
}

}  // namespace

void gpuSceneInit() {
  native<n_gpuScene>("gpuScene"), native<n_gpuGeometry>("gpuGeometry"), native<n_gpuCluster>("gpuCluster");
}
