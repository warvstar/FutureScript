// The host, for programs that talk to the world (native build; all of it is the io effect):
//   fetch(req)        HTTP: req is a url or {url, method, headers, body, timeout, idleTimeout}; -> {status, body,
//                     headers}, or {status: 0, error} when nothing came back (a failed request doesn't throw)
//   fetchAll(reqs)    the requests at once (one thread each); -> their results, in order
// `spawn fetch(req)` (and fetchAll, exec, execAll, sleep, readLine) runs the call on a thread of its own: bgJob makes its
// BgJob (isolate.cpp runs it; docs/isolates.md, "Background calls").
//   exec(cmd)         a process: cmd is [argv...] or {cmd: [argv...], cwd, input, timeout}; -> {code, out, err, timedOut}
//   execAll(cmds)     the processes at once; -> their results, in order
//   readFile(path)    its text, or nil if there's no such file;  writeFile(path, text) makes the directories it needs
//   env(name)         an environment variable, or nil;  environment() all of them, a map
//   wikaPath()         the wika binary running this program (a tool or test runs it again)
//   appendFile fileInfo makeDir removeFile realPath cwd   files and directories
//   readLine()        stdin's next line;  printErr(v) as print, to stderr;  exit(code)
//   startProcess(cmd) a process left running -> its pid; readOutput(pid) what it wrote since, waitProcess(pid) its end,
//                     killProcess(pid, signal); processId(); waitSignal(names) the next of those signals;
//                     with pipeInput: true, writeInput(pid, text) to its stdin and closeInput(pid) to end it
// (time(), json() and parseJson() are in rt.cpp: the wasm build has them too)
#include "wika.h"
#define CURL_DISABLE_TYPECHECK  // (its checking macros would stand in for curl_easy_setopt, which is ours below)
#include <curl/curl.h>
#include <dlfcn.h>
// libcurl, loaded the first time a request is made: linked, it would load CoreFoundation into every wika process,
// about 8M instructions (a millisecond or two) at each start, which wika check and wika test mostly are.
namespace lazycurl {
struct Api {
  decltype(&::curl_easy_init) easy_init;
  decltype(&::curl_easy_setopt) easy_setopt;
  decltype(&::curl_easy_perform) easy_perform;
  decltype(&::curl_easy_getinfo) easy_getinfo;
  decltype(&::curl_easy_strerror) easy_strerror;
  decltype(&::curl_easy_cleanup) easy_cleanup;
  decltype(&::curl_slist_append) slist_append;
  decltype(&::curl_slist_free_all) slist_free_all;
};
static const Api* api() {
  static const Api* a = [] () -> const Api* {
    void* h = dlopen("/usr/lib/libcurl.4.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return nullptr;
    auto global = (decltype(&::curl_global_init))dlsym(h, "curl_global_init");
    static Api x{(decltype(x.easy_init))dlsym(h, "curl_easy_init"), (decltype(x.easy_setopt))dlsym(h, "curl_easy_setopt"),
                 (decltype(x.easy_perform))dlsym(h, "curl_easy_perform"), (decltype(x.easy_getinfo))dlsym(h, "curl_easy_getinfo"),
                 (decltype(x.easy_strerror))dlsym(h, "curl_easy_strerror"), (decltype(x.easy_cleanup))dlsym(h, "curl_easy_cleanup"),
                 (decltype(x.slist_append))dlsym(h, "curl_slist_append"), (decltype(x.slist_free_all))dlsym(h, "curl_slist_free_all")};
    if (!global || !x.easy_init || !x.easy_setopt || !x.easy_perform || !x.easy_getinfo || !x.easy_strerror || !x.easy_cleanup ||
        !x.slist_append || !x.slist_free_all || global(CURL_GLOBAL_DEFAULT))
      return nullptr;
    return &x;
  }();
  return a;
}
}  // namespace lazycurl
#define curl_easy_init lazycurl::api()->easy_init
#define curl_easy_setopt lazycurl::api()->easy_setopt
#define curl_easy_perform lazycurl::api()->easy_perform
#define curl_easy_getinfo lazycurl::api()->easy_getinfo
#define curl_easy_strerror lazycurl::api()->easy_strerror
#define curl_easy_cleanup lazycurl::api()->easy_cleanup
#define curl_slist_append lazycurl::api()->slist_append
#define curl_slist_free_all lazycurl::api()->slist_free_all
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <unordered_map>
#include <sys/wait.h>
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
// A request with its own copies of the strings: a thread can make it after the wika values are gone.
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
  if (!lazycurl::api()) return void(r.error = "could not load libcurl (/usr/lib/libcurl.4.dylib)");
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
}  // namespace
// wika test's shared cache (testcache.cpp): one request, outside any program.
bool httpCall(const std::string& method, const std::string& url, const std::string& body,
              const std::vector<std::pair<std::string, std::string>>& headers, long& status, std::string& out, std::string& err) {
  Req q{url, method, body, method == "PUT" || method == "POST", headers, 10, 5};
  Res r;
  perform(q, r);
  status = r.status, out = std::move(r.body), err = std::move(r.error);
  return err.empty();
}
namespace {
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
struct Cmd {
  std::vector<std::string> argv, env;  // env: NAME=value each, the whole environment (hasEnv), else this program's
  std::string cwd, input;
  double timeout = 600;
  bool hasInput = false, hasEnv = false, group = false;  // group: the process leads a new process group
  bool pipeInput = false;  // (startProcess) stdin a pipe that writeInput writes and closeInput closes
};

Cmd cmdOf(V v, const char* fn) {
  Cmd c;
  auto argv = [&](V l) {
    if (!is(l, K::List) || as<List>(l)->v().empty()) ERR("@argument %s(): the command must be a non-empty list of strings", fn);
    for (V a : as<List>(l)->v()) c.argv.push_back(strArg(a, fn, "each part of the command"));
  };
  if (is(v, K::List)) return argv(v), c;
  if (!is(v, K::Map)) ERR("@argument %s() expects [argv...] or {cmd, cwd, env, input, timeout, group}, got %s", fn, typeName(v));
  for (auto& [k, x] : as<Map>(v)->e) {
    std::string key = strArg(k, fn, "an option name");
    if (key == "cmd") argv(x);
    else if (key == "cwd") c.cwd = strArg(x, fn, "cwd");
    else if (key == "input") c.input = bytesViewArg(x, fn, "input"), c.hasInput = true;
    else if (key == "timeout") c.timeout = numArg(x, fn, "timeout");
    else if (key == "group") c.group = truthy(x);
    else if (key == "pipeInput" && fn == std::string_view("startProcess")) c.pipeInput = truthy(x);
    else if (key == "env") {
      if (!is(x, K::Map)) ERR("@argument %s(): env must be a map of names to strings, got %s", fn, typeName(x));
      c.hasEnv = true;
      for (auto& [n, val] : as<Map>(x)->e)
        if (val != NIL) c.env.push_back(strArg(n, fn, "an environment name") + "=" + strArg(val, fn, "an environment value"));
    } else ERR("@argument %s(): unknown option '%s' (cmd, cwd, env, input, timeout, group%s)", fn, key.c_str(),
               fn == std::string_view("startProcess") ? ", pipeInput" : "");
  }
  if (c.argv.empty()) ERR("@argument %s(): no cmd", fn);
  if (c.pipeInput && c.hasInput) ERR("@argument %s(): input or pipeInput, not both (writeInput writes a piped stdin)", fn);
  return c;
}
// Starts c: stdin its input (or /dev/null; or, pipeInput, a pipe whose write end goes in *pipeIn), stdout and stderr pipes
// whose read ends go in out and err. Only those fds reach it (so another process's pipe can't stay open in it), and
// signals wika ignores are the default again in it. 0, or posix_spawn's error (why says what failed).
int launch(const Cmd& c, pid_t& pid, int& out, int& err, std::string& why, bool searchPath, int* pipeIn = nullptr) {  // on any thread
  int in = -1;
  if (c.hasInput) {
    char t[] = "/tmp/wika-exec-XXXXXX";
    int fd = mkstemp(t);
    if (fd < 0) return why = "could not write the input", -1;
    unlink(t);
    bool ok = write(fd, c.input.data(), c.input.size()) == (ssize_t)c.input.size() && lseek(fd, 0, SEEK_SET) == 0;
    if (!ok) return close(fd), why = "could not write the input", -1;
    in = fd;
  } else if ((in = open("/dev/null", O_RDONLY)) < 0) return why = "no /dev/null", -1;
  fcntl(in, F_SETFD, FD_CLOEXEC);
  int po[2], pe[2];
  if (pipe(po)) return close(in), why = "no pipe", -1;
  if (pipe(pe)) return close(in), close(po[0]), close(po[1]), why = "no pipe", -1;
  int pi[2] = {-1, -1};
  if (c.pipeInput && pipe(pi)) return close(in), close(po[0]), close(po[1]), close(pe[0]), close(pe[1]), why = "no pipe", -1;
  for (int fd : {po[0], pe[0], pi[1]}) if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
#if __APPLE__
  if (pi[1] >= 0) fcntl(pi[1], F_SETNOSIGPIPE, 1);
#endif
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, c.pipeInput ? pi[0] : in, 0);
  posix_spawn_file_actions_adddup2(&fa, po[1], 1), posix_spawn_file_actions_adddup2(&fa, pe[1], 2);
  posix_spawnattr_t at;
  posix_spawnattr_init(&at);
#if __APPLE__  // only the descriptors given above reach the child
  if (!c.cwd.empty()) posix_spawn_file_actions_addchdir(&fa, c.cwd.c_str());
  short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_CLOEXEC_DEFAULT;
#else
  if (!c.cwd.empty()) posix_spawn_file_actions_addchdir_np(&fa, c.cwd.c_str());
  posix_spawn_file_actions_addclosefrom_np(&fa, 3);
  short flags = POSIX_SPAWN_SETSIGDEF;
#endif
  if (c.group) flags |= POSIX_SPAWN_SETPGROUP, posix_spawnattr_setpgroup(&at, 0);
  sigset_t def;
  sigemptyset(&def), sigaddset(&def, SIGPIPE), sigaddset(&def, SIGINT), sigaddset(&def, SIGTERM), sigaddset(&def, SIGHUP);
  posix_spawnattr_setsigdefault(&at, &def), posix_spawnattr_setflags(&at, flags);
  std::vector<char*> av, ev;
  for (auto& a : c.argv) av.push_back(const_cast<char*>(a.c_str()));
  av.push_back(nullptr);
  for (auto& e : c.env) ev.push_back(const_cast<char*>(e.c_str()));
  ev.push_back(nullptr);
  auto spawn = searchPath ? posix_spawnp : posix_spawn;
  int rc = spawn(&pid, av[0], &fa, &at, av.data(), c.hasEnv ? ev.data() : environ);
  posix_spawn_file_actions_destroy(&fa), posix_spawnattr_destroy(&at);
  close(in), close(po[1]), close(pe[1]);
  if (pi[0] >= 0) close(pi[0]);
  if (rc) {
    if (pi[1] >= 0) close(pi[1]);
    return close(po[0]), close(pe[0]), why = "could not start '" + c.argv[0] + "': " + strerror(rc), rc;
  }
  if (pipeIn) *pipeIn = pi[1];
  return out = po[0], err = pe[0], 0;
}
bool spawnOne(const Cmd& c, ProcResult& o, bool searchPath = true, const std::atomic<bool>* cancel = nullptr) {  // on any thread
  o.code = -1;
  pid_t pid;
  int out, err;
  std::string why;
  int rc = launch(c, pid, out, err, why, searchPath);
  if (rc < 0) return o.err = why, false;
  if (rc) return o.code = 127, o.err = why, false;
  int st = reap(pid, {{out, &o.out}, {err, &o.err}}, c.timeout, o.timedOut, cancel);
  o.code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
  return true;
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

// ---- processes left running: startProcess, readOutput, writeInput, closeInput, waitProcess, killProcess ----
struct Proc { int out = -1, err = -1, in = -1; bool ended = false; int status = 0; };
std::mutex procMu;
std::unordered_map<int, Proc>& procs() { static auto* m = new std::unordered_map<int, Proc>; return *m; }
const std::pair<const char*, int> SIGNALS[] = {{"SIGHUP", SIGHUP}, {"SIGINT", SIGINT}, {"SIGQUIT", SIGQUIT}, {"SIGKILL", SIGKILL},
    {"SIGUSR1", SIGUSR1}, {"SIGUSR2", SIGUSR2}, {"SIGPIPE", SIGPIPE}, {"SIGALRM", SIGALRM}, {"SIGTERM", SIGTERM},
    {"SIGCHLD", SIGCHLD}, {"SIGCONT", SIGCONT}, {"SIGSTOP", SIGSTOP}, {"SIGTSTP", SIGTSTP}, {"SIGWINCH", SIGWINCH}};
int signalArg(V v, const char* fn) {
  if (isNum(v) && num(v) >= 0 && num(v) < 64 && num(v) == std::trunc(num(v))) return (int)num(v);
  std::string n = is(v, K::Str) ? std::string(as<Str>(v)->sv()) : "";
  for (auto& [name, sig] : SIGNALS) if (n == name || "SIG" + n == name) return sig;
  ERR("@argument %s(): unknown signal %s (SIGTERM, SIGKILL, SIGINT, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2, SIGWINCH, ... or a number)", fn, toStr(v).c_str());
}
const char* signalName(int sig) {
  for (auto& [name, s] : SIGNALS) if (s == sig) return name;
  return nullptr;
}
int pidArg(V v, const char* fn) {
  if (!isNum(v) || num(v) != std::trunc(num(v))) ERR("@argument %s(): the pid must be a whole number, got %s", fn, typeName(v));
  return (int)num(v);
}
V n_startProcess(V cmd) {
  Cmd c = cmdOf(cmd, "startProcess");
  pid_t pid;
  int out, err, in = -1;
  std::string why;
  if (launch(c, pid, out, err, why, true, &in)) ERR("@host startProcess(): %s", why.c_str());
  std::lock_guard<std::mutex> l(procMu);
  procs()[pid] = {out, err, in};
  return box((double)pid);
}
// writeInput(pid, text): text (a str or a u8s) to the stdin of a process started with pipeInput, all of it (waiting
// while the pipe is full); false once that stdin is closed or the process has stopped reading it. The write goes to
// a dup of the fd, made under the lock, so a closeInput meanwhile can't hand the number to something else.
V n_writeInput(V pid, V text) {
  int p = pidArg(pid, "writeInput");
  std::string_view b = bytesViewArg(text, "writeInput", "the text");
  int fd = -1;
  bool known;
  {
    std::lock_guard<std::mutex> l(procMu);
    auto it = procs().find(p);
    known = it != procs().end();
    if (known && it->second.in >= 0) fd = dup(it->second.in);
  }
  if (!known) ERR("@argument writeInput(): %d isn't a process startProcess started", p);
  if (fd < 0) return boxb(false);
  size_t at = 0;
  while (at < b.size()) {
    ssize_t k = write(fd, b.data() + at, b.size() - at);
    if (k > 0) at += (size_t)k;
    else if (k < 0 && errno == EINTR) continue;
    else break;  // EPIPE: it closed its stdin, or ended
  }
  close(fd);
  return boxb(at == b.size());
}
// closeInput(pid): ends a piped stdin (the process reads EOF); false if there was none open.
V n_closeInput(V pid) {
  int p = pidArg(pid, "closeInput"), fd = -1;
  {
    std::lock_guard<std::mutex> l(procMu);
    auto it = procs().find(p);
    if (it != procs().end()) fd = it->second.in, it->second.in = -1;
  }
  if (fd >= 0) close(fd);
  return boxb(fd >= 0);
}
// What the process wrote since the last call (waiting until it writes something): false once both pipes are closed
// (or it isn't one startProcess started), or when cancelled.
bool readSome(int pid, std::string& out, std::string& err, const std::atomic<bool>* cancel) {
  for (;;) {
    int fo, fe;
    {
      std::lock_guard<std::mutex> l(procMu);
      auto it = procs().find(pid);
      if (it == procs().end()) return false;
      fo = it->second.out, fe = it->second.err;
    }
    if (fo < 0 && fe < 0) return false;
    if (cancel && cancel->load()) return false;
    pollfd fds[2] = {{fo, POLLIN, 0}, {fe, POLLIN, 0}};  // (poll skips a closed one: -1)
    if (poll(fds, 2, cancel ? 100 : -1) <= 0) continue;
    bool got = false;
    for (int i = 0; i < 2; i++) {
      if (!fds[i].revents) continue;
      char b[65536];
      ssize_t k = read(fds[i].fd, b, sizeof b);
      if (k > 0) (i ? err : out).append(b, (size_t)k), got = true;
      else if (k == 0 || (errno != EINTR && errno != EAGAIN)) {
        std::lock_guard<std::mutex> l(procMu);
        auto& p = procs()[pid];
        (i ? p.err : p.out) = -1, close(fds[i].fd);
      }
    }
    if (got) return true;
  }
}
V outputOf(bool got, const std::string& out, const std::string& err) {
  if (!got) return NIL;
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  mapPut(m, "out", str(out)), mapPut(m, "err", str(err));
  return box(m);
}
V n_readOutput(V pid) {
  std::string o, e;
  bool got = readSome(pidArg(pid, "readOutput"), o, e, nullptr);
  return outputOf(got, o, e);
}
// Waits for the process to end (its status in st); false if it isn't a child of this program, or when cancelled.
bool waitEnd(int pid, int& st, const std::atomic<bool>* cancel) {
  {
    std::lock_guard<std::mutex> l(procMu);
    if (auto it = procs().find(pid); it != procs().end() && it->second.ended) return st = it->second.status, true;
  }
  for (;;) {
    int s = 0;
    pid_t r = waitpid(pid, &s, cancel ? WNOHANG : 0);
    if (r == pid) {
      std::lock_guard<std::mutex> l(procMu);
      auto& p = procs()[pid];
      p.ended = true, p.status = s, st = s;
      return true;
    }
    if (r < 0 && errno == EINTR) continue;
    if (r < 0 || (cancel && cancel->load())) return false;
    usleep(20000);
  }
}
V endOf(bool ended, int st) {
  if (!ended) return NIL;
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  const char* sig = WIFSIGNALED(st) ? signalName(WTERMSIG(st)) : nullptr;
  mapPut(m, "code", WIFEXITED(st) ? box((double)WEXITSTATUS(st)) : NIL);
  mapPut(m, "signal", WIFSIGNALED(st) ? (sig ? str(sig) : box((double)WTERMSIG(st))) : NIL);
  return box(m);
}
V n_waitProcess(V pid) {
  int st = 0;
  bool ended = waitEnd(pidArg(pid, "waitProcess"), st, nullptr);
  return endOf(ended, st);
}
V n_killProcess(V pid, V sig) { return boxb(kill(pidArg(pid, "killProcess"), signalArg(sig, "killProcess")) == 0); }
V n_processId() { return box((double)getpid()); }

// ---- signals: waitSignal(names) ----
// A caught signal writes its number to a pipe (all a handler may safely do); waitSignal reads it. From the first
// waitSignal naming it, a signal no longer does what it did (ending the program): it waits to be asked for.
struct Signals {
  std::mutex mu;
  int fd[2] = {-1, -1};
  uint64_t caught = 0;
  std::vector<int> pending;  // read from the pipe, not yet asked for
};
Signals& sigs() { static auto* s = new Signals; return *s; }
void onSignal(int sig) {
  int e = errno;
  char c = (char)sig;
  (void)!write(sigs().fd[1], &c, 1);
  errno = e;
}
std::vector<int> catchSignals(V names, const char* fn) {
  if (!is(names, K::List) || as<List>(names)->v().empty()) ERR("@argument %s() expects a list of signal names, as [\"SIGINT\", \"SIGTERM\"]", fn);
  std::vector<int> want;
  for (V n : as<List>(names)->v()) {
    int s = signalArg(n, fn);
    if (s == SIGKILL || s == SIGSTOP || s == 0) ERR("@argument %s(): %s can't be caught", fn, toStr(n).c_str());
    want.push_back(s);
  }
  Signals& g = sigs();
  std::lock_guard<std::mutex> l(g.mu);
  if (g.fd[0] < 0) {
    if (pipe(g.fd)) ERR("@host %s(): no pipe", fn);
    for (int f : g.fd) fcntl(f, F_SETFD, FD_CLOEXEC);
    fcntl(g.fd[1], F_SETFL, O_NONBLOCK);
  }
  for (int s : want) {
    if (g.caught >> s & 1) continue;
    struct sigaction sa = {};
    sa.sa_handler = onSignal, sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask), sigaction(s, &sa, nullptr), g.caught |= 1ull << s;
  }
  return want;
}
bool nextSignal(const std::vector<int>& want, int& got, const std::atomic<bool>* cancel) {
  Signals& g = sigs();
  for (;;) {
    {
      std::lock_guard<std::mutex> l(g.mu);
      for (size_t i = 0; i < g.pending.size(); i++)
        if (std::find(want.begin(), want.end(), g.pending[i]) != want.end()) return got = g.pending[i], g.pending.erase(g.pending.begin() + i), true;
    }
    if (cancel && cancel->load()) return false;
    pollfd p{g.fd[0], POLLIN, 0};
    if (poll(&p, 1, cancel ? 100 : -1) <= 0) continue;
    char b[64];
    ssize_t k = read(g.fd[0], b, sizeof b);
    std::lock_guard<std::mutex> l(g.mu);
    for (ssize_t i = 0; i < k; i++) g.pending.push_back((unsigned char)b[i]);
  }
}
V n_waitSignal(V names) {
  std::vector<int> want = catchSignals(names, "waitSignal");
  int got = 0;
  nextSignal(want, got, nullptr);
  return str(signalName(got));
}

// ---- background calls: the work of `spawn fetch(...)` and the rest, on a thread of its own (isolate.cpp) ----
// Arguments are checked and copied when the job is made; work() touches no wika value; result() runs on the joiner.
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
struct OutputJob : BgJob {
  int pid = 0;
  bool got = false;
  std::string out, err;
  void work() override { got = readSome(pid, out, err, &cancel); }
  V result() override { return outputOf(got, out, err); }
};
struct WaitProcJob : BgJob {
  int pid = 0, st = 0;
  bool ended = false;
  void work() override { ended = waitEnd(pid, st, &cancel); }
  V result() override { return endOf(ended, st); }
};
struct SignalJob : BgJob {
  std::vector<int> want;
  int got = 0;
  bool ok = false;
  void work() override { ok = nextSignal(want, got, &cancel); }
  V result() override { return ok ? str(signalName(got)) : NIL; }
};
template <class Q, class Parse> void listArg(V v, const char* fn, std::vector<Q>& out, Parse parse) {
  if (!is(v, K::List)) ERR("@argument %s() expects a list, got %s", fn, typeName(v));
  for (V x : as<List>(v)->v()) out.push_back(parse(x, fn));
}
}  // namespace
BgJob* serveJob(const std::string& name, const V* args);  // accept, fileChanges (serve.cpp)
void serveInit();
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
  if (name == "readOutput") { auto j = new OutputJob; j->pid = pidArg(args[0], "readOutput"); return j; }
  if (name == "waitProcess") { auto j = new WaitProcJob; j->pid = pidArg(args[0], "waitProcess"); return j; }
  if (name == "waitSignal") { auto j = new SignalJob; j->want = catchSignals(args[0], "waitSignal"); return j; }
  if (name == "sleep") {
    if (!isNum(args[0])) ERR("@argument sleep() expects a number");
    auto j = new SleepJob;
    j->secs = num(args[0]) > 0 ? num(args[0]) : 0;
    return j;
  }
  return serveJob(name, args);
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
  std::string p = strArg(path, "writeFile", "the path"), s(bytesViewArg(text, "writeFile", "the text"));
  for (size_t i = 1; (i = p.find('/', i)) != std::string::npos; i++) mkdir(p.substr(0, i).c_str(), 0755);
  FILE* f = fopen(p.c_str(), "wb");
  if (!f || fwrite(s.data(), 1, s.size(), f) != s.size()) {
    if (f) fclose(f);
    ERR("@host writeFile(): could not write '%s': %s", p.c_str(), strerror(errno));
  }
  fclose(f);
  return NIL;
}
V n_environment() {
  Map* m = make<Map>();
  volatile V keep = box(m);  // on the stack while the strings below allocate
  (void)keep;
  for (char** e = environ; *e; e++)
    if (const char* eq = strchr(*e, '=')) mapPut(m, std::string_view(*e, eq - *e), str(eq + 1));
  return box(m);
}
V n_wikaPath() {
  std::string exe = exePath();
  return exe.empty() ? NIL : str(exe);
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
  std::string p = strArg(path, "appendFile", "the path"), s(bytesViewArg(text, "appendFile", "the text"));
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
  mapPut(m, "modified", box((double)statModified(st).tv_sec + statModified(st).tv_nsec / 1e9));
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

bool runProcess(const RunSpec& q, ProcResult& r) {
  std::string exe = exePath();
  if (exe.empty()) return false;
  std::string path = q.file, tmp;
  const std::string* source = q.hasSource ? &q.source : nullptr;
  if (source) {
    char t[] = "/tmp/wika-run-XXXXXX.wika";
    int fd = mkstemps(t, 5);
    if (fd < 0) return false;
    bool ok = write(fd, source->data(), source->size()) == (ssize_t)source->size();
    close(fd), path = tmp = t;
    if (!ok) return unlink(t), false;
  }
  Cmd cmd;
  cmd.argv = {exe}, cmd.timeout = q.timeout, cmd.cwd = q.cwd, cmd.input = q.input, cmd.hasInput = q.hasInput;
  cmd.argv.insert(cmd.argv.end(), q.args.begin(), q.args.end());
  cmd.argv.push_back(path);
  cmd.argv.insert(cmd.argv.end(), q.programArgs.begin(), q.programArgs.end());
  if (!q.env.empty()) {  // this program's environment, with q.env's names set
    cmd.hasEnv = true;
    for (char** e = environ; *e; e++) {
      std::string_view kv = *e;
      bool replaced = false;
      for (auto& [k, v] : q.env) replaced = replaced || (kv.size() > k.size() && kv.substr(0, k.size()) == k && kv[k.size()] == '=');
      if (!replaced) cmd.env.push_back(std::string(kv));
    }
    for (auto& [k, v] : q.env) cmd.env.push_back(k + "=" + v);
  }
  bool ok = spawnOne(cmd, r, false);
  if (!tmp.empty()) unlink(tmp.c_str());
  return ok;
}

void sysPreload() { lazycurl::api(); }
void sysInit() {
  native<n_fetch>("fetch"), native<n_fetchAll>("fetchAll"), native<n_exec>("exec"), native<n_execAll>("execAll");
  native<n_readFile>("readFile"), native<n_writeFile>("writeFile"), native<n_env>("env");
  native<n_environment>("environment"), native<n_wikaPath>("wikaPath");
  native<n_appendFile>("appendFile"), native<n_makeDir>("makeDir"), native<n_removeFile>("removeFile");
  native<n_fileInfo>("fileInfo"), native<n_realPath>("realPath"), native<n_cwd>("cwd");
  native<n_readLine>("readLine"), native<+[](V code) -> V { n_exit(code); }>("exit"), native<n_printErr>("printErr");
  native<n_startProcess>("startProcess"), native<n_readOutput>("readOutput"), native<n_waitProcess>("waitProcess");
  native<n_killProcess>("killProcess"), native<n_processId>("processId"), native<n_waitSignal>("waitSignal");
  native<n_writeInput>("writeInput"), native<n_closeInput>("closeInput");
  serveInit();
}
