// fut perf: what a program does in its hot code that it shouldn't, from a profile's counts, wall and samples passes
// (main.cpp runs them, or reads a .prof that has them). Each finding has a code (fut explain hot-alloc: its rule and
// fix), a key that stays the same while the code around it changes (code:file:function:what), the share of the
// sampled time on its line or in its function, and the reason the optimizing tier left it there. Hot: a function with
// 1% or more of the steps (calls and loop iterations) or of the samples, an allocation site with 1% or more of the
// allocations (and 1000 or more). With a baseline (an earlier --json report): which findings are new, which still
// there, which fixed, and how the wall time, allocations and steps moved.
#include "fut.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <sstream>
#include <unistd.h>
#include <climits>

using prof::Rec;

namespace {
using At = std::pair<std::string, int>;  // file, line
struct HotFn {
  std::string file, name, hash;
  int line = 0, end = 0;
  uint64_t calls = 0, iters = 0, allocs = 0, steps = 0;
  double self = 0;  // samples
  int findings = 0;
};
struct Finding {
  const char* code;
  std::string file, fn, what;  // what: the key's last part
  int line;
  const HotFn* f;
  double weight, time;  // time: % of the samples (-1: too few samples)
  uint64_t count;       // hot-alloc: allocations made here
  std::string msg, status;
};
std::string pct(double x) {
  char b[32];
  if (x > 0 && x < 0.1) return "under 0.1%";
  snprintf(b, sizeof b, x >= 10 || x == 0 ? "%.0f%%" : "%.1f%%", x);
  return b;
}
std::string base(const std::string& f) { return f.substr(f.rfind('/') == std::string::npos ? 0 : f.rfind('/') + 1); }
std::vector<std::string> split(const std::string& s, char c) {
  std::vector<std::string> o;
  std::stringstream ss(s);
  for (std::string x; std::getline(ss, x, c);) if (!x.empty()) o.push_back(x);
  return o;
}
const char* allocWhy(const std::string& kind) {
  if (kind == "new") return "the optimized code keeps it: it escapes (stored in a field, list or global, returned, or passed to a call it didn't inline)";
  if (kind == "call") return "a call makes it: a builtin's (str, push, a format) or a function's it didn't inline";
  if (kind == "list") return "a list literal, made each time";
  if (kind == "map") return "a map literal, made each time";
  if (kind == "closure") return "a closure, made each time (it captures the function's variables)";
  if (kind == "format") return "string formatting, each time";
  if (kind == "generic") return "an operation on values it doesn't know the types of (+ on strings makes a string)";
  if (kind == "access") return "a field or index of an object whose class it doesn't know";
  return "";
}
}  // namespace

int perfReport(const std::vector<Rec>& recs, bool json, bool check, const std::string& baseline, const std::string& mainFile) {
  auto have = prof::passes(recs);
  if (std::find(have.begin(), have.end(), "counts") == have.end() || std::find(have.begin(), have.end(), "wall") == have.end())
    return fputs("fut perf: the profile needs a counts pass and a wall pass (fut --replay log --profile out --passes counts,wall,samples f.fut)\n", stderr), 2;
  std::map<std::string, HotFn> fns;  // by file, name and line
  auto fkey = [](const Rec& r) { return r.str("file") + "\n" + r.str("name") + "\n" + r.str("line"); };
  struct Site { std::string file, name, kind; int line; uint64_t count, survived; };
  std::vector<Site> sites;
  std::map<At, double> lineSamples;
  uint64_t steps = 0, allocs = 0;
  double samples = 0, wallSeconds = 0;
  std::set<At> code;
  std::map<At, std::set<std::string>> allocKinds, generic;  // generic: op:side
  std::map<std::string, std::string> unopt;                  // function -> why
  std::map<std::string, std::pair<uint64_t, unsigned>> slow;  // function -> calls of its tier-1 body once hot, its optimized code's number arguments
  struct Deopt { std::string file, name, in; int line; unsigned shape; };
  std::vector<Deopt> deopts;
  for (auto& r : recs) {
    if (r.type == "profile") {
      if (r.pass == "counts") allocs = r.count("allocs");
      else if (r.pass == "wall") wallSeconds = r.num("seconds");
      else if (r.pass == "samples") samples = r.num("samples") - r.num("outside");
    } else if (r.type == "fn" && r.pass == "counts") {
      HotFn& f = fns[fkey(r)];
      f.file = r.str("file"), f.name = r.str("name"), f.hash = r.str("hash"), f.line = (int)r.num("line"), f.end = (int)r.num("end");
      f.calls = r.count("calls"), f.iters = r.count("iters"), f.allocs = r.count("allocs"), f.steps = f.calls + f.iters;
      steps += f.steps;
    } else if (r.type == "fn" && r.pass == "samples" && r.has("line")) fns[fkey(r)].self = r.num("self");
    else if (r.type == "line" && r.pass == "samples") lineSamples[{r.str("file"), (int)r.num("line")}] += r.num("self");
    else if (r.type == "allocsite" && r.pass == "counts")
      sites.push_back({r.str("file"), r.str("name"), r.str("kind"), (int)r.num("line"), r.count("count"), r.count("survived")});
    else if (r.pass != "wall") continue;
    else if (r.type == "opt") {
      std::string file = r.str("file");
      for (auto& l : split(r.str("code"), ',')) code.insert({file, atoi(l.c_str())});
      for (auto& a : split(r.str("alloc"), ',')) allocKinds[{file, atoi(a.c_str())}].insert(a.substr(a.find(':') + 1));
      for (auto& g : split(r.str("generic"), ',')) generic[{file, atoi(g.c_str())}].insert(g.substr(g.find(':') + 1));
    } else if (r.type == "unopt" && !r.str("name").empty()) {
      std::string w = r.str("why");
      unopt[r.str("name")] = r.has("tier1") ? "it stays in tier 1" : w.starts_with("opt: ") ? "it has " + w.substr(5) : w;
    } else if (r.type == "slowcalls" && !r.has("none")) slow[r.str("name")] = {r.count("n"), (unsigned)r.num("spec")};
    else if (r.type == "deopt") deopts.push_back({r.str("file"), r.str("name"), r.str("in"), (int)r.num("line"), (unsigned)r.num("shape")});
  }
  for (auto it = fns.begin(); it != fns.end();) it = it->second.name.empty() || it->second.name == "<top>" ? fns.erase(it) : std::next(it);
  bool timed = samples >= 30;  // (fewer: no time shares)
  auto timeOf = [&](const HotFn* f) { return timed && f ? 100 * f->self / samples : -1.0; };
  auto lineTime = [&](const At& at, const HotFn* f) {
    if (!timed) return -1.0;
    auto it = lineSamples.find(at);
    return it != lineSamples.end() ? 100 * it->second / samples : timeOf(f) >= 0 ? 0.0 : -1.0;
  };
  auto hot = [&](const HotFn& f) { return (f.steps * 100 >= steps && f.steps >= 1000) || (timed && f.self * 100 >= samples); };
  auto fnAt = [&](const std::string& file, int line) -> const HotFn* {  // the innermost function whose lines hold it
    const HotFn* best = nullptr;
    for (auto& [k, f] : fns) if (f.file == file && f.line <= line && line <= f.end && (!best || f.line > best->line)) best = &f;
    return best;
  };
  auto named = [&](const std::string& name) -> const HotFn* { for (auto& [k, f] : fns) if (f.name == name) return &f; return nullptr; };
  auto runs = [](const HotFn* f) { return f ? " (" + std::to_string(f->calls) + " calls, " + std::to_string(f->iters) + " iterations)" : std::string(); };
  auto timeSaid = [](double t, const char* where) { return t >= 0 ? ", " + pct(t) + " of the time " + where : std::string(); };
  std::vector<Finding> out;
  uint64_t minAllocs = std::max<uint64_t>(1000, allocs / 100);
  auto skipped = [&](const HotFn* f) { auto it = f ? slow.find(f->name) : slow.end(); return it != slow.end() && it->second.first * 10 >= f->calls; };
  for (auto& s : sites) {
    if (s.count < minAllocs) continue;
    bool top = s.file.empty() || s.name == "(top)";
    if (s.file.empty()) s.file = mainFile;  // (the program's top level: no function ran)
    At at{s.file, s.line};
    const HotFn* f = top ? nullptr : named(s.name);
    bool optimized = code.count(at) && !skipped(f);
    auto kinds = allocKinds.find(at);
    if (optimized && kinds == allocKinds.end()) continue;  // (the optimizing tier's code makes none here)
    std::string why;
    if (!optimized) why = code.count(at) ? "most calls ran its unoptimized code" : top ? "the top level isn't optimized: move the loop into a function" : "this line never ran optimized";
    else for (auto& k : kinds->second) if (*allocWhy(k)) why += (why.empty() ? "" : "; or ") + std::string(allocWhy(k));
    double t = lineTime(at, f);
    out.push_back({"hot-alloc", s.file, top ? "(top)" : s.name, s.kind, s.line, f, (double)s.count, t, s.count,
                   std::to_string(s.count) + " " + s.kind + " made here, in " + s.name + " (" + pct(100.0 * s.count / std::max<uint64_t>(allocs, 1)) +
                       " of all allocations" + timeSaid(t, "on this line") + "), " + std::to_string(s.survived) + " lived through a collection: " + why});
  }
  for (auto& [at, ops] : generic) {
    const HotFn* f = fnAt(at.first, at.second);
    if (!f || !hot(*f)) continue;
    std::string o, sides;
    for (auto& op : ops) {
      std::string sym = op.substr(0, op.find(':')), side = op.substr(op.find(':') + 1);
      o += (o.empty() ? "`" : ", `") + sym + "`";
      sides = side == "a" ? "its left operand" : side == "b" ? "its right operand" : "both operands";
    }
    double t = lineTime(at, f);
    out.push_back({"hot-generic", at.first, f->name, o, at.second, f, (double)f->steps, t, 0,
                   o + " here isn't always on numbers (" + sides + ", in " + f->name + runs(f) + timeSaid(t, "on this line") +
                       "): the optimized code calls the runtime for it each time"});
  }
  std::set<std::tuple<std::string, int, std::string>> said;
  for (auto& d : deopts) {
    if (!said.insert({d.file, d.line, d.in}).second) continue;
    const HotFn* f = named(d.in);
    auto shape = [](unsigned s) { return s == 1 ? std::string("a number") : s >= 2 && s <= 4 ? "an f32s of " + std::to_string(s) : s == 15 ? std::string("of mixed types") : std::string(); };
    std::string why = shape(d.shape & 15).empty() ? "" : "; its operand was " + shape(d.shape & 15) + (shape(d.shape >> 4).empty() ? "" : " and " + shape(d.shape >> 4));
    double t = timeOf(f);
    out.push_back({"hot-deopt", d.file, d.in, d.name, d.line, f, f ? (double)f->steps : 0, t, 0,
                   "the optimized code for " + d.in + (d.name != d.in ? " (" + d.name + ", inlined there)" : "") + " kept failing a check here and was compiled again" + why + runs(f) +
                       (t >= 0 ? ", " + pct(t) + " of the time in " + d.in : "")});
  }
  for (auto& [name, n] : slow) {
    const HotFn* f = named(name);
    if (!f || !hot(*f) || !skipped(f) || unopt.count(name)) continue;
    double t = timeOf(f);
    out.push_back({"hot-unoptimized", f->file, name, "passed over", f->line, f, (double)f->steps, t, 0,
                   name + "'s optimized code is passed over on " + std::to_string(n.first) + " of its " + std::to_string(f->calls) + " calls" + timeSaid(t, "in it") +
                       ": it was compiled for " + (n.second ? "numbers as the arguments that were numbers then" : "the arguments it was called with first") +
                       ", and these calls pass something else"});
  }
  for (auto& [name, why] : unopt) {
    const HotFn* f = named(name);
    if (!f || !hot(*f)) continue;
    double t = timeOf(f);
    out.push_back({"hot-unoptimized", f->file, name, "", f->line, f, (double)f->steps, t, 0, name + " isn't optimized: " + why + runs(f) + timeSaid(t, "in it")});
  }
  // most time first where there are samples enough; else by code, then steps or allocations
  static const std::map<std::string, int> order = {{"hot-unoptimized", 0}, {"hot-alloc", 1}, {"hot-deopt", 2}, {"hot-generic", 3}};
  std::stable_sort(out.begin(), out.end(), [&](auto& x, auto& y) {
    if (timed && x.time != y.time) return x.time > y.time;
    return order.at(x.code) != order.at(y.code) ? order.at(x.code) < order.at(y.code) : x.weight > y.weight;
  });
  auto keyOf = [](const Finding& x) { return std::string(x.code) + ":" + base(x.file) + ":" + x.fn + ":" + x.what; };
  for (auto& x : out) if (x.f) const_cast<HotFn*>(x.f)->findings++;
  // the baseline: an earlier report's findings, by key, and its totals
  std::set<std::string> before;
  std::vector<Rec> was;
  double bSeconds = -1, bAllocs = -1, bSteps = -1;
  if (!baseline.empty()) {
    std::string text;
    if (!readFile(baseline, text)) return fprintf(stderr, "fut perf: can't read the baseline %s\n", baseline.c_str()), 2;
    for (auto& r : prof::records(text))
      if (r.type == "finding") before.insert(r.str("key")), was.push_back(r);
      else if (r.type == "perf") bSeconds = r.num("seconds"), bAllocs = r.num("allocs"), bSteps = r.num("steps");
    for (auto& x : out) x.status = before.count(keyOf(x)) ? "still" : "new";
  }
  std::set<std::string> now;
  for (auto& x : out) now.insert(keyOf(x));
  std::vector<const Rec*> fixed;
  for (auto& r : was) if (!now.count(r.str("key"))) fixed.push_back(&r);
  size_t fresh = std::count_if(out.begin(), out.end(), [](auto& x) { return x.status == "new"; });
  // where the time goes: the hottest functions, by time (or steps), findings or none
  std::vector<const HotFn*> top;
  for (auto& [k, f] : fns) if (hot(f)) top.push_back(&f);
  std::sort(top.begin(), top.end(), [&](auto* a, auto* b) { return timed && a->self != b->self ? a->self > b->self : a->steps > b->steps; });
  if (top.size() > 8) top.resize(8);
  // a line's column: its first non-blank (the editors' file:line:col)
  std::map<std::string, std::vector<std::string>> srcs;
  auto col = [&](const std::string& file, int line) {
    auto it = srcs.find(file);
    if (it == srcs.end()) {
      std::vector<std::string> ls;
      std::string text;
      if (readFile(file, text)) {
        std::istringstream in(text);
        for (std::string l; std::getline(in, l);) ls.push_back(l);
      }
      it = srcs.emplace(file, std::move(ls)).first;
    }
    if (line < 1 || line > (int)it->second.size()) return 1;
    size_t c = it->second[line - 1].find_first_not_of(" \t");
    return c == std::string::npos ? 1 : (int)c + 1;
  };
  char cwd[PATH_MAX];
  std::string here = getcwd(cwd, sizeof cwd) ? std::string(cwd) + "/" : "";
  auto shown = [&](const std::string& f) { return !here.empty() && f.starts_with(here) ? f.substr(here.size()) : f; };
  auto num = [](double v) { char b[32]; snprintf(b, sizeof b, v == std::floor(v) && std::fabs(v) < 1e15 ? "%.0f" : "%.4g", v); return std::string(b); };
  if (json) {
    for (auto& x : out) {
      std::string o = "{\"type\":\"finding\",\"code\":\"" + std::string(x.code) + "\",\"key\":" + quoteJson(keyOf(x)) + ",\"file\":" + quoteJson(x.file) +
                      ",\"line\":" + std::to_string(x.line) + ",\"col\":" + std::to_string(col(x.file, x.line)) + ",\"fn\":" + quoteJson(x.fn);
      if (x.f) o += ",\"fnLine\":" + std::to_string(x.f->line) + ",\"fnEnd\":" + std::to_string(x.f->end) + ",\"hash\":" + quoteJson(x.f->hash) + ",\"steps\":" + std::to_string(x.f->steps);
      if (x.count) o += ",\"allocs\":" + std::to_string(x.count);
      if (x.time >= 0) o += ",\"time\":" + num(x.time);
      if (!x.status.empty()) o += ",\"status\":\"" + x.status + "\"";
      o += ",\"message\":" + quoteJson(x.msg) + ",\"rule\":" + quoteJson(codeRule(x.code)) + ",\"fix\":" + quoteJson(codeFix(x.code)) + "}";
      puts(o.c_str());
    }
    for (auto* r : fixed) printf("{\"type\":\"fixed\",\"code\":%s,\"key\":%s,\"file\":%s,\"line\":%s}\n", prof::field(r->f, "code").c_str(), prof::field(r->f, "key").c_str(),
                                 prof::field(r->f, "file").c_str(), prof::field(r->f, "line").c_str());
    for (auto* f : top) {
      std::string o = "{\"type\":\"hot\",\"fn\":" + quoteJson(f->name) + ",\"file\":" + quoteJson(f->file) + ",\"line\":" + std::to_string(f->line) + ",\"end\":" +
                      std::to_string(f->end) + ",\"hash\":" + quoteJson(f->hash) + ",\"calls\":" + std::to_string(f->calls) + ",\"iters\":" + std::to_string(f->iters) +
                      ",\"allocs\":" + std::to_string(f->allocs) + (timed ? ",\"time\":" + num(100 * f->self / samples) : "") + ",\"findings\":" + std::to_string(f->findings) + "}";
      puts(o.c_str());
    }
    std::string o = "{\"type\":\"perf\",\"findings\":" + std::to_string(out.size()) + ",\"seconds\":" + num(wallSeconds) + ",\"steps\":" + std::to_string(steps) +
                    ",\"allocs\":" + std::to_string(allocs) + ",\"samples\":" + num(samples);
    if (!baseline.empty())
      o += ",\"new\":" + std::to_string(fresh) + ",\"fixed\":" + std::to_string(fixed.size()) + ",\"was\":{\"seconds\":" + num(bSeconds) + ",\"steps\":" + num(bSteps) + ",\"allocs\":" + num(bAllocs) + "}";
    puts((o + "}").c_str());
  } else {
    for (auto& x : out)
      printf("%s:%d:%d: warning: %s%s [%s]\n", shown(x.file).c_str(), x.line, col(x.file, x.line), x.status == "new" ? "(new) " : "", x.msg.c_str(), x.code);
    for (auto* r : fixed) printf("%s:%s: fixed: %s [%s]\n", shown(r->str("file")).c_str(), prof::field(r->f, "line").c_str(), r->str("message").c_str(), r->str("code").c_str());
    if (!top.empty()) {
      printf("where the time goes%s:\n", timed ? "" : " (by calls and iterations: too few samples for time)");
      for (auto* f : top)
        printf("  %s:%d %s: %s%s\n", shown(f->file).c_str(), f->line, f->name.c_str(),
               timed ? (pct(100 * f->self / samples) + " of the time").c_str() : (pct(100.0 * f->steps / std::max<uint64_t>(steps, 1)) + " of the steps").c_str(),
               f->findings ? (", " + std::to_string(f->findings) + (f->findings == 1 ? " finding" : " findings")).c_str()
                           : ", nothing above: its cost is the work itself (the algorithm, or how often it runs)");
    }
    if (!baseline.empty())
      printf("since the baseline: %zu fixed, %zu new; wall %s s -> %s s, allocations %s -> %llu, steps %s -> %llu\n", fixed.size(), fresh, num(bSeconds).c_str(),
             num(wallSeconds).c_str(), num(bAllocs).c_str(), (unsigned long long)allocs, num(bSteps).c_str(), (unsigned long long)steps);
    printf(out.empty() ? "nothing found in hot code (%llu steps, %llu allocations)\n" : "%zu in hot code: fut explain <code> for the rule and fix\n",
           out.empty() ? (unsigned long long)steps : (unsigned long long)out.size(), (unsigned long long)allocs);
  }
  return check && (baseline.empty() ? !out.empty() : fresh > 0) ? 1 : 0;
}
