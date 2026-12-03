// The compiler's types and state shared by its translation units: compile.cpp's (tier 1 and tier 2, over gen_a64.h or
// gen_wasm.h) and opt.cpp's (the same parser over gen_ir.h, for the optimizing tier). The state is defined in compile.cpp.
#pragma once
#include "compile.h"
#include <charconv>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <unordered_set>

inline uint64_t fnv(const char* a, const char* b) {
  uint64_t h = 1469598103934665603ull;
  for (; a < b; a++) h = (h ^ (uint8_t)*a) * 1099511628211ull;
  return h;
}
// A function's source and where it is installed, so it can be compiled again once it is hot.
struct Tier { std::string name, text, file; int line = 0, cls = -1, sym = -1; bool init = false; CodeUnit *stub = nullptr, *body = nullptr, *fast = nullptr; Fn* fn = nullptr; bool failed = false; int samples = 0;
  int hotIc = -1;        // its tier-1 body's call counter (an inline cache's word), or -1
  bool wasHot = false;   // it has been in tier 2: a body compiled again (a reload) starts nearly hot (seedHot)
             std::vector<FieldSite> fieldSites, callSites; std::vector<int> indexSites, ctorSites; std::vector<ArithSite> arithSites; bool specStores = false;  // specStores: opt code assumes stores' caches (reload retires it)
             // on-stack replacement: tier 1's back-edge safepoints and loops (Fun::pollSites, loopSigs), its frame's
             // callee-saved pairs, each loop's enclosing loop, each loop's way into OSR code (nullptr: it failed to
             // compile), and the OSR code (one compile has ways into several loops: opt.cpp optOSR)
             std::vector<std::pair<u32, int>> pollSites; std::vector<uint64_t> loopSigs; std::vector<int> loopOuter; int pairs = 0, fpairs = 0;
             std::vector<std::pair<int, CodeUnit*>> osr; std::vector<CodeUnit*> osrCode;
             std::vector<LambdaSite> lambdas;  // (Fun::lambdaSites, positions from text's start)
             // a lambda's own (key: its map key; text from its parameters): its captures, as locals of a stand-in
             // for the function it was made in, with what tier 1 knew of them (declared types; a captured self's class)
             bool inlinable = false;  // small, no lambdas or contract (the optimizing tier may compile it into a caller)
             bool inv = false;  // a method that checks its class's invariants when an outside call ends
             std::vector<std::string> inlined;  // the functions its optimized code inlined (a reload of one retires it)
             std::vector<InlineSite> optInl;    // and where (Code::inl: a line's inlined function, for wika perf's deopts)
             bool lam = false, arrow = false; int lambdaName = -1, capCls = -1, capSelf = 0; std::string key, owner;
             std::vector<std::pair<int, LV>> caps; std::vector<Fun::Local> capLocals;
             // deopt feedback (natively): failures resuming the generic copy at each tick (tierDeopt); the ticks the
             // next compile speculates nothing at; recompiles so far; the arguments it was compiled for
             std::map<int, int> fails; std::set<int> noSpec; int recompiles = 0; u32 spec = 0;
             // what an operation's operands were where their checks failed, by tick (a nibble each, a's low: see
             // tierDeopt), so the next compile takes vectors apart there (gen_ir.h vecOp); the shapes when the tick
             // was last compiled again; and the ticks where taking them apart failed too
             std::map<int, uint8_t> shapes, shapesSeen; std::set<int> vecBad; int learned = 0; };
void seedHot(Tier* t, const std::string& key);  // a hot counter starting nearly hot: t was in tier 2 before, or wika --warm's profile saw it there
bool optTierUp(Tier& t, u32 numArgs);  // opt.cpp: the optimizing tier (unless WIKA_OPT=0; wasm: optWasm)
CodeUnit* optOSR(Tier& t, int loop);        // opt.cpp: t optimized, entered at loop `loop` from a tier-1 frame (or nullptr; other loops' ways in: t.osr)
void osrDrop(Tier& t);                 // compile.cpp: t's OSR code goes
void tierStays(const Tier& t, const std::string& why);  // compile.cpp: t isn't optimized (why; "": it stays in tier 1): -v's line, the profile's record
extern std::unordered_map<std::string, Tier> tiers;  // by owner; nodes are stable, so tier-1 code embeds their address
struct Pend { CodeUnit* stub; Fn* fn; int arity; Code k; std::string owner; bool lambda; Tier tier; uint64_t env = 0; };  // body to install + stub to repoint
struct At { const char* p; int line; std::string file; const char* src; };  // a place in the source, for errors found later
struct Member { int sym; bool over; At at; };                                // a method as written (for the override check)
struct ClassDef {
  int sym, super;
  std::vector<std::pair<int, Fn*>> methods;
  std::vector<Member> written;
  std::vector<std::pair<int, V>> fields;  // declared: `var name [: type] [= constant]`
  std::vector<std::pair<int, K>> collectionInits;
  std::vector<Class::FieldType> ftypes;   // those with a type
  uint8_t sum = 0;                        // Class::sum: 1 an enum, 2 a variant
};
// enum Shape { Circle(r: num) Rect(w, h) Empty }: a closed class Shape with no instances, and a closed subclass of it
// per variant, named Shape.Circle, whose declared fields are the variant's. Shape.Circle(2) makes one; match takes
// them apart. Kept across compiles (the REPL), by the enum's symbol.
struct VariantDef { int raw, sym; std::vector<int> fields; };
struct EnumDef { int raw; std::vector<VariantDef> vs; };
extern std::unordered_map<int, EnumDef> enumDefs;
struct FieldUse { int cls, sym; At at; };  // `self.name` in a method: checked against declared fields
// `x.name` where x is a variable with a declared type (a shape, or a class): checked against that type's fields once
// every type is known. Stores to x are checked, so x has its type wherever it is used.
inline int editDistance(const std::string& a, const std::string& b) {  // for "did you mean"; swapping two neighbours is one edit
  std::vector<int> two(b.size() + 1), prev(b.size() + 1), row(b.size() + 1);
  for (size_t j = 0; j <= b.size(); j++) row[j] = (int)j;
  for (size_t i = 1; i <= a.size(); i++) {
    two.swap(prev), prev.swap(row);  // two: row i - 2, prev: row i - 1
    row[0] = (int)i;
    for (size_t j = 1; j <= b.size(); j++) {
      row[j] = std::min({prev[j] + 1, row[j - 1] + 1, prev[j - 1] + (a[i - 1] != b[j - 1])});
      if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) row[j] = std::min(row[j], two[j - 2] + 1);
    }
  }
  return row[b.size()];
}
struct TypedUse { int path, sym; At at; bool call; std::string var; };
constexpr uint64_t TY_NILLIT = TY_OPT;  // a static type (never a declared one): the value nil, as written
// A fn/method in the source. retNum: it declares `: num`, so a direct call's result is known to be a number.
struct Span { const char *start = nullptr, *end = nullptr; int line = 0, endLine = 0, arity = 0, opt = 0; bool retNum = false, rest = false;  // opt: its optional parameters; rest: its last is ...xs
  int shape() const { return arity | opt << 16 | rest << 24; }
  // its parameters' types as written (where each starts, or null: none), read when a call first wants them (paramType)
  std::vector<std::pair<const char*, int>> typeAt;
  std::string file;
  const char* src = nullptr;
  std::vector<uint64_t> types;
  bool typesRead = false;
  const char* resultAt = nullptr;  // its result's type as written (after `:`), read as types are
  int resultLine = 0;
  uint64_t result = 0; };
// A contract's clause: where its condition starts, and whether it calls anything (then the checks run in a
// transaction that always rolls back, with no effects allowed: checking a contract changes nothing).
struct Clause { At at; bool calls = false; };
// A function's contract: the requires and ensures clauses between its signature and its body. fn: its `fn`; olds:
// each old( in ensures.
struct SpecFn { At fn; std::string name; std::vector<Clause> pre, post; std::vector<At> olds; bool calls = false; };
// A class's contract: its invariants, and its methods that have contracts (in order). at: the class's name, as
// written there (name).
struct ClassSpec { At at; std::string name; std::vector<Clause> invariants; std::vector<int> methods; };
// Each fn/method's parameter and result types (0: none), as last compiled: an override must declare the same.
// eff: it declares effects (effMask, as written: effText), so an override must declare a subset.
struct Sig { int opt = 0; bool rest = false; std::vector<uint64_t> types; std::string text; bool eff = false; uint64_t effMask = 0; std::string effText; std::vector<int> params; };
// Each effect's operations (qualified effect symbol -> (operation symbol, arity)), as last compiled: what performs
// and handlers compile against when the effect is not in the files being compiled (the REPL).
using EffOps = std::unordered_map<int, std::vector<std::pair<int, int>>>;
extern EffOps effectOps;
extern std::unordered_map<std::string, Sig> sigs;
struct Rec { uint64_t text, env; int line, arity; CodeUnit* body; std::vector<CodeUnit*> lambdas; bool repl; };  // what is installed now
extern std::unordered_map<std::string, Rec> recs;
extern std::unordered_map<int, uint64_t> varText;  // top-level var -> hash of its declaration's source
extern std::map<std::pair<int, int>, Fn*> methodFns;  // (class sym, method sym): one Fn per method, kept across reloads
// Files: every imported file has a prefix (its stem, made unique). Its private top-level names are "prefix.name",
// so two files' private names never clash and other files can't reach them. A file imported `as` a name (a module)
// declares all its names that way, and other files reach its `pub` ones as alias.name. In a file imported plainly,
// `pub` names are global. The program's own file has no prefix: its names are global.
inline std::string base(const std::string& path) { return path.substr(path.rfind('/') + 1); }
extern std::vector<CodeUnit*> testBodies;
extern std::unordered_map<std::string, uint64_t> testsSeen;
extern std::unordered_map<std::string, CodeUnit*> invBodies;  // each class's hidden invariant method, installed
extern std::vector<std::string> modulesPending;
struct Namespaces {
  std::unordered_map<std::string, std::string> nsOf;  // imported file -> unique prefix
  std::unordered_map<std::string, bool> isModule;  // imported file -> imported with a name
  std::unordered_map<std::string, std::vector<std::string>> plainModules;
  std::unordered_map<std::string, std::unordered_map<int, std::string>> aliases;
  std::string entryDir, entryPath;
  std::unordered_map<std::string, std::string> pkgPreOf;  // package dir -> prefix
  std::unordered_map<std::string, std::unordered_set<int>> surfaceOf;  // prefix -> interface names
  bool prefixTaken(const std::string& p, const std::string& self) {
    for (auto& [f, q] : nsOf) if (f != self && q == p) return true;
    for (auto& [d, q] : pkgPreOf) if (d != self && q == p) return true;
    return false;
  }
};
extern Namespaces installedNames;
// The sources of the code running now, and of the code the last compile replaced (what a failed reload goes back
// to); while the previous code is restored, files are read from `overlay` rather than from disk.
using Sources = std::vector<std::pair<std::string, std::string>>;
extern Sources installed, replaced;
extern const Sources* overlay;
inline bool readSource(const std::string& path, std::string& out, const CompileCheck* check) {
  if (check) for (auto& [file, text] : check->buffers)
    if (file == path) return out = text, true;
  if (!overlay) return readFile(path, out);
  for (auto& [f, text] : *overlay) if (f == path) return out = text, true;
  return false;
}

// All of this state belongs to one editor check. Compiler symbols (including qualified names)
// and frame homes are temporary. The index sent to the editor identifies bindings by source site.
struct Navigation {
  using Site = CompileSymbols::Site;
  using Role = CompileSymbols::Role;
  CompileSymbols& out;
  struct Source {
    const char* start;
    size_t bytes;
    int file;
    const LoweredView* lowered;
    const std::string* original;
  };
  std::unordered_map<std::string, Source> sources;
  std::map<Site, int> declared;
  std::unordered_map<int, int> globals, supers, constructors;
  std::map<std::pair<int, int>, int> fields, methods, aliases, operations;
  std::unordered_set<int> reassigned;
  std::unordered_map<int, uint64_t> paramTypes;
  const char *ctorStart = nullptr, *ctorEnd = nullptr;
  int ctorClass = -1;
  struct MemberUse { Site site; int name, cls, binding; uint64_t type; bool call, super; Role role; int path = 0; };
  std::vector<MemberUse> members;

  Site site(const std::string& file, const char* start, const Tok& t) const {
    auto s = sources.find(file);
    if (t.t != T_ID || s == sources.end() || s->second.start != start) return {};
    auto pos = uintptr_t(t.p), base = uintptr_t(start);
    if (pos < base || pos - base >= s->second.bytes || !idc(*t.p)) return {};
    const char* end = t.p + 1;
    while (idc(*end) || dig(*end)) end++;
    size_t length = end - t.p, offset = pos - base;
    if (auto* lowered = s->second.lowered) offset = lowered->origin(offset, length);
    if (offset == std::string::npos) return {};
    return {s->second.file, int(offset), int(length)};
  }
  void use(Site site, int id, Role role = CompileSymbols::Read) {
    if (site.file < 0 || id < 0) return;
    if (role == CompileSymbols::Read) {
      const auto& src = sources.at(out.files[site.file]);
      if (src.lowered && std::binary_search(src.lowered->writes.begin(), src.lowered->writes.end(), size_t(site.offset)))
        role = CompileSymbols::Write;
    }
    out.occurrences.push_back({site, id, role});
  }
  std::string_view keyword(Site site) const {
    const auto& src = sources.at(out.files[site.file]);
    if (!src.lowered) return {};
    const std::string& text = *src.original;
    size_t end = site.offset;
    while (end && (text[end - 1] == ' ' || text[end - 1] == '\t')) end--;
    size_t start = end;
    while (start && (idc(text[start - 1]) || dig(text[start - 1]))) start--;
    return std::string_view(text).substr(start, end - start);
  }
  int declare(Site site, const Tok& t, std::string_view kind, std::string_view container, int earlier = -1) {
    if (site.file < 0) return -1;
    auto [it, fresh] = declared.emplace(site, earlier >= 0 ? earlier : int(out.declarations.size()));
    if (fresh) {
      if (earlier < 0) {
        std::string_view word = keyword(site);
        if ((kind == "fn" && word == "view") || (kind == "var" && word == "state")) kind = word;
        out.declarations.push_back({site, std::string(t.p, site.length), std::string(kind), std::string(container), {}});
      }
      use(site, it->second, CompileSymbols::Decl);
    }
    return it->second;
  }
  void collision(int first, int second) {
    if (first < 0 || second < 0 || first == second) return;
    Site a = out.declarations[first].site, b = out.declarations[second].site;
    out.collisions.push_back(std::minmax(a, b));
  }
  template <class Map, class Key> static int get(const Map& map, const Key& key) {
    auto it = map.find(key);
    return it == map.end() ? -1 : it->second;
  }
};
