// fut test --changed: each test's trace (what it executed and resolved, with their hashes) and the cache of results.
//
// Soundness: a test that is deterministic (nothing it ran did io, read the clock or drew a random number) does the same
// thing again if everything it used is as it was: the function bodies it entered (a lambda counts as its enclosing
// function), the method lookups it resolved (receiver class, name -> the method found, or none: a new override changes
// the answer), the top-level vars and classes its code names, and every file's other top-level code (imports, externs,
// effects, statements: conservatively, all of it). New code is reached only through one of those. The top level runs
// once, before the tests are forked, so its trace is part of every test's. A cached pass is reported only if every
// hash still matches, and only for the binary that recorded it.
#include "fut.h"
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#if !__wasm__
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
constexpr uint64_t FNV = 1469598103934665603ull, PRIME = 1099511628211ull;
uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * PRIME; }
uint64_t fnvStr(const std::string& s) {
  uint64_t h = FNV;
  for (unsigned char c : s) h = (h ^ c) * PRIME;
  return h;
}

// ---- recording ----
std::deque<uint64_t> marks;  // stable addresses: JIT code stores to them
std::vector<std::string> markName;
std::unordered_map<std::string, size_t> markOf;
std::unordered_map<std::string, std::set<int>> refs;
Mutex lookMu;  // isolates a test starts resolve methods too
std::set<std::pair<int64_t, int>> lookups;
std::atomic<bool> impure{false};

// ---- the program's hashes (the compiler's) ----
std::unordered_map<std::string, uint64_t> defs;
struct ClassInfo { std::string super; uint64_t shape; };
std::unordered_map<std::string, ClassInfo> classes;
std::unordered_map<std::string, std::string> methodClass;  // "C.m" -> "C"

uint64_t chain(std::string c) {  // a class's shape with its superclasses'
  uint64_t h = FNV;
  for (int n = 0; !c.empty() && n < 256; n++) {
    auto it = classes.find(c);
    if (it == classes.end()) return mix(h, 0x9e3779b97f4a7c15ull);
    h = mix(h, it->second.shape), c = it->second.super;
  }
  return h;
}
Class* classNamed(const std::string& c) {
  Global* g = findGlobal(intern(c));
  return g && g->o && g->o->kind == K::Class ? (Class*)g->o : nullptr;
}
// An item's hash in the program as compiled now; false if it no longer exists.
bool itemHash(const std::string& item, uint64_t& h) {
  if (item.size() < 2 || item[1] != ':') return false;
  std::string n = item.substr(2);
  switch (item[0]) {
    case 'f': case 'v': case 't': {
      auto it = defs.find(item);
      if (it == defs.end()) return false;
      h = it->second;
      if (auto m = methodClass.find(n); item[0] == 'f' && m != methodClass.end()) h = mix(h, chain(m->second));
      return true;
    }
    case 'c': return classes.count(n) && (h = chain(n), true);
    case 'l': {  // "l:C m": method m looked up on an instance of C
      size_t sp = n.rfind(' ');
      if (sp == std::string::npos || !classes.count(n.substr(0, sp))) return false;
      Class* c = classNamed(n.substr(0, sp));
      if (!c) return false;
      int m = intern(n.substr(sp + 1));
      std::string owner;
      for (Class* k = c; k && owner.empty(); k = k->super)
        for (auto& [s, f] : k->methods) if (s == m) { owner = symName((int)k->name) + "." + symName(m); break; }
      auto body = defs.find("f:" + owner);  // its parameters: a call it rejected never entered it
      h = mix(mix(fnvStr(owner), body == defs.end() ? 0 : body->second), chain(n.substr(0, sp)));
      return true;
    }
  }
  return false;
}

// ---- the cache ----
struct Entry { uint64_t body = 0; char code = 'e'; bool pure = false; std::vector<std::pair<std::string, uint64_t>> items; };
TestRun opts;
std::string cachePath, binId;
std::map<std::string, Entry> old, fresh;
std::unordered_map<const TestCase*, std::string> keyOf;
std::unordered_set<const TestCase*> cached;
std::vector<std::string> keys;  // every test's, in order
const TestCase* current;
[[maybe_unused]] int parent;
bool icsCleared;
int sharedHits;  // tests cached by the shared cache's entries

[[maybe_unused]] std::string esc(const std::string& s) {
  std::string o;
  for (char c : s) o += c == '\\' ? "\\\\" : c == '\t' ? "\\t" : c == '\n' ? "\\n" : std::string(1, c);
  return o;
}
std::string unesc(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++)
    if (s[i] != '\\' || i + 1 == s.size()) o += s[i];
    else o += s[++i] == 't' ? '\t' : s[i] == 'n' ? '\n' : s[i];
  return o;
}
std::string hex(uint64_t v) { char b[20]; snprintf(b, sizeof b, "%llx", (unsigned long long)v); return b; }
uint64_t unhex(const std::string& s) { return strtoull(s.c_str(), nullptr, 16); }

#if !__wasm__
std::string binaryId() {  // the fut that recorded a trace: another build may run the same code differently
  char path[4096];
  uint32_t n = sizeof path;
  struct stat st;
  if (_NSGetExecutablePath(path, &n) || stat(path, &st)) return "";
  return hex((uint64_t)st.st_size) + "-" + hex((uint64_t)st.st_mtimespec.tv_sec * 1000000000ull + st.st_mtimespec.tv_nsec) + "-" + hex((uint64_t)st.st_ino);
}
#else
std::string binaryId() { return ""; }
#endif

// The cache's text: a header line, then each test ("T key \t body \t code \t pure") and the items its trace holds.
void parse(const std::string& text, const std::string& header, std::map<std::string, Entry>& into) {
  size_t at = 0;
  auto line = [&](std::string& l) {
    if (at >= text.size()) return false;
    size_t e = text.find('\n', at);
    if (e == std::string::npos) e = text.size();
    return l = text.substr(at, e - at), at = e + 1, true;
  };
  std::string l;
  if (!line(l) || l != header) return;  // another fut (or format) recorded it: nothing holds
  Entry* e = nullptr;
  while (line(l)) {
    size_t t1 = l.find('\t');
    if (t1 == std::string::npos) continue;
    if (l.starts_with("T ")) {
      size_t t2 = l.find('\t', t1 + 1), t3 = t2 == std::string::npos ? t2 : l.find('\t', t2 + 1);
      if (t3 == std::string::npos) { e = nullptr; continue; }
      e = &into[unesc(l.substr(2, t1 - 2))];
      *e = {unhex(l.substr(t1 + 1, t2 - t1 - 1)), l[t2 + 1], l.substr(t3 + 1) == "1", {}};
    } else if (e) e->items.push_back({unesc(l.substr(0, t1)), unhex(l.substr(t1 + 1))});
  }
}
std::string cacheText(const std::string& header, const std::map<std::string, Entry>& entries, const std::vector<std::string>* order) {
  std::string o = header + "\n";
  auto one = [&](const std::string& k, const Entry& e) {
    o += "T " + esc(k) + "\t" + hex(e.body) + "\t" + e.code + "\t" + (e.pure ? "1" : "0") + "\n";
    for (auto& [item, h] : e.items) o += esc(item) + "\t" + hex(h) + "\n";
  };
  if (!order) for (auto& [k, e] : entries) one(k, e);
  else for (auto& k : *order) if (auto it = entries.find(k); it != entries.end()) one(k, it->second);
  return o;
}
void load() {
  std::string text;
  if (!cachePath.empty() && readFile(cachePath, text)) parse(text, "fut tests 1 " + binId, old);
}

// ---- the shared cache (fut test --cache dir|url) ----
// Passes recorded on one machine hold on another that has the same fut (by its bytes, not where it is) and the same
// code: entries name files from the project's root ("@/", the directory holding .git) or the standard library's
// ("@std/"), so checkouts in different places share them. One object per test file (and fut), merged on each write.
std::string sharedAt, sharedName, sharedHeader, projectRoot, sharedMain;  // (sharedMain: the test file, canonical)
std::map<std::string, Entry> remote;  // its entries that may hold here, by local key
std::string sharedPath(const std::string& p) {  // a local path -> its shared name, "" if it is in neither root
  if (!stdRoot.empty() && p.starts_with(stdRoot + "/")) return "@std/" + p.substr(stdRoot.size() + 1);
  if (!projectRoot.empty() && p.starts_with(projectRoot + "/")) return "@/" + p.substr(projectRoot.size() + 1);
  return "";
}
std::string localPath(const std::string& p) {
  if (p.starts_with("@std/")) return stdRoot.empty() ? "" : stdRoot + "/" + p.substr(5);
  if (p.starts_with("@/")) return projectRoot + "/" + p.substr(2);
  return "";
}
// A key ("path \t name") or an item ("t:path") converted by f; false if a path has no counterpart.
bool convert(std::string& s, bool item, std::string (*f)(const std::string&)) {
  if (item && !s.starts_with("t:")) return true;
  size_t a = item ? 2 : 0, b = item ? s.size() : s.find('\t');
  if (b == std::string::npos) return false;
  std::string p = f(s.substr(a, b - a));
  return !p.empty() && (s = s.substr(0, a) + p + s.substr(b), true);
}
bool convert(std::string& key, Entry& e, std::string (*f)(const std::string&)) {
  if (!convert(key, false, f)) return false;
  for (auto& [item, h] : e.items) if (!convert(item, true, f)) return false;
  return true;
}
#if !__wasm__
std::string binaryHash() {  // the fut binary by its bytes: the same build anywhere
  char path[4096];
  uint32_t n = sizeof path;
  std::string bytes;
  if (_NSGetExecutablePath(path, &n) || !readFile(path, bytes)) return "";
  uint64_t h = FNV;
  size_t i = 0;
  for (; i + 8 <= bytes.size(); i += 8) {
    uint64_t w;
    memcpy(&w, bytes.data() + i, 8);
    h = mix(h ^ (h >> 29), w);
  }
  for (; i < bytes.size(); i++) h = mix(h, (unsigned char)bytes[i]);
  return hex(h) + "-" + hex(bytes.size());
}
std::vector<std::pair<std::string, std::string>> authHeaders() {
  const char* t = getenv("FUT_TEST_CACHE_TOKEN");
  if (t && *t) return {{"Authorization", std::string("Bearer ") + t}};
  return {};
}
bool isUrl(const std::string& s) { return s.starts_with("http://") || s.starts_with("https://"); }
bool sharedGet(std::string& text) {  // false: it couldn't be read (said once); nothing there yet is "" and true
  text.clear();
  std::string at = sharedAt + "/" + sharedName;
  if (!isUrl(sharedAt)) return readFile(at, text), true;
  long status = 0;
  std::string err;
  if (!httpCall("GET", at, "", authHeaders(), status, text, err) || (status != 200 && status != 404)) {
    fprintf(stderr, "fut test: the shared cache: GET %s: %s\n", at.c_str(), err.empty() ? ("status " + std::to_string(status)).c_str() : err.c_str());
    return text.clear(), false;
  }
  if (status == 404) text.clear();
  return true;
}
void sharedPut(const std::string& text) {
  std::string at = sharedAt + "/" + sharedName;
  if (!isUrl(sharedAt)) {
    for (size_t i = 1; (i = at.find('/', i)) != std::string::npos; i++) mkdir(at.substr(0, i).c_str(), 0755);
    std::string tmp = at + "." + std::to_string(getpid());
    if (FILE* f = fopen(tmp.c_str(), "w")) {
      bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
      if (fclose(f) || !ok || rename(tmp.c_str(), at.c_str())) unlink(tmp.c_str());
    }
    return;
  }
  long status = 0;
  std::string out, err;
  auto hs = authHeaders();
  hs.push_back({"Content-Type", "text/plain"});
  if (!httpCall("PUT", at, text, hs, status, out, err) || status < 200 || status > 299)
    fprintf(stderr, "fut test: the shared cache: PUT %s: %s\n", at.c_str(), err.empty() ? ("status " + std::to_string(status)).c_str() : err.c_str());
}
bool sharedReady() {  // where this file's object is (the binary's hash: read only when the cache is used)
  if (sharedAt.empty()) return false;
  if (!sharedName.empty()) return true;
  for (std::string d = sharedMain.substr(0, sharedMain.rfind('/')); !d.empty(); d = d.substr(0, d.rfind('/'))) {
    struct stat st;
    if (!stat((d + "/.git").c_str(), &st)) { projectRoot = d; break; }
  }
  if (projectRoot.empty()) projectRoot = sharedMain.substr(0, sharedMain.rfind('/'));
  std::string name = sharedPath(sharedMain), bin = name.empty() ? "" : binaryHash();
  if (bin.empty()) return sharedAt.clear(), false;
  sharedName = bin + "/" + hex(fnvStr(name)) + ".tests", sharedHeader = "fut shared tests 1 " + bin + " " + name;
  return true;
}
void sharedLoad() {
  if (!sharedReady()) return;
  std::string text;
  if (!sharedGet(text)) return sharedAt.clear();  // (unreachable: said once, then not asked again this run)
  std::map<std::string, Entry> got;
  parse(text, sharedHeader, got);
  for (auto& [k, e] : got) {
    std::string key = k;
    if (convert(key, e, localPath)) remote[key] = std::move(e);
  }
}
void sharedSave(const std::map<std::string, Entry>& fresh) {
  // Written to by whoever may: a directory, or a URL with a token (CI's, say); without one a URL is only read.
  if (sharedAt.empty() || (isUrl(sharedAt) && !getenv("FUT_TEST_CACHE_TOKEN")) || !sharedReady()) return;
  std::map<std::string, Entry> mine;  // this run's results, by shared key: passes to add, the rest to drop
  for (auto& [key, entry] : fresh) {
    std::string k = key;
    Entry e = entry;
    if (convert(k, e, sharedPath)) mine[k] = std::move(e);
  }
  bool adds = false;
  for (auto& [k, e] : mine) adds |= e.code == 'p' && e.pure && !e.items.empty();
  if (!adds) return;
  std::string text;
  std::map<std::string, Entry> all;
  if (!sharedGet(text)) return;  // (read again just before writing: other machines may have added theirs)
  parse(text, sharedHeader, all);
  std::string before = cacheText(sharedHeader, all, nullptr);
  for (auto& [k, e] : mine)
    if (e.code == 'p' && e.pure && !e.items.empty()) all[k] = e;
    else all.erase(k);
  if (std::string after = cacheText(sharedHeader, all, nullptr); after != before) sharedPut(after);
}
#else
void sharedLoad() {}
void sharedSave(const std::map<std::string, Entry>&) {}
#endif

bool same(const TestCase& t, const Entry& e) {  // everything it used is as it was
  if (e.body != t.hash || e.items.empty()) return false;
  for (auto& [item, h] : e.items) {
    uint64_t now;
    if (!itemHash(item, now) || now != h) return false;
  }
  return true;
}
bool holds(const TestCase& t, const Entry& e) { return e.code == 'p' && e.pure && same(t, e); }
}  // namespace

uint64_t* traceMark(const std::string& owner) {
  auto [it, added] = markOf.try_emplace(owner, marks.size());
  if (added) marks.push_back(0), markName.push_back(owner);
  return &marks[it->second];
}
void traceRef(const std::string& owner, int sym) { refs[owner].insert(sym); }
void traceLookup(int64_t cls, int sym) { Locked l(lookMu); lookups.insert({cls, sym}); }
void traceCalled(int fn) {  // a call to function fn was rejected (its parameters) without entering it
  if (std::string q = symName(fn); defs.count("f:" + q)) *traceMark(q) = 1;
}
void traceImpure() { impure.store(true, std::memory_order_relaxed); }
void traceDefine(const std::string& item, uint64_t hash) { defs[item] = hash; }
void traceClass(const std::string& cls, const std::string& super, uint64_t shape) { classes[cls] = {super, shape}; }
void traceMethod(const std::string& q, const std::string& cls) { methodClass[q] = cls; }
std::string traceTestRefs(uint64_t testHash) { return "T:" + hex(testHash); }

void traceBegin(const TestRun& o) {
  opts = o, traceOn = !WASM && !o.isolates;
#if !__wasm__
  parent = getpid();
#endif
}
int testsToRun(const std::vector<TestCase>& tests) {
  if (!traceOn) return 1;
  std::string main = canonicalPath(mainFile);
  size_t slash = main.rfind('/');
  std::string dir = main.substr(0, slash + 1), stem = main.substr(slash + 1);
  cachePath = dir + ".fut-cache/" + stem.substr(0, stem.rfind('.')) + ".tests", binId = binaryId();
  if (binId.empty()) cachePath.clear();
  load(), sharedMain = main;
  std::unordered_map<std::string, int> seen;
  std::unordered_map<std::string, std::string> canon;  // (a realpath each: once per file, not per test)
  int run = 0;
  std::vector<const TestCase*> misses;  // not cached here: the shared cache is asked about these
  for (auto& t : tests) {
    auto [c, fresh] = canon.try_emplace(t.file);
    if (fresh) c->second = canonicalPath(t.file);
    std::string k = c->second + "\t" + t.name;
    if (int n = seen[k]++) k += "#" + std::to_string(n + 1);
    keyOf[&t] = k, keys.push_back(k);
    if (!t.pending.empty() || !testChosen(opts, t)) continue;
    auto it = old.find(k);
    if (opts.changed && it != old.end() && holds(t, it->second)) cached.insert(&t);
    else if (it != old.end() && same(t, it->second)) run++;  // (it ran this code here, impure or failing: no one has a pass)
    else misses.push_back(&t);
  }
  if (opts.changed && !misses.empty() && !sharedAt.empty()) sharedLoad();
  for (const TestCase* t : misses) {
    const std::string& k = keyOf[t];
    if (auto r = remote.find(k); opts.changed && r != remote.end() && holds(*t, r->second))
      cached.insert(t), old[k] = r->second, sharedHits++;  // (kept here too: the next run needn't ask)
    else run++;
  }
  return opts.changed ? run : 1;
}
bool traceCached(const TestCase& t) { return cached.count(&t); }
void traceStart(const TestCase& t) {
  current = &t;
  // The top level has run (its trace is every test's). Its method caches go, so each test's lookups miss once and are seen.
  if (traceOn && !icsCleared) clearICs(), icsCleared = true;
}
bool traceNames(const char* name) {
  int sym = intern(name);
  for (auto& [owner, syms] : refs) if (syms.count(sym)) return true;
  return false;
}
// The warm runner (main.cpp) runs test after test in one process: each starts from the trace the top level left.
void traceWarm(bool start) {
  static std::vector<uint64_t> top;
  static std::set<std::pair<int64_t, int>> topLookups;
  static bool topImpure;
  if (start) {
    top.assign(marks.begin(), marks.end()), topImpure = impure.load(std::memory_order_relaxed);
    Locked l(lookMu);
    topLookups = lookups;
    return;
  }
  for (size_t i = 0; i < marks.size(); i++) marks[i] = i < top.size() ? top[i] : 0;
  impure.store(topImpure, std::memory_order_relaxed);
  if (traceOn) icLogReset(), icsCleared = true;
  Locked l(lookMu);
  lookups = topLookups;
}
std::string traceReport(const TestCase& t) {
#if __wasm__
  return "";
#else
  if (!traceOn || getpid() == parent) return "";
  std::set<std::string> items;
  auto named = [&](const std::string& owner) {
    auto it = refs.find(owner);
    if (it == refs.end()) return;
    for (int s : it->second)
      if (Global* g = findGlobal(s)) {
        if (g->kind == 'v') items.insert("v:" + symName(s));
        else if (g->kind == 'c') items.insert("c:" + symName(s));
      }
  };
  for (size_t i = 0; i < marks.size(); i++)
    if (marks[i]) items.insert("f:" + markName[i]), named(markName[i]);
  {
    Locked l(lookMu);
    for (auto [c, m] : lookups) items.insert("l:" + symName((int)c) + " " + symName(m));
  }
  named("<top>"), named(traceTestRefs(t.hash));
  for (auto& [item, h] : defs) if (item.starts_with("t:")) items.insert(item);
  std::string o(1, '\0');
  o += impure.load(std::memory_order_relaxed) ? 'i' : 'p';
  for (auto& item : items) {
    uint64_t h;
    if (!itemHash(item, h)) return std::string(1, '\0') + 'i';  // something it used has no hash: never cached
    o += esc(item) + "\t" + hex(h) + "\n";
  }
  return o;
#endif
}
void traceResult(char code, const std::string& trace) {
  if (!traceOn || !current || !keyOf.count(current)) return;
  Entry& e = fresh[keyOf[current]];
  e = {current->hash, code, !trace.empty() && trace[0] == 'p', {}};
  for (size_t at = 1; at < trace.size();) {
    size_t nl = trace.find('\n', at), tab = trace.find('\t', at);
    if (nl == std::string::npos || tab == std::string::npos || tab > nl) break;
    e.items.push_back({unesc(trace.substr(at, tab - at)), unhex(trace.substr(tab + 1, nl - tab - 1))});
    at = nl + 1;
  }
  current = nullptr;
}
void traceEnd() {
#if !__wasm__
  if (!traceOn || cachePath.empty()) return;
  std::map<std::string, Entry> now;
  for (auto& k : keys) {
    auto it = fresh.find(k);
    if (it == fresh.end() && (it = old.find(k)) == old.end()) continue;  // (tests that are gone are dropped)
    now[k] = it->second;
  }
  std::string o = cacheText("fut tests 1 " + binId, now, &keys);
  std::string dir = cachePath.substr(0, cachePath.rfind('/')), tmp = cachePath + "." + std::to_string(getpid());
  mkdir(dir.c_str(), 0755);
  if (FILE* f = fopen(tmp.c_str(), "w")) {  // written whole, then renamed over: a concurrent run reads one or the other
    bool ok = fwrite(o.data(), 1, o.size(), f) == o.size();
    if (fclose(f) || !ok || rename(tmp.c_str(), cachePath.c_str())) unlink(tmp.c_str());
  }
  sharedSave(fresh);
#endif
}
void traceShared(const std::string& at) {
  sharedAt = at;
  while (sharedAt.size() > 1 && sharedAt.back() == '/') sharedAt.pop_back();
}
int traceSharedHits() { return sharedHits; }
