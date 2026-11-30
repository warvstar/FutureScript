// The host, for programs that talk to the world (native build; all of it is the io effect):
//   fetch(req)        HTTP: req is a url or {url, method, headers, body, timeout, idleTimeout}; -> {status, body,
//                     headers}, or {status: 0, error} when nothing came back (a failed request doesn't throw)
//   fetchAll(reqs)    the requests at once (one thread each); -> their results, in order
// `spawn fetch(req)` (and fetchAll, exec, execAll, sleep, readLine) runs the call on a thread of its own: bgJob makes its
// BgJob (isolate.cpp runs it; docs/isolates.md, "Background calls").
//   exec(cmd)         a process: cmd is [argv...] or {cmd: [argv...], cwd, input, timeout}; -> {code, out, err, timedOut}
//   execAll(cmds)     the processes at once; -> their results, in order
//   readFile(path)    its text, or nil if there's no such file;  writeFile(path, text) makes the directories it needs
//   env(name)         an environment variable, or nil
//   appendFile fileInfo makeDir removeFile realPath cwd   files and directories
//   readLine()        stdin's next line;  printErr(v) as print, to stderr;  exit(code)
// (time(), json() and parseJson() are in rt.cpp: the wasm build has them too)
#include "fut.h"
#include <curl/curl.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <climits>
#include <cmath>
#include <spawn.h>
#include <sys/stat.h>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace {
std::string strArg(V v, const char* fn, const char* what) { return std::string(strViewArg(v, fn, what)); }
V str(std::string_view s) { return box(newStr(s)); }

// ---- fetch ----
struct Res {
  long status = 0;
  std::string body, error;
  std::vector<std::pair<std::string, std::string>> headers;
  double last = 0;    // when the transfer last moved a byte (request bytes sent, a header or body byte received)
  curl_off_t up = 0;  // request bytes sent so far
};

size_t onBody(char* p, size_t n, size_t k, void* s) { return ((Res*)s)->body.append(p, n * k), ((Res*)s)->last = now(), n * k; }
size_t onHeader(char* p, size_t n, size_t k, void* s) {
  ((Res*)s)->last = now();
  std::string_view h(p, n * k);
  if (auto c = h.find(':'); c != std::string_view::npos) {
    std::string name(h.substr(0, c));
    for (char& ch : name) ch = (char)tolower((unsigned char)ch);
    std::string_view val = h.substr(c + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
    while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ')) val.remove_suffix(1);
    ((Res*)s)->headers.push_back({name, std::string(val)});
  }
  return n * k;
}
// idleTimeout: libcurl calls this about once a second while it waits, and more often while data moves. Any byte
// counts as progress, in either direction, headers included; so a server that sends nothing until its whole answer
// is ready looks idle meanwhile (that is what the option measures: pick a limit above its think time, or stream).
// CURLOPT_LOW_SPEED_LIMIT/TIME measures much the same, but averages the speed over a few seconds and takes whole
// seconds.
struct Idle { Res* r; double limit; bool hit = false; const std::atomic<bool>* cancel = nullptr; };
int onProgress(void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t ulnow) {
  Idle& i = *(Idle*)p;
  if (i.cancel && i.cancel->load()) return 1;
  double t = now();
  if (ulnow != i.r->up) i.r->up = ulnow, i.r->last = t;
  return i.limit > 0 && t - i.r->last > i.limit ? (i.hit = true, 1) : 0;
}
// Dead peers (a host gone, a NAT entry dropped): TCP keepalive on every connection. The peer's kernel answers the
// probes however long its server takes, so this never cuts off a slow answer, only a connection nobody holds: idle
// 30 s, then 3 probes 10 s apart, about a minute in all. (libcurl sends no HTTP/2 PING during a transfer; and a
// proxy that holds the connection while its upstream is gone answers both, which only idleTimeout can catch.)
int onSocket(void*, curl_socket_t fd, curlsocktype) {
#ifdef TCP_KEEPCNT  // CURLOPT_TCP_KEEPCNT is libcurl 8.9+
  int n = 3;
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &n, sizeof n);
#endif
  return CURL_SOCKOPT_OK;
}
// A request with its own copies of the strings: a thread can make it after the fut values are gone.
struct Req {
  std::string url, method, body;
  bool hasBody = false;
  std::vector<std::pair<std::string, std::string>> headers;
  double timeout = 60, idleTimeout = 0;
};
Req own(const FetchRequest& q) {
  Req r{std::string(q.url), std::string(q.method), std::string(q.body), q.body.data() != nullptr, {}, q.timeout, q.idleTimeout};
  if (q.headers) for (const auto& [k, v] : q.headers->e) r.headers.push_back({std::string(as<Str>(k)->sv()), std::string(as<Str>(v)->sv())});
  return r;
}
Req ownRequest(V v, const char* fn) { return own(fetchRequest(v, fn)); }
void perform(const Req& q, Res& r, const std::atomic<bool>* cancel = nullptr) {  // on any thread
  CURL* c = curl_easy_init();
  if (!c) return void(r.error = "could not start a request");
  curl_slist* hs = nullptr;
  for (const auto& [k, v] : q.headers) hs = curl_slist_append(hs, (k + ": " + v).c_str());
  char err[CURL_ERROR_SIZE] = {0};
  curl_easy_setopt(c, CURLOPT_URL, q.url.c_str());
  curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, q.method.c_str());
  if (q.hasBody) curl_easy_setopt(c, CURLOPT_POSTFIELDS, q.body.data()), curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)q.body.size());
  if (q.method == "HEAD") curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, hs);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onBody), curl_easy_setopt(c, CURLOPT_WRITEDATA, &r);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onHeader), curl_easy_setopt(c, CURLOPT_HEADERDATA, &r);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L), curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)(q.timeout * 1000)), curl_easy_setopt(c, CURLOPT_ERRORBUFFER, err);
  curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L), curl_easy_setopt(c, CURLOPT_TCP_KEEPIDLE, 30L), curl_easy_setopt(c, CURLOPT_TCP_KEEPINTVL, 10L);
  curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, onSocket);
  Idle idle{&r, q.idleTimeout, false, cancel};
  if (q.idleTimeout > 0 || cancel) {
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, onProgress), curl_easy_setopt(c, CURLOPT_XFERINFODATA, &idle);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  }
  r.last = now();
  if (CURLcode rc = curl_easy_perform(c); rc != CURLE_OK) {
    if (idle.hit) snprintf(err, sizeof err, "idle timeout: no data for %g s (idleTimeout)", q.idleTimeout);
    else if (cancel && cancel->load()) snprintf(err, sizeof err, "cancelled");
    r.error = err[0] ? err : curl_easy_strerror(rc), r.headers.clear();
  }
  else curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
  curl_slist_free_all(hs), curl_easy_cleanup(c);
}
V resultOf(const Res& r) {
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  mapPut(m, "status", box((double)r.status));
  if (!r.error.empty()) return mapPut(m, "error", str(r.error)), box(m);
  mapPut(m, "body", str(r.body));
  Map* h = make<Map>();
  mapPut(m, "headers", box(h));
  for (auto& [k, v] : r.headers) mapPut(h, k, str(v));  // a repeated header: the last one
  return box(m);
}
template <class Q, class R, class Parse, class Run, class Out>
V batch(V list, const char* fn, Parse parse, Run run, Out out) {  // each at once, on its own thread
  if (!is(list, K::List)) ERR("@argument %s() expects a list, got %s", fn, typeName(list));
  volatile V requests = list;  // parsed requests can borrow strings from the list
  (void)requests;
  std::vector<Q> qs;
  for (V v : as<List>(list)->v()) qs.push_back(parse(v, fn));
  std::vector<R> rs(qs.size());
  std::vector<std::thread> ts;
  for (size_t i = 0; i < qs.size(); i++) ts.emplace_back([&, i] { run(qs[i], rs[i]); });
  for (auto& t : ts) t.join();
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (auto& r : rs) { V x = out(r); l->v().push_back(x); }
  return box(l);
}
V n_fetch(V req) {
  Res r;
  perform(ownRequest(req, "fetch"), r);
  return resultOf(r);
}
V n_fetchAll(V reqs) { return batch<Req, Res>(reqs, "fetchAll", ownRequest, [](const Req& q, Res& r) { perform(q, r); }, resultOf); }

// ---- exec ----
struct Cmd { std::vector<std::string> argv; std::string cwd, input; double timeout = 600; bool hasInput = false; };

Cmd cmdOf(V v, const char* fn) {
  Cmd c;
  auto argv = [&](V l) {
    if (!is(l, K::List) || as<List>(l)->v().empty()) ERR("@argument %s(): the command must be a non-empty list of strings", fn);
    for (V a : as<List>(l)->v()) c.argv.push_back(strArg(a, fn, "each part of the command"));
  };
  if (is(v, K::List)) return argv(v), c;
  if (!is(v, K::Map)) ERR("@argument %s() expects [argv...] or {cmd, cwd, input, timeout}, got %s", fn, typeName(v));
  for (auto& [k, x] : as<Map>(v)->e) {
    std::string key = strArg(k, fn, "an option name");
    if (key == "cmd") argv(x);
    else if (key == "cwd") c.cwd = strArg(x, fn, "cwd");
    else if (key == "input") c.input = strArg(x, fn, "input"), c.hasInput = true;
    else if (key == "timeout") c.timeout = numArg(x, fn, "timeout");
    else ERR("@argument %s(): unknown option '%s' (cmd, cwd, input, timeout)", fn, key.c_str());
  }
  if (c.argv.empty()) ERR("@argument %s(): no cmd", fn);
  return c;
}
bool spawnOne(const Cmd& c, ProcResult& o, bool searchPath = true, const std::atomic<bool>* cancel = nullptr) {  // on any thread
  o.code = -1;
  std::string in = "/dev/null", tmp;
  if (c.hasInput) {
    char t[] = "/tmp/fut-exec-XXXXXX";
    int fd = mkstemp(t);
    if (fd < 0) return o.err = "could not write the input", false;
    bool ok = write(fd, c.input.data(), c.input.size()) == (ssize_t)c.input.size();
    close(fd), in = tmp = t;
    if (!ok) return unlink(t), o.err = "could not write the input", false;
  }
  int po[2], pe[2];
  if (pipe(po)) {
    if (!tmp.empty()) unlink(tmp.c_str());
    return o.err = "no pipe", false;
  }
  if (pipe(pe)) {
    if (!tmp.empty()) unlink(tmp.c_str());
    return close(po[0]), close(po[1]), o.err = "no pipe", false;
  }
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, in.c_str(), O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, po[1], 1), posix_spawn_file_actions_adddup2(&fa, pe[1], 2);
  for (int fd : {po[0], po[1], pe[0], pe[1]}) posix_spawn_file_actions_addclose(&fa, fd);
  if (!c.cwd.empty()) posix_spawn_file_actions_addchdir(&fa, c.cwd.c_str());
  std::vector<char*> av;
  for (auto& s : c.argv) av.push_back(const_cast<char*>(s.c_str()));
  av.push_back(nullptr);
  pid_t pid;
  auto spawn = searchPath ? posix_spawnp : posix_spawn;
  int rc = spawn(&pid, av[0], &fa, nullptr, av.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  close(po[1]), close(pe[1]);
  if (rc) {
    close(po[0]), close(pe[0]), o.code = 127, o.err = "could not start '" + c.argv[0] + "': " + strerror(rc);
  } else {
    int st = reap(pid, {{po[0], &o.out}, {pe[0], &o.err}}, c.timeout, o.timedOut, cancel);
    o.code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
  }
  if (!tmp.empty()) unlink(tmp.c_str());
  return rc == 0;
}
V outOf(const ProcResult& o) {
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  mapPut(m, "code", box((double)o.code)), mapPut(m, "out", str(o.out)), mapPut(m, "err", str(o.err));
  mapPut(m, "timedOut", boxb(o.timedOut));
  return box(m);
}
V n_exec(V cmd) { ProcResult o; spawnOne(cmdOf(cmd, "exec"), o); return outOf(o); }
V n_execAll(V cmds) { return batch<Cmd, ProcResult>(cmds, "execAll", cmdOf, [](const Cmd& c, ProcResult& o) { spawnOne(c, o); }, outOf); }

// ---- background calls: the work of `spawn fetch(...)` and the rest, on a thread of its own (isolate.cpp) ----
// Arguments are checked and copied when the job is made; work() touches no fut value; result() runs on the joiner.
template <class Q> void each(std::vector<Q>& qs, auto run) {  // each at once, on threads of their own
  if (qs.size() == 1) return run(0);
  std::vector<std::thread> ts;
  for (size_t i = 0; i < qs.size(); i++) ts.emplace_back([&, i] { run(i); });
  for (auto& t : ts) t.join();
}
struct FetchJob : BgJob {
  std::vector<Req> qs;
  std::vector<Res> rs;
  bool all = false;
  void work() override { rs.resize(qs.size()), each(qs, [&](size_t i) { perform(qs[i], rs[i], &cancel); }); }
  V result() override {
    if (!all) return resultOf(rs[0]);
    List* l = make<List>();
    volatile V keep = box(l);
    (void)keep;
    for (auto& r : rs) { V x = resultOf(r); l->v().push_back(x); }
    return box(l);
  }
};
struct ExecJob : BgJob {
  std::vector<Cmd> cs;
  std::vector<ProcResult> rs;
  bool all = false;
  void work() override { rs.resize(cs.size()), each(cs, [&](size_t i) { spawnOne(cs[i], rs[i], true, &cancel); }); }
  V result() override {
    if (!all) return outOf(rs[0]);
    List* l = make<List>();
    volatile V keep = box(l);
    (void)keep;
    for (auto& r : rs) { V x = outOf(r); l->v().push_back(x); }
    return box(l);
  }
};
struct SleepJob : BgJob {
  double secs = 0;
  std::mutex mu;
  std::condition_variable cv;
  void work() override {
    std::unique_lock<std::mutex> l(mu);
    cv.wait_for(l, std::chrono::duration<double>(secs), [&] { return cancel.load(); });
  }
  void stop() override { std::lock_guard<std::mutex> l(mu); cv.notify_all(); }
  V result() override { return NIL; }
};
BgJob* lineJob();  // spawn readLine() (below)
template <class Q, class Parse> void listArg(V v, const char* fn, std::vector<Q>& out, Parse parse) {
  if (!is(v, K::List)) ERR("@argument %s() expects a list, got %s", fn, typeName(v));
  for (V x : as<List>(v)->v()) out.push_back(parse(x, fn));
}
}  // namespace
BgJob* bgJob(const std::string& name, const V* args) {
  if (name == "fetch" || name == "fetchAll") {
    auto j = std::make_unique<FetchJob>();
    j->all = name == "fetchAll";
    if (j->all) listArg(args[0], "fetchAll", j->qs, ownRequest);
    else j->qs.push_back(ownRequest(args[0], "fetch"));
    return j.release();
  }
  if (name == "exec" || name == "execAll") {
    auto j = std::make_unique<ExecJob>();
    j->all = name == "execAll";
    if (j->all) listArg(args[0], "execAll", j->cs, cmdOf);
    else j->cs.push_back(cmdOf(args[0], "exec"));
    return j.release();
  }
  if (name == "readLine") return lineJob();
  if (name == "sleep") {
    if (!isNum(args[0])) ERR("@argument sleep() expects a number");
    auto j = new SleepJob;
    j->secs = num(args[0]) > 0 ? num(args[0]) : 0;
    return j;
  }
  return nullptr;
}
namespace {

// ---- files, environment ----
V n_readFile(V path) {
  std::string p = strArg(path, "readFile", "the path"), s;
  if (enterNativeTest) {
    // A missing file is a read with a known result. An existing path might be a pipe or device:
    // enter the native process before opening or consuming it.
    struct stat st;
    if (stat(p.c_str(), &st) && (errno == ENOENT || errno == ENOTDIR)) return NIL;
    enterNativeTest();
  }
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return NIL;
  char b[65536];
  for (size_t k; (k = fread(b, 1, sizeof b, f)) > 0;) s.append(b, k);
  fclose(f);
  return str(s);
}
V n_writeFile(V path, V text) {
  std::string p = strArg(path, "writeFile", "the path"), s = strArg(text, "writeFile", "the text");
  for (size_t i = 1; (i = p.find('/', i)) != std::string::npos; i++) mkdir(p.substr(0, i).c_str(), 0755);
  FILE* f = fopen(p.c_str(), "wb");
  if (!f || fwrite(s.data(), 1, s.size(), f) != s.size()) {
    if (f) fclose(f);
    ERR("@host writeFile(): could not write '%s': %s", p.c_str(), strerror(errno));
  }
  fclose(f);
  return NIL;
}
V n_env(V name) {
  const char* v = getenv(strArg(name, "env", "the name").c_str());
  return v ? str(v) : NIL;
}
void makeDirs(const std::string& p, const char* fn) {  // p and the directories above it
  for (size_t i = 1; i <= p.size(); i++)
    if ((i == p.size() || p[i] == '/') && p[i - 1] != '/' && mkdir(p.substr(0, i).c_str(), 0755) && errno != EEXIST)
      ERR("@host %s(): could not make '%s': %s", fn, p.substr(0, i).c_str(), strerror(errno));
  struct stat st;
  if (stat(p.c_str(), &st) || !S_ISDIR(st.st_mode)) ERR("@host %s(): '%s' is a file, not a directory", fn, p.c_str());
}
V n_appendFile(V path, V text) {
  std::string p = strArg(path, "appendFile", "the path"), s = strArg(text, "appendFile", "the text");
  if (size_t k = p.rfind('/'); k != std::string::npos && k > 0) makeDirs(p.substr(0, k), "appendFile");
  FILE* f = fopen(p.c_str(), "ab");
  if (!f || fwrite(s.data(), 1, s.size(), f) != s.size()) {
    if (f) fclose(f);
    ERR("@host appendFile(): could not write '%s': %s", p.c_str(), strerror(errno));
  }
  fclose(f);
  return NIL;
}
V n_makeDir(V path) { return makeDirs(strArg(path, "makeDir", "the path"), "makeDir"), NIL; }
V n_removeFile(V path) {  // a file, or an empty directory; false if there was nothing there
  std::string p = strArg(path, "removeFile", "the path");
  struct stat st;
  if (lstat(p.c_str(), &st)) return boxb(false);
  if ((S_ISDIR(st.st_mode) ? rmdir(p.c_str()) : unlink(p.c_str())) == 0) return boxb(true);
  ERR("@host removeFile(): could not remove '%s': %s", p.c_str(), strerror(errno));
}
V n_fileInfo(V path) {  // {kind: "file" | "dir" | "other", size, modified} (links followed), or nil
  struct stat st;
  if (stat(strArg(path, "fileInfo", "the path").c_str(), &st)) return NIL;
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  mapPut(m, "kind", str(S_ISREG(st.st_mode) ? "file" : S_ISDIR(st.st_mode) ? "dir" : "other"));
  mapPut(m, "size", box((double)st.st_size));
  mapPut(m, "modified", box((double)st.st_mtimespec.tv_sec + st.st_mtimespec.tv_nsec / 1e9));
  return box(m);
}
V n_realPath(V path) {  // absolute, with . .. and links resolved; nil if it doesn't exist
  char out[PATH_MAX];
  return realpath(strArg(path, "realPath", "the path").c_str(), out) ? str(out) : NIL;
}
V n_cwd() {
  char out[PATH_MAX];
  if (!getcwd(out, sizeof out)) ERR("@host cwd(): %s", strerror(errno));
  return str(out);
}
V n_printErr(V v) {  // as print(v), to stderr (stdout flushed first, so the two read in order on one terminal)
  std::string t = is(v, K::Str) ? std::string(as<Str>(v)->sv()) : toStr(v);
  t.push_back('\n');
  fflush(stdout), fwrite(t.data(), 1, t.size(), stderr), fflush(stderr);
  return NIL;
}
[[noreturn]] void n_exit(V code) {  // ends the program now: output flushed, a --record log written (atexit)
  if (!isNum(code) || num(code) != floor(num(code)) || num(code) < 0 || num(code) > 255)
    ERR("@argument exit() expects a whole number from 0 to 255, got %s", toStr(code).c_str());
  fflush(nullptr);
  exit((int)num(code));
}

// ---- stdin, a line at a time ----
// One reader for every readLine(), spawned or not: what it has read past a line waits in buf for the next call, so a
// cancelled spawn readLine() loses nothing. poll() with a short timeout lets a cancel end the wait.
struct Stdin {
  std::mutex mu;
  std::string buf;
  bool eof = false;
  // false: the end of input (or cancelled), with nothing left; a last line without \n is still a line
  bool line(std::string& out, const std::atomic<bool>* cancel) {
    std::lock_guard<std::mutex> l(mu);
    for (;;) {
      if (size_t nl = buf.find('\n'); nl != std::string::npos) {
        out.assign(buf, 0, nl - (nl > 0 && buf[nl - 1] == '\r'));
        buf.erase(0, nl + 1);
        return true;
      }
      if (eof) {
        if (buf.empty()) return false;
        return out.swap(buf), buf.clear(), true;
      }
      if (cancel) {
        pollfd p{0, POLLIN, 0};
        if (cancel->load()) return false;
        if (poll(&p, 1, 100) == 0) continue;
      }
      char b[65536];
      ssize_t k = read(0, b, sizeof b);
      if (k < 0 && errno == EINTR) continue;
      if (k <= 0) eof = true;
      else buf.append(b, (size_t)k);
    }
  }
};
Stdin& stdinReader() { static Stdin* s = new Stdin; return *s; }
V n_readLine() {  // the next line of stdin, without its \n (or \r\n); nil at the end
  std::string s;
  return stdinReader().line(s, nullptr) ? str(s) : NIL;
}
struct LineJob : BgJob {
  std::string s;
  bool got = false;
  void work() override { got = stdinReader().line(s, &cancel); }
  V result() override { return got ? str(s) : NIL; }
};
BgJob* lineJob() { return new LineJob; }
}  // namespace

bool runProcess(const std::vector<std::string>& args, const std::string& file, const std::string* source, double timeout, ProcResult& r) {
  char exe[4096];
  u32 n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n)) return false;
  std::string path = file, tmp;
  if (source) {
    char t[] = "/tmp/fut-run-XXXXXX.fut";
    int fd = mkstemps(t, 4);
    if (fd < 0) return false;
    bool ok = write(fd, source->data(), source->size()) == (ssize_t)source->size();
    close(fd), path = tmp = t;
    if (!ok) return unlink(t), false;
  }
  Cmd cmd{{exe}, {}, {}, timeout};
  cmd.argv.insert(cmd.argv.end(), args.begin(), args.end());
  cmd.argv.push_back(path);
  bool ok = spawnOne(cmd, r, false);
  if (!tmp.empty()) unlink(tmp.c_str());
  return ok;
}

void sysInit() {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  native<n_fetch>("fetch"), native<n_fetchAll>("fetchAll"), native<n_exec>("exec"), native<n_execAll>("execAll");
  native<n_readFile>("readFile"), native<n_writeFile>("writeFile"), native<n_env>("env");
  native<n_appendFile>("appendFile"), native<n_makeDir>("makeDir"), native<n_removeFile>("removeFile");
  native<n_fileInfo>("fileInfo"), native<n_realPath>("realPath"), native<n_cwd>("cwd");
  native<n_readLine>("readLine"), native<+[](V code) -> V { n_exit(code); }>("exit"), native<n_printErr>("printErr");
}
