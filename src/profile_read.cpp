// Reading a profile (fut --profile's file: one JSON object per line, each pass's records after its header, type
// "profile"), for the tools that read one: fut perf, fut profile diff, --passes, --ablate, --causal and the rest.
#include "fut.h"
#include <cstdlib>

namespace prof {
Flat flatJson(const std::string& l) {
  Flat o;
  size_t i = l.find('{');
  if (i == std::string::npos) return o;
  auto str = [&](size_t& k) {  // a string from l[k] == '"'; k past it; raw
    size_t a = k++;
    while (k < l.size() && l[k] != '"') k += l[k] == '\\' ? 2 : 1;
    return l.substr(a, ++k - a);
  };
  for (size_t k = i + 1; k < l.size();) {
    while (k < l.size() && (l[k] == ',' || l[k] == ' ')) k++;
    if (k >= l.size() || l[k] != '"') break;
    std::string key = str(k);
    key = key.substr(1, key.size() - 2);
    k++;  // ':'
    size_t a = k;
    if (l[k] == '"') str(k);
    else for (int d = 0; k < l.size() && (d || (l[k] != ',' && l[k] != '}')); k++) d += (l[k] == '{' || l[k] == '[') - (l[k] == '}' || l[k] == ']');
    o.push_back({key, l.substr(a, k - a)});
  }
  return o;
}
std::string field(const Flat& f, const std::string& k) { for (auto& [a, b] : f) if (a == k) return b; return ""; }
std::string unflat(const Flat& f) {
  std::string o = "{";
  for (auto& [k, v] : f) o += (o.size() > 1 ? "," : "") + ("\"" + k + "\":" + v);
  return o + "}";
}
std::string unq(const std::string& raw) {  // a JSON string's text
  if (raw.size() < 2 || raw[0] != '"') return raw;
  std::string o;
  for (size_t i = 1; i + 1 < raw.size(); i++) o += raw[i] == '\\' && i + 2 < raw.size() ? raw[++i] : raw[i];
  return o;
}
std::string Rec::str(const char* k) const { return unq(field(f, k)); }
double Rec::num(const char* k) const { return atof(field(f, k).c_str()); }
uint64_t Rec::count(const char* k) const { return strtoull(field(f, k).c_str(), nullptr, 10); }
bool Rec::has(const char* k) const { for (auto& [a, b] : f) if (a == k) return true; return false; }
std::vector<Rec> records(const std::string& text) {
  std::vector<Rec> out;
  std::string pass;
  size_t at = 0;
  for (size_t nl; at < text.size(); at = nl + 1) {
    if ((nl = text.find('\n', at)) == std::string::npos) nl = text.size();
    Rec r{"", "", flatJson(text.substr(at, nl - at))};
    if (r.f.empty()) continue;
    r.type = r.str("type");
    if (r.type == "profile") pass = r.str("pass");
    r.pass = pass;
    out.push_back(std::move(r));
  }
  return out;
}
std::vector<std::string> passes(const std::vector<Rec>& recs) {
  std::vector<std::string> o;
  for (auto& r : recs) if (r.type == "profile" && std::find(o.begin(), o.end(), r.pass) == o.end()) o.push_back(r.pass);
  return o;
}
}  // namespace prof
