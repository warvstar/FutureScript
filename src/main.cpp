// Driver: run a file, hot-patch it on save (-w), dump its machine code (--asm), or start a REPL.
#include "compile.h"
#include "fmt.h"
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <spawn.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
extern char** environ;
int lspCommand();

// The standard library: $WIKA_STD, else std/ beside the directory holding this binary (build/wika -> std/).
static void findStd() {
  if (const char* e = getenv("WIKA_STD"); e && *e) return void(stdRoot = canonicalPath(e));
  std::string d = exePath();
  if (d.empty()) return;
  d = d.substr(0, d.rfind('/'));
  d = d.substr(0, d.rfind('/')) + "/std";
  struct stat st;
  if (!stat(d.c_str(), &st) && S_ISDIR(st.st_mode)) stdRoot = d;
}

static std::string path;
static pthread_mutex_t watchMu = PTHREAD_MUTEX_INITIALIZER;
// (leaked: the watcher threads still read them while exit() runs destructors)
static std::vector<std::string>& watched = *new std::vector<std::string>;  // the program file and everything it imports
static std::vector<std::string>& inbox = *new std::vector<std::string>;    // lines typed into a running program (both guarded by watchMu)
static std::string replBuf;               // REPL input so far (more lines may follow)
static bool inMain;
static VM* mainVM;  // the watcher threads set its poll flag (vm is each thread's own)
static int fileChanged;

static Compiled load(bool reload) {
  double t0 = now();
  try {
    Compiled c = compile(path, reload, false);
    pthread_mutex_lock(&watchMu), watched = c.files, pthread_mutex_unlock(&watchMu);
    if (reload) fprintf(stderr, "[wika] %s (%.2f ms, %zu KB code)\n", c.log.c_str(), (now() - t0) * 1e3, jitLive() >> 10);
    return c;
  } catch (std::exception& e) {
    fflush(stdout);
    fprintf(stderr, "%s\n", e.what());
    return {};
  }
}
static int run(void* code) {  // 0 ok, 1 runtime error, 2 restart requested
  jmp_buf jb, *outer = errJmp;
  void* handler = vm->handler;  // REPL lines typed into a running program must not land in its try blocks
  u32 txn = vm->txn;            // an uncaught error rolls back the transactions opened since
  int st = 0;
  u32 eff = effEnter();        // unchecked, with no handlers, whatever the code it interrupts may do
  errJmp = &jb, vm->handler = nullptr;
  if (int r = setjmp(jb)) st = r, txnUnwind(txn);
  else vmCall(code);
  errJmp = outer, vm->handler = handler, effLeave(eff);
  return st;
}
// The program ended (st: 0, or 1 after an uncaught error): wait for the isolates it started, stopping them if it
// failed. A deadlock among them, or one that failed with nothing joining it, fails the program.
static int finish(int st, std::string* to = nullptr) {
  std::string r = isolatesFinish(st != 0);
  if (r.empty() || st) return st;
  if (to) *to = r + "\n";
  else fflush(stdout), fprintf(stderr, "runtime error: %s\n", r.c_str());
  return 1;
}
static int start(Compiled& c) {  // run the top level, then main() (rerun when a reload changes it)
  int st = run(c.chunk);
  jitRetire((CodeUnit*)c.chunk), inMain = true;
  for (Global* m; !st && (m = fnNamed(S_main)) && (st = run(m->stub)) == 2; st = 0) fputs("[wika] main() changed: restarting it\n", stderr);
  inMain = false;
  return finish(st);
}
// ---- --isolates N: the same code in N isolates at once, each on a thread of its own ----
// Isolates share no mutable state, so each must behave exactly as it would alone: the same output, the same end.
struct IsoJob { std::vector<void*> code; std::string out, err; int st = 0; const TestCase* test = nullptr; char status; std::string report; };
static void* isolateMain(void* p) {
  IsoJob& j = *(IsoJob*)p;
  vm = vmNew();
  Heap* h = heapNew(vm->runs);
  heapUse(h), threadInit(), isolateRoot();
  for (auto& g : globals) if (g.slot >= 0 && g.o) vm->globals[g.slot] = box(g.o);  // its functions and classes
  outSink = &j.out, errSink = &j.err;
  for (void* c : j.code) if ((j.st = run(c))) break;
  j.st = finish(j.st, &j.err);
  if (j.test) j.report = testReport(*j.test, j.st, j.err, j.status, &j.out);
  outSink = errSink = nullptr;
  heapFree(h), vmFree(vm), vm = nullptr;
  return nullptr;
}
static std::vector<IsoJob> inIsolates(int n, const std::vector<void*>& code, const TestCase* test = nullptr) {
  std::vector<IsoJob> jobs(n, IsoJob{code});
  jobs.front().test = test;
  std::vector<pthread_t> th(n);
  pthread_attr_t a;
  pthread_attr_init(&a), pthread_attr_setstacksize(&a, 64 << 20);
  isolates = n + 1;  // this one too: it waits, but its stack holds code
  for (int i = 0; i < n; i++) pthread_create(&th[i], &a, isolateMain, &jobs[i]);
  for (auto t : th) pthread_join(t, nullptr);
  isolates = 1;
  return jobs;
}
static std::string firstLine(const std::string& s) { return s.substr(0, s.find('\n')); }
static std::string differs(const std::vector<IsoJob>& jobs) {  // how isolate k (if any) ended up unlike the first
  for (size_t k = 1; k < jobs.size(); k++)
    if (jobs[k].out != jobs[0].out || jobs[k].st != jobs[0].st || firstLine(jobs[k].err) != firstLine(jobs[0].err))
      return "isolate " + std::to_string(k) + " ended differently: " + (jobs[k].st ? "error: " + firstLine(jobs[k].err) : "ok") +
             (jobs[k].out != jobs[0].out ? " (different output)" : "");
  return "";
}
static int startIsolates(Compiled& c, int n) {  // the program: its top level, then main()
  std::vector<void*> code{c.chunk};
  if (Global* m = fnNamed(S_main)) code.push_back(m->stub);
  auto jobs = inIsolates(n, code);
  jitRetire((CodeUnit*)c.chunk);
  fwrite(jobs[0].out.data(), 1, jobs[0].out.size(), stdout), fflush(stdout);
  if (jobs[0].st) fprintf(stderr, "runtime error: %s", jobs[0].err.c_str());
  if (std::string d = differs(jobs); !d.empty()) return fprintf(stderr, "[wika] %s\n", d.c_str()), 1;
  return jobs[0].st ? 1 : 0;
}

static Compiled compileStopped(const std::string& name, const std::string* text) {
  bool stopped = isolatesStop();  // other isolates run this code: none may run while it is patched
  try {
    Compiled c = compile(name, false, true, text);
    if (stopped) isolatesSync(), isolatesVerdict(true);
    return c;
  } catch (...) {
    if (stopped) isolatesVerdict(true);
    throw;
  }
}
static void eval(bool more) {  // compile and run replBuf, unless it is unfinished and `more` may follow
  try {
    Compiled c = compileStopped("<repl>", &replBuf);  // (then run with the others going again: it may wait on them)
    run(c.chunk), jitRetire((CodeUnit*)c.chunk);
  } catch (CompileError& e) {
    if (e.atEnd && more) return;
    fprintf(stderr, "%s\n", e.what());
  } catch (std::exception& e) { fprintf(stderr, "%s\n", e.what()); }
  replBuf.clear(), fflush(stdout);
}
static void evalInbox() {
  pthread_mutex_lock(&watchMu);
  std::vector<std::string> lines = std::move(inbox);
  inbox.clear(), pthread_mutex_unlock(&watchMu);
  for (auto& l : lines) replBuf += l, eval(l.size() > 1);  // an empty line gives up on unfinished input
}
// -w: after a reload, the tests it may have changed the outcome of (Compiled::rerun), each in the program as it now
// is and in a transaction that is rolled back, so the program goes on as if they had not run. A test that does what
// a rollback can't undo (writes a file, starts an isolate) is left to wika test.
static void retest(const Compiled& c) {
  if (c.rerun.empty()) return;
  retestBegin();
  for (int i : c.rerun) {
    const TestCase& t = c.tests[i];
    std::string err;
    errSink = &err;
    void* code = testStart(t);
    jmp_buf jb, *outer = errJmp;
    void* handler = vm->handler;
    u32 eff = effEnter(), depth = vm->txn;
    txnBegin();
    int st = 0;
    errJmp = &jb, testBailJmp = &jb, vm->handler = nullptr;
    if (int r = setjmp(jb)) st = r;
    else vmCall(code);
    testBailJmp = nullptr, errJmp = outer, vm->handler = handler;
    txnUnwind(depth), effLeave(eff);
    if (st != 3) st = finish(st, &err);
    errSink = nullptr;
    retestResult(t, st, err);
  }
  retestEnd();
}
// Runs at a safepoint (loop back-edge) on the main thread when a watched file changed or a line was typed, or while
// it waits on a channel or a task (isolateNudge). Inside a transaction (atomic { }) both wait for it to end.
// With isolates running, a reload stops them first (each at a poll or where it waits), so no code runs while it is
// patched; each then runs the new top level and reload() in a transaction of its own, and all of
// them commit, or all roll back.
static void hotReload() {
  if (vm != mainVM) return;  // an isolate it spawned: the main thread reloads it (isolatesParts)
  if (!(__atomic_fetch_and(&vm->poll, ~1u, __ATOMIC_ACQUIRE) & 1)) return;
  if (vm->txn) return void(txnPollLater = true);
  evalInbox();
  if (!__atomic_exchange_n(&fileChanged, 0, __ATOMIC_ACQUIRE)) return;
  bool stopped = isolatesStop();
  Compiled c = load(true);
  if (!c.chunk) {  // compile error: keep running the old code
    if (stopped) isolatesVerdict(true);
    return;
  }
  if (stopped) isolatesSync();
  // The new top level and the reload() hook (which migrates state) run as one transaction. If either fails, the
  // reload is undone: the data they changed, then the code. The program goes on as if the file had not changed.
  txnBegin();
  int st = run(c.chunk);
  Global* r = fnNamed(S_reload);
  void* hook = r && ((Fn*)r->o)->arity == 0 ? r->stub : nullptr;
  if (!st && hook) st = run(hook);
  std::string failed;
  if (!st && stopped) failed = isolatesParts(c.chunk, hook);
  jitRetire((CodeUnit*)c.chunk);
  if (st || !failed.empty()) {
    if (!failed.empty()) fprintf(stderr, "[wika] reload failed in %s\n", failed.c_str());
    rollbackReload(c.newVars);  // aborts the transaction, reverts the code, says how it went
    if (stopped) isolatesSync(), isolatesVerdict(false);
    return;
  }
  txnCommit();
  if (stopped) isolatesVerdict(true);
  retest(c);
  if (c.mainChanged && inMain) c = {}, longjmp(*errJmp, 2);  // unwind and rerun main()
}
static long long stamp() {
  pthread_mutex_lock(&watchMu);
  long long s = 0;
  for (auto& f : watched) {
    struct stat st;
    if (!stat(f.c_str(), &st)) s = s * 31 + statModified(st).tv_sec * 1000000000LL + statModified(st).tv_nsec;
  }
  return pthread_mutex_unlock(&watchMu), s;
}
static void waitChange() {  // typed lines still run meanwhile, so the stopped program's state can be inspected
  for (;; gfxPump(), usleep(50000))
    if (__atomic_exchange_n(&vm->poll, 0, __ATOMIC_ACQUIRE) && (evalInbox(), __atomic_exchange_n(&fileChanged, 0, __ATOMIC_ACQUIRE))) return;
}

// Each test has its own process, deadline and report pipe. Programs with C bindings normally exec per test:
// system frameworks like Metal must be initialized in a fresh process. Suites with inert library constructors
// can opt to inherit a clean JIT image and exec only when the test reaches a foreign call or host I/O.
static bool preflight, bindOnly;
static int childTest = -1, childFd = -1;
static TestRun childOpts;
static int jobOverride;
static const char* cacheOverride;  // wika test --cache
struct TestSettings {
  int jobs = 1;
  bool deferred = false;
  std::string cache;  // the shared cache: a directory or an http(s) URL
};
static int positiveCount(const std::string& s) {
  char* end;
  long n = strtol(s.c_str(), &end, 10);
  return !*end && n > 0 && n <= INT_MAX ? (int)n : 0;
}
static TestSettings testSettings() {
  TestSettings settings;
  const Package* pkg = packageOf(path);
  std::string config;
  if (pkg && readFile(pkg->dir + "/wika.test", config)) {
    std::istringstream lines(config);
    std::string line;
    for (int n = 1; std::getline(lines, line); n++) {
      std::istringstream fields(line);
      std::string key, value, extra;
      if (!(fields >> key)) continue;
      if ((fields >> value) && !(fields >> extra)) {
        if (key == "jobs") {
          settings.jobs = value == "auto" ? std::max(1L, sysconf(_SC_NPROCESSORS_ONLN)) : positiveCount(value);
          if (settings.jobs) continue;
        } else if (key == "native-libraries" && value == "on-call") { settings.deferred = true; continue; }
        else if (key == "cache") {  // a directory is the package's (relative to it)
          settings.cache = value.find("://") != std::string::npos || value[0] == '/' ? value : pkg->dir + "/" + value;
          continue;
        }
      }
      compileFail(pkg->dir + "/wika.test:" + std::to_string(n) + ": error: expected jobs auto, jobs <positive count>, native-libraries on-call, or cache <directory or URL>", false);
    }
  }
  if (jobOverride) settings.jobs = jobOverride;
  return settings;
}
static void sendReport(int fd, const TestCase& t, int st, const std::string& err) {
  char status;
  std::string text = testReport(t, st != 0, err, status);
  text.insert(text.begin(), status);
  for (size_t o = 0; o < text.size();) {
    ssize_t n = write(fd, text.data() + o, text.size() - o);
    if (n <= 0) break;
    o += n;
  }
}
// Build the exec argument vector before forking. An isolate can request the native process too.
struct NativeTestCommand {
  char exe[4096];
  std::string which, seed;
  char* args[12]{};
  NativeTestCommand(int index, int fd) : which(std::to_string(index) + ":" + std::to_string(fd)), seed(std::to_string(isolateSeed)) {
    snprintf(exe, sizeof exe, "%s", exePath().c_str());
    size_t i = 0;
    args[i++] = exe, args[i++] = (char*)"test";
    if (index >= 0) args[i++] = (char*)"--test-child", args[i++] = which.data();
    else args[i++] = (char*)(index == -1 ? "--test-top" : "--test-bind");
    args[i++] = (char*)"--seed", args[i++] = seed.data();
    if (childOpts.json) args[i++] = (char*)"--json";
    args[i++] = path.data();
  }
};
static NativeTestCommand* nativeCommand;
[[noreturn]] static void execNativeTest() {
  execv(nativeCommand->exe, nativeCommand->args);
  _exit(127);
}
static int prepareNativeTests(bool runTop) {
  NativeTestCommand cmd(runTop ? -1 : -2, -1);
  fflush(nullptr);
  pid_t pid;
  if (posix_spawn(&pid, cmd.exe, nullptr, nullptr, cmd.args, environ))
    return fputs("wika test: cannot start the native test process\n", stderr), 2;
  int st;
  while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return 2;
  if (!WIFEXITED(st)) return fputs("wika test: native initialization crashed\n", stderr), 2;
  return WEXITSTATUS(st);
}
static bool writeAll(int fd, const std::string& s) {
  for (size_t o = 0; o < s.size();) {
    ssize_t n = write(fd, s.data() + o, s.size() - o);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    o += n;
  }
  return true;
}
// A warm test (see testBail): its code in a transaction that is always rolled back, so the next test starts from the
// state the top level left, as a forked process would. Its report, status first; "b" if it stopped before something
// a rollback can't undo, to run again in a process of its own.
static std::string warmTest(const TestCase& t, uint64_t rng) {
  traceWarm(false), rngState() = rng;
  std::string err;
  errSink = &err;
  void* code = testStart(t);
  jmp_buf jb, *outer = errJmp;
  void* handler = vm->handler;
  u32 eff = effEnter();
  txnBeginTest();
  int st = 0;
  errJmp = &jb, testBailJmp = &jb, vm->handler = nullptr;
  if (int r = setjmp(jb)) st = r;
  else vmCall(code);
  testBailJmp = nullptr, errJmp = outer, vm->handler = handler;
  txnUnwind(0), effLeave(eff);
  if (st == 3) return errSink = nullptr, outSink = nullptr, "b";
  st = finish(st, &err);
  char status;
  std::string text = testReport(t, st != 0, err, status);
  errSink = nullptr;
  return text.insert(text.begin(), status), text;
}
// A warm process: the test numbers it is sent, one after another; each report goes back with its length first.
[[noreturn]] static void warmWorker(const std::vector<TestCase>& tests, int cmd, int rep) {
  jitForked(), traceWarm(true), gcCollect();  // (all the top level left marked live: see txnBeginTest)
  uint64_t rng = rngState();
  std::string in;  // test numbers read and not yet run (each report goes as soon as it's made: a later test may hang)
  for (size_t at = 0;;) {
    if (in.size() - at < 4) {
      in.erase(0, at), at = 0;
      char b[4096];
      ssize_t n = read(cmd, b, sizeof b);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      in.append(b, n);
      continue;
    }
    u32 i;
    memcpy(&i, in.data() + at, 4), at += 4;
    if (i >= tests.size()) break;
    std::string r = warmTest(tests[i], rng);
    u32 len = (u32)r.size();
    if (!writeAll(rep, r.insert(0, (char*)&len, 4))) break;
  }
  fflush(nullptr);
  _exit(0);
}
// A process running tests: a warm one (cmd >= 0), with the tests handed to it in order (the first is running), or one
// test's own (cmd -1, queue its one test).
struct TestProcess {
  pid_t pid;
  int fd, cmd = -1;
  std::deque<size_t> queue;
  double deadline = 0;  // the first of the queue's
  std::string buf;
};
struct TestResult {
  std::string report, error;
  bool done = false;
};
// Only the parent launches jobs. A forked test inherits the compiled program and top level as before. Warm processes
// (warm: no C libraries, no WIKA_TEST_FORK) run the tests a rollback can undo, each test it can't in a process of its
// own. Each warm process has up to AHEAD tests handed to it at once, so it goes from one to the next without waiting.
static void runProcesses(const std::vector<TestCase>& tests, int limit, const TestRun& opts, bool fresh, void* nativeTop, bool warm) {
  constexpr size_t AHEAD = 64;
  std::vector<TestProcess> procs;
  std::vector<TestResult> results(tests.size());
  std::deque<size_t> own;    // tests a warm process gave back: each runs in a process of its own
  std::deque<size_t> again;  // tests handed to a warm process that ended before it reached them (in order)
  size_t next = 0, printed = 0;
  fflush(nullptr);
  auto pipeWas = signal(SIGPIPE, SIG_IGN);  // a process that died mid-handoff fails the write, not this one
  testsBatched(true);
  auto count = [&](bool warmOnes) { return (int)std::count_if(procs.begin(), procs.end(), [&](auto& p) { return (p.cmd != -1) == warmOnes; }); };
  jitFull = nullptr;  // (what it prints from here can't be taken back)
  auto inChild = [&] {  // siblings have no ends of each other's pipes
    signal(SIGPIPE, pipeWas);
    for (auto& sibling : procs) {
      close(sibling.fd);
      if (sibling.cmd >= 0) close(sibling.cmd);
    }
  };
  auto startOwn = [&](size_t i) {  // test i in a process of its own
    const auto& t = tests[i];
    auto& result = results[i];
    result.done = true;
    int p[2];
    if (pipe(p)) return void(result.error = "cannot create a pipe for the test process\n");
    // Exec closes inherited read ends.
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    NativeTestCommand cmd((int)i, p[1]);
    pid_t pid;
    if (fresh) {
      posix_spawn_file_actions_t fa;
      posix_spawn_file_actions_init(&fa);
      posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
      posix_spawn_file_actions_adddup2(&fa, 1, 2);
      if (posix_spawn(&pid, cmd.exe, &fa, nullptr, cmd.args, environ)) pid = -1;
      posix_spawn_file_actions_destroy(&fa);
    } else fflush(nullptr), pid = fork();  // (what's printed and not yet flushed isn't the child's to print)
    if (pid < 0) return close(p[0]), close(p[1]), void(result.error = "cannot start the test process\n");
    if (!pid) {
      close(p[0]);
      inChild();
      std::string err;
      errSink = &err;
      int st = 0;
      if (nativeTop) {
        // The preflight showed top-level output once. Every native test executes its own top level.
        int sink = open("/dev/null", O_WRONLY);
        if (sink < 0 || dup2(sink, 1) < 0 || dup2(sink, 2) < 0) _exit(127);
        close(sink);
        nativeCommand = &cmd;
        enterNativeTest = execNativeTest;
      }
      jitForked();
      if (nativeTop) st = finish(run(nativeTop), &err);
      void* code = testStart(t);
      if (st) err = "the top level failed in the test's process: " + err;
      else st = finish(run(code), &err);
      sendReport(p[1], t, st, err);
      _exit(0);
    }
    close(p[1]);
    result.done = false;
    procs.push_back({pid, p[0], -1, {i}, now() + opts.timeout});
  };
  auto startWarm = [&]() -> bool {
    int c[2], r[2];
    if (pipe(c)) return false;
    if (pipe(r)) return close(c[0]), close(c[1]), false;
    fflush(nullptr);
    pid_t pid = fork();
    if (pid < 0) return close(c[0]), close(c[1]), close(r[0]), close(r[1]), false;
    if (!pid) {
      close(c[1]), close(r[0]);
      inChild();
      warmWorker(tests, c[0], r[1]);
    }
    close(c[0]), close(r[1]);
    procs.push_back({pid, r[0], c[1]});
    return true;
  };
  auto runnable = [&](size_t i) {
    const auto& t = tests[i];
    return t.pending.empty() && testChosen(opts, t) && !traceCached(t);
  };
  auto ended = [&](TestProcess& j, bool timeout) {  // j's process ended (or timed out): what it was running failed
    close(j.fd);
    if (j.cmd >= 0) close(j.cmd);
    int st = 0;
    while (waitpid(j.pid, &st, 0) < 0 && errno == EINTR) {}
    if (j.queue.empty()) return;
    size_t first = j.queue.front();
    j.queue.pop_front();
    auto& r = results[first];
    if (j.cmd == -1) r.report = std::move(j.buf);
    char why[128] = {};
    if (timeout) snprintf(why, sizeof why, "timed out after %g s\n", opts.timeout);
    else if (WIFSIGNALED(st)) snprintf(why, sizeof why, "the test process crashed: %s\n", strsignal(WTERMSIG(st)));
    else if (j.cmd != -1 || r.report.empty() || WEXITSTATUS(st)) snprintf(why, sizeof why, "the test process exited (status %d) without a report\n", WEXITSTATUS(st));
    r.error = why, r.done = true;
    again.insert(again.end(), j.queue.begin(), j.queue.end()), std::sort(again.begin(), again.end());
  };
  while (printed < tests.size()) {
    while (!own.empty() && count(false) < limit) startOwn(own.front()), own.pop_front();
    for (;;) {  // hand out tests: to the warm process with the fewest, while it has fewer than AHEAD
      size_t i;
      if (!again.empty()) i = again.front();
      else {
        while (next < tests.size() && !runnable(next)) results[next++].done = true;
        if (next >= tests.size()) break;
        i = next;
      }
      if (!warm) {
        if (count(false) >= limit) break;
        again.empty() ? (void)next++ : again.pop_front();
        startOwn(i);
        continue;
      }
      TestProcess* w = nullptr;
      for (auto& p : procs)
        if (p.cmd >= 0 && (!w || p.queue.size() < w->queue.size())) w = &p;
      if ((!w || !w->queue.empty()) && count(true) < limit) {
        if (!startWarm()) { warm = false; continue; }  // (no warm process: each in its own, as before)
        w = &procs.back();
      }
      if (!w || w->queue.size() >= AHEAD) break;
      u32 n = (u32)i;
      if (!writeAll(w->cmd, std::string((char*)&n, 4))) { kill(w->pid, SIGKILL), close(w->cmd), w->cmd = -2; continue; }  // (reaped below)
      again.empty() ? (void)next++ : again.pop_front();
      if (w->queue.empty()) w->deadline = now() + opts.timeout;
      w->queue.push_back(i);
    }
    if (next >= tests.size() && own.empty() && again.empty())  // nothing left to hand out: idle warm processes end
      for (auto& p : procs) if (p.cmd >= 0 && p.queue.empty()) close(p.cmd), p.cmd = -2;
    // Reports, pending tests and cache updates remain in declaration order, whatever order the processes finish.
    while (printed < next && results[printed].done) {
      auto& r = results[printed];
      auto& t = tests[printed++];
      if (!testStart(t)) continue;
      if (!r.error.empty()) testFinish(t, true, r.error);
      else testRecord(r.report[0], r.report.substr(1));
      r = {};
    }
    if (procs.empty()) continue;
    std::vector<pollfd> fds;
    double deadline = 1e300;
    for (auto& j : procs) {
      fds.push_back({j.fd, POLLIN, 0});
      if (!j.queue.empty()) deadline = std::min(deadline, j.deadline);
    }
    int ready = poll(fds.data(), fds.size(), 0);  // (what's ready now, else flush what's printed and wait)
    if (ready == 0) fflush(stdout), ready = poll(fds.data(), fds.size(), deadline == 1e300 ? -1 : (int)(std::max(0., deadline - now()) * 1000) + 1);
    if (ready < 0 && errno == EINTR) continue;
    for (size_t i = procs.size(); i-- > 0;) {
      auto& j = procs[i];
      bool timeout = !j.queue.empty() && now() >= j.deadline;
      if (timeout) kill(j.pid, SIGKILL);
      else if (fds[i].revents) {
        char buf[65536];
        ssize_t n = read(j.fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n > 0) {
          j.buf.append(buf, n);
          if (j.cmd == -1) continue;  // one test's own process: its report ends when it exits
          size_t at = 0;
          for (u32 len; j.buf.size() - at >= 4 && j.buf.size() - at >= 4 + (len = *(u32*)(j.buf.data() + at));) {  // a warm process's reports
            std::string r = j.buf.substr(at + 4, len);
            at += 4 + len;
            if (j.queue.empty()) continue;
            size_t t = j.queue.front();
            j.queue.pop_front(), j.deadline = now() + opts.timeout;
            if (r == "b") own.push_back(t);
            else results[t].report = std::move(r), results[t].done = true;
          }
          j.buf.erase(0, at);
          continue;
        }
      } else continue;
      ended(j, timeout);
      procs.erase(procs.begin() + i);
    }
  }
  for (auto& p : procs) {  // (warm processes told to end)
    close(p.fd);
    if (p.cmd >= 0) close(p.cmd);
    while (waitpid(p.pid, nullptr, 0) < 0 && errno == EINTR) {}
  }
  signal(SIGPIPE, pipeWas), testsBatched(false);
}
// wika test: the top level runs once, then each `test` block in order (main() is not called), each in its own process.
static char** mainArgv;
static int runTests(const TestRun& o) {
  testsBegin(o);
  if (childTest < 0 && !preflight && !getenv("WIKA_JIT_MB"))  // out of room compiling: again, with all of it
    jitFull = [] {
      std::string exe = exePath();
      if (!exe.empty()) fflush(nullptr), setenv("WIKA_JIT_MB", "128", 1), execv(exe.c_str(), mainArgv);
    };
  // Keep native libraries and their constructors out of the forking process. A fresh exec validates
  // every binding and runs the real top level; a test that touches the host execs before doing so.
  TestSettings settings;
  Compiled c;
  try {
    if (childTest < 0 && !preflight && !o.isolates) settings = testSettings();
    deferTestLibraries = settings.deferred;
    const char* env = getenv("WIKA_TEST_CACHE");
    std::string shared = cacheOverride ? cacheOverride : env && *env ? env : settings.cache;
    if (childTest < 0 && !preflight && shared != "none") traceShared(shared);
    c = compile(path, false, false, nullptr, true);
  } catch (std::exception& e) { return reportCompileError(e.what()), 2; }
  for (size_t i = 0; i < c.tests.size(); i++) c.tests[i].index = (int)i;
  if (preflight) {
    if (bindOnly) return 0;
    std::string err;
    errSink = &err;
    int st = finish(run(c.chunk), &err);
    errSink = nullptr;
    if (st) reportTopError(err);
    return st;
  }
  if (childTest >= 0) {  // spawned for one test: the top level, then it, reported to the parent
    if (childTest >= (int)c.tests.size()) return 2;
    std::string err;
    errSink = &err;
    const TestCase& t = c.tests[childTest];
    int st = finish(run(c.chunk), &err);
    void* code = st ? nullptr : testStart(t);
    if (st) testStart(t), err = "the top level failed in the test's process: " + err;
    else if (code) st = finish(run(code), &err);
    sendReport(childFd, t, st, err);
    fflush(nullptr);
    _exit(0);
  }
  childOpts = o;
  if (o.isolates) {  // each test in o.isolates isolates at once, each running the top level first
    for (auto& t : c.tests) {
      if (!testStart(t)) continue;
      auto jobs = inIsolates(o.isolates, {c.chunk, t.code}, &t);
      if (std::string why = differs(jobs); !why.empty()) testFinish(t, true, why);
      else testRecord(jobs[0].status, jobs[0].report);
    }
    jitRetire((CodeUnit*)c.chunk);
    return std::max(testsEnd(), reportInterfaces(checkInterfaces(c), o.json, path) ? 1 : 0);
  }
  std::string err;
  errSink = &err;
  bool runTop = testsToRun(c.tests) != 0;
  int st = hasTestLibraries ? prepareNativeTests(runTop) : runTop ? finish(run(c.chunk), &err) : 0;
  auto api = [&](int st) { return reportInterfaces(checkInterfaces(c), o.json, path) ? std::max(st, 1) : st; };
  if (st) {
    errSink = nullptr;
    if (!hasTestLibraries) reportTopError(err);
    return api(st);
  }
  bool fresh = false;
  if (!settings.deferred)
    for (auto& d : c.packages)
      if (const Package* p = packageAt(d))
        for (auto& m : p->mods) fresh |= m.kind == "c";
  // libcurl and AppKit load when first used, and with them the Objective-C runtime, which won't start in a process
  // forked from one with threads: a program that may fetch or open a window has it loaded here, before the forks.
  for (const char* f : {"fetch", "fetchAll", "window"})
    if (traceNames(f)) { sysPreload(); break; }
  bool warm = !fresh && !hasTestLibraries && !getenv("WIKA_TEST_FORK");
  runProcesses(c.tests, settings.jobs, o, fresh, hasTestLibraries ? c.chunk : nullptr, warm);
  jitRetire((CodeUnit*)c.chunk);
  errSink = nullptr;
  return api(testsEnd());
}
// wika api [--check] file.wika: write (or with --check, just report) the .api file of each file it compiles
static int apiCommand(bool check) {
  Compiled c;
  try {
    c = compile(path, false, false);
  } catch (std::exception& e) { return fflush(stdout), fprintf(stderr, "%s\n", e.what()), 2; }
  if (check) return reportInterfaces(checkInterfaces(c), false, path) ? 1 : 0;
  return writeInterfaces(c, path) < 0 ? 1 : 0;  // a breaking change without a version bump is held back
}
// wika init [dir]: a new package in dir (default: here), named after it: wika.pkg, <name>.wika with a pub function, main
// and a test, its .api, and .wika-cache/ in .gitignore. Nothing is overwritten: if a file it would write exists, it
// writes none. (.gitignore is appended to.)
static int initCommand(int argc, char** argv) {
  if (argc > 3 || (argc == 3 && argv[2][0] == '-')) return fputs("usage: wika init [dir]\n", stderr), 2;
  std::string dir = argc == 3 ? argv[2] : ".";
  while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
  for (size_t i = 1; i <= dir.size(); i++)  // make dir and its parents
    if ((i == dir.size() || dir[i] == '/') && mkdir(dir.substr(0, i).c_str(), 0755) && errno != EEXIST)
      return fprintf(stderr, "wika init: could not make %s: %s\n", dir.substr(0, i).c_str(), strerror(errno)), 1;
  std::string abs = canonicalPath(dir), name = abs.substr(abs.rfind('/') + 1);
  for (char& c : name) if (!isalnum((unsigned char)c) && c != '_') c = '_';  // my-app -> my_app: a name is an identifier
  if (name.empty() || isdigit((unsigned char)name[0])) name = "_" + name;
  std::string at = dir == "." ? "" : dir + "/", root = at + name + ".wika";
  for (std::string f : {at + "wika.pkg", root, at + name + ".api"})
    if (struct stat st; !stat(f.c_str(), &st)) return fprintf(stderr, "wika init: %s already exists, so nothing was written\n", f.c_str()), 1;
  std::string pkg = "name " + name + "\nversion 0.1.0\n";
  std::string src = "// " + name + ": `wika " + name + ".wika` runs main, `wika -w " + name + ".wika` reloads it on save, `wika test " + name +
                    ".wika` runs the tests.\n// pub names are the package's interface, kept in " + name + ".api: `wika api " + name +
                    ".wika` updates it when they change.\n\n"
                    "pub fn greet(who: str): str { return \"hello, {who}\" }\n\n"
                    "fn main() {\n  print(greet(\"world\"))\n}\n\n"
                    "test \"greet\" {\n  expect greet(\"wika\") == \"hello, wika\"\n}\n";
  if (!saveFile(at + "wika.pkg", &pkg) || !saveFile(root, &src)) return fprintf(stderr, "wika init: could not write in %s: %s\n", abs.c_str(), strerror(errno)), 1;
  printf("created %swika.pkg\ncreated %s\n", at.c_str(), root.c_str());
  std::string ignore, gi = at + ".gitignore";
  bool had = readFile(gi, ignore);
  if (ignore.find(".wika-cache") == std::string::npos) {  // `wika test --changed` keeps its cache there
    ignore += (ignore.empty() || ignore.back() == '\n' ? "" : "\n") + std::string(".wika-cache/\n");
    if (saveFile(gi, &ignore)) printf("%s %s\n", had ? "added .wika-cache/ to" : "created", gi.c_str());
  }
  path = root;
  rtInit();
  try {
    for (auto& is : checkInterfaces(compile(path, false, false)))
      if (saveFile(is.api, &is.want)) printf("created %s%s\n", at.c_str(), is.api.substr(is.api.rfind('/') + 1).c_str());
  } catch (std::exception& e) { return fprintf(stderr, "%s\n", e.what()), 1; }
  printf("\n%s  wika %s.wika         run it\n  wika test %s.wika    test it\n", dir == "." ? "" : ("  cd " + dir + "\n").c_str(), name.c_str(), name.c_str());
  return 0;
}

// wika map [--pub] [--json] [--effects] [--gpu] [--profile run.prof] [--budget n] file.wika [name...]: the packages, files
// and declarations the program uses (--gpu: and which functions are, or could be, gpu fns; --profile: their counts)
static int mapCommand(bool pubOnly, bool json, bool effects, long budget, const std::string& query) {
  Compiled c;
  inferEffectsWanted = effects || json, mapShowsEffects = effects;  // --effects: and what each function does (--json: for each one's deep hash)
  try {
    c = compile(path, false, false);
  } catch (std::exception& e) {  // the map anyway, from the source: what the imports reach
    c = programFromSource(path);
    fflush(stdout), fprintf(stderr, "%s\n", e.what());
    if (c.sources.empty()) return 2;
    std::string note = "it doesn't compile (wika check " + path + " lists why), so this map is read from the source alone: it may miss files a broken import names" +
                       (effects ? ", and --effects needs a program that compiles" : "");
    if (json) fprintf(stderr, "wika map: %s\n", note.c_str());
    else printf("// %s\n", note.c_str());
  }
  return printMap(c, pubOnly, json, query, path, budget) || query.empty() ? 0 : (fprintf(stderr, "nothing matches '%s'\n", query.c_str()), 1);
}

static int repl() {
  char* line = nullptr;
  size_t cap = 0;
  for (ssize_t n;;) {
    fputs(replBuf.empty() ? "> " : ". ", stdout), fflush(stdout);
    if ((n = getline(&line, &cap, stdin)) < 0) return puts(""), 0;
    replBuf.append(line, n), eval(n > 1);
  }
}
static int dumpAsm() {  // assemble the emitted words with clang and disassemble with otool
  std::string listing = ".text\n", tmp = "/tmp/wika-asm-" + std::to_string(getpid());
  asmListing = &listing;
  Compiled c = load(false);
  asmListing = nullptr;
  if (!c.chunk) return 1;
  FILE* f = fopen((tmp + ".s").c_str(), "w");
  fputs(listing.c_str(), f), fclose(f);
  std::string cmd = disassembleCmd(tmp) + "; rm -f " + tmp + ".s " + tmp + ".o";
  return system(cmd.c_str()) ? 1 : 0;
}

// wika worker ...: Cloudflare Worker bundles, made by web/worker.mjs (Node) next to this binary's build/ directory
static int workerCommand(int argc, char** argv) {
  std::string script = exePath();
  if (script.empty()) return fputs("wika worker: cannot find the wika binary\n", stderr), 2;
  for (int up = 0; up < 2; up++) script = script.substr(0, script.rfind('/'));  // build/wika -> the repository
  script += "/web/worker.mjs";
  std::vector<char*> av{(char*)"node", script.data()};
  for (int i = 2; i < argc; i++) av.push_back(argv[i]);
  av.push_back(nullptr);
  execvp("node", av.data());
  return fprintf(stderr, "wika worker: cannot run node (%s): it runs %s\n", strerror(errno), script.c_str()), 2;
}

// A crash still writes what the program printed (stdout is fully buffered, for speed): flush, unless another thread
// holds stdout (waiting could hang instead of crashing), then die of the same signal.
static void flushAndDie(int sig) {
  if (ftrylockfile(stdout) == 0) fflush(stdout), funlockfile(stdout);
  signal(sig, SIG_DFL), raise(sig);
}
static void onCrash() {
  static char alt[1 << 16];  // a stack overflow leaves no stack to run the handler on
  stack_t ss = {};
  ss.ss_sp = alt, ss.ss_size = sizeof alt;
  sigaltstack(&ss, nullptr);
  struct sigaction sa = {};
  sa.sa_handler = flushAndDie, sa.sa_flags = SA_ONSTACK | SA_RESETHAND;
  for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, nullptr);
}

// wika --publish dir file.wika: compile the program into a chain of patches in dir, which wika-run dir (or wika --patch
// dir, or an app's wika-run) follows (patch.cpp): dir/chain, a new id each time this starts, then 0.patch, and another
// patch each time the program's files change (a failed compile's too: it changes state; the client runs nothing of
// it). Each lands whole (written beside, then renamed). If the first compile fails, this starts again, from nothing,
// once the files change: a chain starts from a program that compiled.
static int publish(const std::string& dir, char** argv) {
  namespace fs = std::filesystem;
  std::string self = exePath();
  if (self.empty()) return fputs("wika --publish: where is this binary?\n", stderr), 1;
  patchLayout(), rtInit(), patchBegin();
  watched = {path};
  auto changed = [] { for (long long t = stamp(); stamp() == t;) usleep(100000); usleep(30000); };
  Compiled c = load(false);
  if (!c.chunk) return fputs("[wika] waiting for changes...\n", stderr), changed(), execv(self.c_str(), argv), perror("wika: execv"), 1;
  std::error_code ec;
  fs::create_directories(dir, ec);
  for (auto& e : fs::directory_iterator(dir, ec)) if (e.path().extension() == ".patch") fs::remove(e.path(), ec);
  auto land = [&](const std::string& name, const std::string& text) {  // whole, or not at all
    std::string at = dir + "/" + name, tmp = at + ".part";
    if (!saveFile(tmp, &text) || rename(tmp.c_str(), at.c_str())) fprintf(stderr, "wika --publish: cannot write %s\n", at.c_str()), exit(1);
  };
  uint8_t r[12];
  arc4random_buf(r, sizeof r);
  std::string id;
  for (uint8_t b : r) id += "0123456789abcdef"[b >> 4], id += "0123456789abcdef"[b & 15];
  land("chain", id);
  for (int k = 0;; k++) {
    std::string tmp = dir + "/" + std::to_string(k) + ".patch.part", text;
    if (!patchSave(tmp, c) || !readFile(tmp, text)) return fprintf(stderr, "wika --publish: cannot write %s\n", tmp.c_str()), 1;
    land(std::to_string(k) + ".patch", text);
    fprintf(stderr, "[wika] %s/%d.patch (%zu KB)%s\n", dir.c_str(), k, text.size() >> 10, c.chunk ? "" : ": a failed compile's state");
    changed();
    c = load(true);
  }
}

// wika bundle [-o App.app] file.wika: a macOS app that runs the program without its sources. Contents/MacOS has
// build/wika-run (as the app's name) and the libraries the program's externs use, each with its companions beside it
// (name_*.dylib, which a library may load itself: libwikagpu.dylib's libwikagpu_dawn.dylib); Contents/Resources has
// the program, compiled (app.patch: see patch.cpp). System libraries, and those the binary loads itself, stay out.
std::vector<std::string> patchLibraries();  // patch.cpp
static int bundleCommand(int argc, char** argv) {
  namespace fs = std::filesystem;
  std::string out;
  for (int i = 2; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-o" && i + 1 < argc) out = argv[++i];
    else if (a[0] == '-' || !path.empty()) return fputs("usage: wika bundle [-o App.app] file.wika\n", stderr), 2;
    else path = a;
  }
  if (path.empty()) return fputs("usage: wika bundle [-o App.app] file.wika\n", stderr), 2;
  std::string self = exePath();
  if (self.empty()) return fputs("wika bundle: where is this binary?\n", stderr), 1;
  fs::path me = self, runner = me.parent_path() / ("wika-run" + me.filename().string().substr(4));  // (wika-debug: wika-run-debug)
  if (!fs::exists(runner)) return fprintf(stderr, "wika bundle: no %s (python3 build.py builds it)\n", runner.c_str()), 1;
  std::string name = fs::path(path).stem().string();
  fs::path app = out.empty() ? fs::path(name + ".app") : fs::path(out);
  if (fs::exists(app) && !fs::exists(app / "Contents" / "Info.plist")) return fprintf(stderr, "wika bundle: %s exists and is no app\n", app.c_str()), 1;
  patchLayout(), rtInit(), patchBegin();
  watched = {path};
  Compiled c = load(false);
  if (!c.chunk) return 1;
  fs::path bin = app / "Contents" / "MacOS", res = app / "Contents" / "Resources";
  std::error_code ec;
  fs::create_directories(bin, ec), fs::create_directories(res, ec);
  if (ec) return fprintf(stderr, "wika bundle: %s: %s\n", app.c_str(), ec.message().c_str()), 1;
  if (!patchSave(res / "app.patch", c)) return fprintf(stderr, "wika bundle: cannot write %s\n", (res / "app.patch").c_str()), 1;
  auto copy = [&](const fs::path& from, const fs::path& to) {
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::permissions(to, fs::status(from).permissions(), ec);
    if (ec) fprintf(stderr, "wika bundle: %s: %s\n", from.c_str(), ec.message().c_str());
    return !ec;
  };
  if (!copy(runner, bin / name)) return 1;
  std::set<std::string> libs;
  for (auto& lib : patchLibraries()) {  // each, and its companions
    libs.insert(lib);
    fs::path l = lib;
    for (auto& e : fs::directory_iterator(l.parent_path(), ec))
      if (std::string f = e.path().filename().string(); f.starts_with(l.stem().string() + "_") && f.ends_with(".dylib")) libs.insert(e.path().string());
  }
  for (auto& l : libs) if (!copy(l, bin / fs::path(l).filename())) return 1;
  std::string id;
  for (char ch : name) id += isalnum((unsigned char)ch) || ch == '-' ? ch : '-';
  std::string plist = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                      "<plist version=\"1.0\"><dict>\n  <key>CFBundleExecutable</key><string>" + name + "</string>\n  <key>CFBundleIdentifier</key><string>dev.wika." + id +
                      "</string>\n  <key>CFBundleName</key><string>" + name + "</string>\n  <key>CFBundlePackageType</key><string>APPL</string>\n"
                      "  <key>CFBundleShortVersionString</key><string>1.0</string>\n  <key>NSHighResolutionCapable</key><true/>\n</dict></plist>\n";
  if (!saveFile(app / "Contents" / "Info.plist", &plist)) return fprintf(stderr, "wika bundle: cannot write Info.plist\n"), 1;
  printf("%s: %s, its patch (%ju KB)%s\n", app.c_str(), name.c_str(), (uintmax_t)fs::file_size(res / "app.patch") >> 10, libs.empty() ? "" : " and its libraries:");
  for (auto& l : libs) printf("  %s\n", fs::path(l).filename().c_str());
  return 0;
}

// Both commands analyze the entry and its imports without executing the program.
static int inspectCommand(int argc, char** argv, bool refs) {
  bool writes = false, fix = false;
  std::vector<std::string> args;
  for (int i = 2; i < argc; i++) {
    if (refs && std::string_view(argv[i]) == "--writes") writes = true;
    else if (!refs && std::string_view(argv[i]) == "--fix") fix = true;
    else if (argv[i][0] != '-') args.emplace_back(argv[i]);
    else return fprintf(stderr, "unknown option: %s\n", argv[i]), 2;
  }
  if (args.size() != (refs ? 2u : 1u))
    return fputs(refs ? "usage: wika refs file.wika Class.field [--writes]\n" : "usage: wika check [--fix] file.wika\n", stderr), 2;
  rtInit();
  CompileCheck::Buffers buffers;
  CompileCheck check{buffers};
  check.referenceQuery = refs;
  auto diagnostics = compileDiagnostics(args[0], check);
  bool failed = false;
  // --fix: what a note says to write instead, written (gpu-num: a gpu fn's num, f32), each file's from its end back
  std::map<std::string, std::vector<std::pair<int, int>>> fixes;  // file -> (line, column)s
  for (const auto& d : diagnostics) {
    if (fix && d.code == "gpu-num") { fixes[d.file].push_back({d.line, d.column}); continue; }
    if (refs && d.severity > 1) continue;
    fprintf(stderr, "%s:%d:%d: %s: %s [%s]\n", d.file.c_str(), d.line, d.column, d.severity == 1 ? "error" : d.severity == 2 ? "warning" : "note", d.message.c_str(), d.code.c_str());
    failed |= d.severity == 1;
  }
  for (auto& [path, at] : fixes) {
    std::string text;
    if (!readFile(path, text)) return fprintf(stderr, "wika check --fix: can't read %s\n", path.c_str()), 1;
    std::vector<size_t> starts{0};
    for (size_t i = 0; i < text.size(); i++) if (text[i] == '\n') starts.push_back(i + 1);
    std::vector<size_t> offs;
    for (auto [l, c] : at)
      if (l >= 1 && (size_t)l <= starts.size() && text.compare(starts[l - 1] + c - 1, 3, "num") == 0) offs.push_back(starts[l - 1] + c - 1);
    std::sort(offs.rbegin(), offs.rend());
    offs.erase(std::unique(offs.begin(), offs.end()), offs.end());
    for (size_t o : offs) text.replace(o, 3, "f32");
    FILE* out = fopen(path.c_str(), "wb");
    bool wrote = out && fwrite(text.data(), 1, text.size(), out) == text.size();
    if (out) wrote &= fclose(out) == 0;
    if (!wrote) return fprintf(stderr, "wika check --fix: can't write %s\n", path.c_str()), 1;
    fprintf(stderr, "%s: %zu num%s in gpu fns now f32\n", path.c_str(), offs.size(), offs.size() == 1 ? "" : "s");
  }
  if (failed) return 1;  // (warnings and notes alone: it compiles)
  if (!refs) return 0;
  const auto& index = check.symbols;
  const auto& query = args[1];
  int target = -1;
  for (size_t i = 0; i < index.declarations.size(); i++) {
    const auto& d = index.declarations[i];
    std::string qualified = d.container + "." + d.name;
    if (d.kind != "field" || (qualified != query && !qualified.ends_with("." + query))) continue;
    if (query.find('.') == std::string::npos) break;
    if (target >= 0) return fprintf(stderr, "ambiguous field: %s (include the module name)\n", query.c_str()), 2;
    target = int(i);
  }
  if (target < 0) return fprintf(stderr, "unknown field: %s\n", query.c_str()), 2;
  std::map<CompileSymbols::Site, std::string> results;
  for (auto& u : index.unresolved)
    if (u.name == index.declarations[target].name && (!writes || u.role == CompileSymbols::Write))
      results[u.site] = u.role == CompileSymbols::Write ? "possible write" : "possible read";
  for (auto& u : index.occurrences)
    if (u.declaration == target && (!writes || u.role == CompileSymbols::Write))
      results[u.site] = u.role == CompileSymbols::Decl ? "declaration" : u.role == CompileSymbols::Write ? "write" : "read";

  for (auto& [site, role] : results) {
    const auto& lines = index.lineStarts[site.file];
    auto next = std::upper_bound(lines.begin(), lines.end(), size_t(site.offset));
    printf("%s:%td:%zu: %s %s\n", index.files[site.file].c_str(), next - lines.begin(), site.offset - next[-1] + 1,
           role.c_str(), query.c_str());
  }
  return 0;
}


static std::string profileTimeNames;  // --time f,g (the time pass of --passes)
static bool evidenceChild;            // --evidence-as: a run of std/tools/runs.wika's evidence()
static std::string ablateFile;        // --ablate-file: where the first of ablate()'s runs keeps f's results for the second
static std::string causalSpeedups = "0,25,50,75,100";
static std::string gpuAblateModes, gpuAblateAs;
// std/tools/<name>.wika run with args (this binary, its output the command's): wika's tools written in wika. replace:
// in this process's place (a long-running tool: a signal sent to this pid reaches it)
static int runTool(const char* name, const std::vector<std::string>& args, bool replace = false) {
  std::string tool = stdRoot + "/tools/" + name + ".wika";
  struct stat st;
  if (stdRoot.empty() || stat(tool.c_str(), &st)) return fprintf(stderr, "wika %s: can't find %s (std/ beside build/, or $WIKA_STD)\n", name, tool.c_str()), 2;
  std::string exe = exePath();
  if (exe.empty()) return fprintf(stderr, "wika %s: where is this binary?\n", name), 2;
  std::vector<std::string> a = {exe, tool};
  a.insert(a.end(), args.begin(), args.end());
  std::vector<char*> av;
  for (auto& x : a) av.push_back(x.data());
  av.push_back(nullptr);
  pid_t pid;
  fflush(nullptr);
  if (replace) return execv(exe.c_str(), av.data()), perror(name), 2;
  if (int e = posix_spawn(&pid, exe.c_str(), nullptr, nullptr, av.data(), environ)) return errno = e, perror(name), 2;
  int ws;
  while (waitpid(pid, &ws, 0) < 0) if (errno != EINTR) return perror(name), 2;
  return WIFEXITED(ws) ? WEXITSTATUS(ws) : 2;
}
// wika perf [--json] [--check] [--baseline report.json] [--replay log] [--repeat n] [--save run.prof] (file.wika
// [args...] | run.prof): bad patterns in hot code, std/tools/perf.wika's report from a counts, a wall and a samples pass
// (std/tools/runs.wika's, of the replay when given), or from a profile that has them
static int perfCommand(int argc, char** argv) {
  bool json = false, check = false;
  std::string baseline, replay, save, repeat = "1";
  int i = 2;
  for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
    std::string a = argv[i];
    if (a == "--json") json = true;
    else if (a == "--check") check = true;
    else if (a == "--baseline" && i + 1 < argc) baseline = argv[++i];
    else if (a == "--replay" && i + 1 < argc) replay = argv[++i];
    else if (a == "--save" && i + 1 < argc) save = argv[++i];
    else if (a == "--repeat" && i + 1 < argc) repeat = std::to_string(std::max(1, atoi(argv[++i])));
    else return fprintf(stderr, "wika perf: unknown option %s\n", argv[i]), 2;
  }
  if (i >= argc) return fputs("usage: wika perf [--json] [--check] [--baseline report.json] [--replay log] [--repeat n] [--save run.prof] (file.wika [args...] | run.prof)\n", stderr), 2;
  std::string target = argv[i];
  bool given = target.ends_with(".prof");
  std::string prof = given ? target : !save.empty() ? save : "/tmp/wika-perf-" + std::to_string(getpid()) + ".prof";
  if (!given) {  // the passes (of the replay, when given, so all three do the same work)
    unlink(prof.c_str());  // (so only these runs' profile is reported)
    std::vector<std::string> a = {"--", "passes", "--profile", prof, "--passes", "counts,wall,samples", "--repeat", repeat, "--quiet", "--name", "wika perf"};
    if (replay.empty()) a.push_back("--lenient");
    a.push_back("--");
    if (!replay.empty()) a.push_back("--replay"), a.push_back(replay);
    a.insert(a.end(), argv + i, argv + argc);
    struct stat st;
    if (int s = runTool("runs", a); s > 1 || stat(prof.c_str(), &st)) return s ? s : 1;
  }
  std::vector<std::string> a = {"--"};
  if (json) a.push_back("--json");
  if (check) a.push_back("--check");
  if (!baseline.empty()) a.push_back("--baseline"), a.push_back(baseline);
  if (!given) a.push_back("--main"), a.push_back(target);
  a.push_back(prof);
  int st = runTool("perf", a);
  if (prof != target && prof != save) unlink(prof.c_str());
  return st;
}
// wika --profile out --passes ... | --evidence f | --ablate f | --causal f | --gpu-ablate m ... file.wika: the runs, by
// std/tools/runs.wika; rest: the arguments each run gets (theirs dropped)
static int profileRuns(const char* mode, const std::string& out, std::vector<std::string> opts, int argc, char** argv, std::set<std::string> drop) {
  std::vector<std::string> a = {"--", mode, "--profile", out};
  a.insert(a.end(), opts.begin(), opts.end());
  a.push_back("--");
  drop.insert({"--profile", "--pass"});
  for (int i = 1; i < argc; i++) {
    if (drop.count(argv[i]) && i + 1 < argc) i++;
    else a.push_back(argv[i]);
  }
  return runTool("runs", a);
}
int fsWatchRun(const char* dir);  // fswatch.cpp
int main(int argc, char** argv) {
  mainArgv = argv;
  if (argc == 3 && std::string_view(argv[1]) == "--watch-files") return fsWatchRun(argv[2]);  // (watchFiles' process)
  onCrash();
  findStd();
  if (argc > 1 && (std::string_view(argv[1]) == "check" || std::string_view(argv[1]) == "refs"))
    return inspectCommand(argc, argv, std::string_view(argv[1]) == "refs");
  if (argc > 1 && std::string(argv[1]) == "explain") return explain(argc > 2 ? argv[2] : nullptr);  // an error code's rule and fix
  if (argc > 1 && std::string(argv[1]) == "perf") return perfCommand(argc, argv);  // bad patterns in hot code (std/tools/perf.wika)
  if (argc > 1 && std::string(argv[1]) == "worker") return workerCommand(argc, argv);
  if (argc > 1 && std::string(argv[1]) == "init") return initCommand(argc, argv);
  if (argc > 1 && std::string(argv[1]) == "profile")  // wika profile diff a.prof b.prof [--json] | import x.cpuprofile -o out.prof (std/tools/profile.wika)
    return runTool("profile", [&] { std::vector<std::string> a = {"--"}; a.insert(a.end(), argv + 2, argv + argc); return a; }());
  if (argc > 1 && std::string(argv[1]) == "bundle") return bundleCommand(argc, argv);
  if (argc > 1 && std::string(argv[1]) == "serve")  // wika serve [port]: the browser's dev server (std/tools/serve.wika)
    return runTool("serve", std::vector<std::string>(argv + 2, argv + argc), true);
  bool watch = false, asmMode = false, testMode = argc > 1 && std::string(argv[1]) == "test";
  bool apiMode = argc > 1 && std::string(argv[1]) == "api", apiCheck = false;
  bool mapMode = argc > 1 && std::string(argv[1]) == "map", mapPub = false, mapJson = false, mapEffects = false;
  std::string mapOnly;
  long mapBudget = 64000;  // tokens: past it, wika map shows less (top-level declarations, files, packages)
  TestRun topts;
  std::vector<std::string> testFiles;
  std::string replayLog, savePatch, runPatch, publishDir, profilePath;
  int profilePassWanted = PASS_COUNTS, profileRepeat = 1;
  std::vector<std::string> profilePassList;  // --passes
  bool record = false;
  static double keepIfSlower = 0;  // a player's session: its log and profile kept only if a frame took this many ms
  const char* usage = "usage: wika [-w | -v | --asm | --isolates n | --seed n | --threads n | --record log | --replay log | --profile out [--pass counts|samples|wall | --time f,g] [--passes p,q --repeat n]] [--warm run.prof] [--keep-if-slower ms] [--ablate f] [--causal f [--speedups 0,25,..]] [--gpu-ablate fragment,quarter] [file.wika]   (no file: REPL)\n"
                      "       wika --save-patch out file.wika   (the program compiled: this binary runs it with wika --patch out)\n"
                      "       wika bundle [-o App.app] file.wika   (a macOS app that runs it without its sources)\n"
                      "       wika --publish dir file.wika   (a patch in dir each time it changes: wika-run dir follows them)\n"
                      "       wika test [--changed] [--json] [--filter text] [--shard i/n] [--cache dir|url] [--timeout s] [--jobs n] [--isolates n] [--seed n] file.wika...\n"
                      "       wika check [--fix] file.wika\n       wika refs file.wika Class.field [--writes]\n       wika init [dir]   (a new package)\n       wika api [--check] file.wika\n       wika map [--pub] [--json] [--effects] [--gpu] [--profile run.prof] [--budget n] file.wika [name...]\n       wika explain [code]\n       wika perf [--json] [--check] [--baseline report.json] [--replay log] file.wika | run.prof\n       wika profile diff a.prof b.prof [--json]\n       wika profile import x.cpuprofile -o out.prof\n"
                      "       wika fmt [--check] [--stdin] [file.wika | dir ...]\n"
                      "       wika serve [port]   (the browser: http://localhost:8000/?file=file.wika)\n"
                      "       wika lsp   (language server over stdio)\n       wika worker build ...   (Cloudflare Workers: node web/worker.mjs)\n";
  if (argc > 1 && std::string_view(argv[1]) == "fmt") return fmtCommand(argc - 2, argv + 2);
  if (argc > 1 && std::string_view(argv[1]) == "lsp") return argc == 2 ? lspCommand() : (fputs(usage, stderr), 2);
  for (int i = 1 + (testMode || apiMode || mapMode); i < argc; i++) {
    std::string a = argv[i];
    if (!testMode && !apiMode && !mapMode && !path.empty()) {  // args(): all that follows the program's file, flags too (a "--" first dropped)
      programArgs.assign(argv + i + (a == "--"), argv + argc);
      break;
    }
    if (mapMode) {
      if (a == "--pub") mapPub = true;
      else if (a == "--json") mapJson = true;
      else if (a == "--effects") mapEffects = true;
      else if (a == "--gpu") gpuFitWanted = true;
      else if (a == "--profile" && i + 1 < argc) {
        if (!mapProfile(argv[++i])) return fprintf(stderr, "wika map: can't read the profile %s\n", argv[i]), 2;
      } else if (a == "--budget" && i + 1 < argc) {  // tokens: 64000, 64k, or 0 (no limit)
        char* end;
        mapBudget = strtol(argv[++i], &end, 10) * (*end == 'k' || *end == 'K' ? 1000 : 1);
        if (end == argv[i] || mapBudget < 0 || (*end && strcmp(end, "k") && strcmp(end, "K"))) return fputs(usage, stderr), 2;
      }
      else if (a[0] == '-') return fputs(usage, stderr), 2;
      else if (path.empty()) path = a;
      else mapOnly += (mapOnly.empty() ? "" : " ") + a;
    } else if (apiMode) {
      if (a == "--check") apiCheck = true;
      else if (a[0] == '-') return fputs(usage, stderr), 2;
      else path = a;
    } else if (a == "--isolates" && i + 1 < argc && atoi(argv[i + 1]) > 0 && !WASM) topts.isolates = atoi(argv[++i]);
    else if (a == "--seed" && i + 1 < argc && strtoull(argv[i + 1], nullptr, 10) > 0) isolateSeed = strtoull(argv[++i], nullptr, 10);
    else if (a == "--threads" && i + 1 < argc && atoi(argv[i + 1]) > 0) isolateThreads = atoi(argv[++i]);
    else if (testMode && a == "--jobs" && i + 1 < argc) {
      if (!(jobOverride = positiveCount(argv[++i]))) return fputs(usage, stderr), 2;
    } else if (testMode && a == "--json") topts.json = true;
    else if (testMode && a == "--filter" && i + 1 < argc) topts.filter = argv[++i];
    else if (testMode && a == "--cache" && i + 1 < argc) cacheOverride = argv[++i];
    else if (testMode && a == "--shard" && i + 1 < argc) {  // --shard 2/4: the second of 4 parts, every 4th test
      if (sscanf(argv[++i], "%d/%d", &topts.shard, &topts.shards) != 2 || topts.shards < 1 || topts.shard < 1 || topts.shard > topts.shards)
        return fprintf(stderr, "wika: --shard takes i/n, 1 <= i <= n (got %s)\n", argv[i]), 2;
    }
    else if (testMode && a == "--changed") topts.changed = true;
    else if (testMode && (a == "--test-top" || a == "--test-bind")) preflight = true, bindOnly = a == "--test-bind";
    else if (testMode && a == "--test-child" && i + 1 < argc && sscanf(argv[i + 1], "%d:%d", &childTest, &childFd) == 2) i++;
    else if (testMode && a == "--timeout" && i + 1 < argc && atof(argv[i + 1]) > 0) topts.timeout = atof(argv[++i]);
    else if (a == "--save-patch" && i + 1 < argc && !testMode && !WASM) savePatch = argv[++i];
    else if (a == "--patch" && i + 1 < argc && !testMode && !WASM) runPatch = argv[++i];
    else if (a == "--publish" && i + 1 < argc && !testMode && !WASM) publishDir = argv[++i];
    else if (a == "--keep-if-slower" && i + 1 < argc && !testMode) keepIfSlower = atof(argv[++i]);
    else if ((a == "--record" || a == "--replay") && i + 1 < argc && !testMode) record = a == "--record", replayLog = argv[++i];
    else if (a == "--profile" && i + 1 < argc && !testMode) profilePath = argv[++i];
    else if (a == "--warm" && i + 1 < argc && !testMode) {  // a profile's functions that went to tier 2 start nearly hot
      if (!seedProfile(argv[++i])) return fprintf(stderr, "wika: can't read the profile %s\n", argv[i]), 2;
    }
    else if (a == "--pass" && i + 1 < argc && !testMode) {  // what --profile measures: counts (exact), samples (time)
      std::string p = argv[++i];
      if (p == "counts") profilePassWanted = PASS_COUNTS;
      else if (p == "samples") profilePassWanted = PASS_SAMPLES;
      else if (p == "wall") profilePassWanted = PASS_WALL;
      else if (p == "time") profilePassWanted = PASS_TIME;
      else return fprintf(stderr, "wika: --pass counts, samples, wall or time, not %s\n", p.c_str()), 2;
    } else if (a == "--evidence" && i + 1 < argc && !testMode) evidenceName = argv[++i];
    else if (a == "--ablate" && i + 1 < argc && !testMode) ablateName = argv[++i];
    else if (a == "--causal" && i + 1 < argc && !testMode) causalName = argv[++i];
    else if (a == "--causal-as" && i + 1 < argc && !testMode) causalSpeedup = atof(argv[++i]);
    else if (a == "--speedups" && i + 1 < argc && !testMode) causalSpeedups = argv[++i];
    else if (a == "--gpu-ablate" && i + 1 < argc && !testMode) gpuAblateModes = argv[++i];
    else if (a == "--gpu-ablate-as" && i + 1 < argc && !testMode) gpuAblateAs = argv[++i], setenv("WIKA_GPU_ABLATE", argv[i], 1);  // a run of runs.wika's gpuAblate (std/gpu reads it)
    else if (a == "--ablate-as" && i + 1 < argc && !testMode) ablateAs = atoi(argv[++i]);
    else if (a == "--ablate-file" && i + 1 < argc && !testMode) ablateFile = argv[++i];
    else if (a == "--evidence-as" && i + 1 < argc && !testMode) evidenceAs = atoi(argv[++i]), evidenceChild = noTier = true;  // (every call of f checked: tier 2 would inline it)
    else if (a == "--time" && i + 1 < argc && !testMode) {  // --pass time: these functions
      profileTime(profileTimeNames = argv[++i]), profilePassWanted = PASS_TIME;
    } else if (a == "--passes" && i + 1 < argc && !testMode) {
      std::stringstream ps(argv[++i]);
      for (std::string p; std::getline(ps, p, ',');)
        if (p == "counts" || p == "samples" || p == "wall" || p == "time") profilePassList.push_back(p);
        else return fprintf(stderr, "wika: --passes takes counts, samples, wall and time, not %s\n", p.c_str()), 2;
    } else if (a == "--repeat" && i + 1 < argc && atoi(argv[i + 1]) > 0 && !testMode) profileRepeat = atoi(argv[++i]);
    else if (a == "-w" && !testMode) watch = verbose = true;
    else if (a == "-v") verbose = true;
    else if (a == "--asm") asmMode = true;
    else if (a[0] == '-') return fputs(usage, stderr), 2;
    else {
      path = a;
      if (testMode) testFiles.push_back(path);
    }
  }
  if (testMode && !isolateSeed) isolateSeed = 1;
  if (testMode) jitReserve(32 << 20);  // (it forks: a smaller JIT region forks faster. Peak in this repo's suite: 3 MB)
  if (!ablateName.empty() && ablateAs < 0) {  // two runs, f's results kept and returned (runs.wika's ablate)
    if (profilePath.empty() || replayLog.empty() || record)
      return fputs("wika: --ablate f runs the program twice: give --profile out and --replay log (only a replay does the same work again)\n", stderr), 2;
    return profileRuns("ablate", profilePath, {"--name", ablateName}, argc, argv, {"--ablate"});
  }
  if (!gpuAblateModes.empty() && gpuAblateAs.empty()) {  // the program as it is, then each mode (runs.wika's gpuAblate)
    if (profilePath.empty() || record) return fputs("wika: --gpu-ablate fragment,quarter runs the program once for each: give --profile out\n", stderr), 2;
    return profileRuns("gpu-ablate", profilePath, {"--modes", gpuAblateModes}, argc, argv, {"--gpu-ablate"});
  }
  if (!causalName.empty() && causalSpeedup < 0) {  // a run for each speedup (runs.wika's causal)
    if (profilePath.empty() || record) return fputs("wika: --causal f runs the program once for each speedup: give --profile out\n", stderr), 2;
    return profileRuns("causal", profilePath, {"--name", causalName, "--speedups", causalSpeedups}, argc, argv, {"--causal", "--speedups"});
  }
  if (ablateAs >= 0) {  // a run of runs.wika's ablate: keep f's results, or return them
    static std::string kept = ablateFile;
    if (ablateAs == 0) atexit([] { std::ofstream(kept, std::ios::binary) << ablateDump(); });
    else if (std::string s; !readFile(kept, s) || !ablateLoad(s)) return fprintf(stderr, "wika --ablate: can't read %s's kept results\n", ablateName.c_str()), 2;
  }
  if (!evidenceName.empty() && !evidenceChild) {  // two runs, f's results and f32's (runs.wika's evidence)
    if (profilePath.empty() || replayLog.empty() || record)
      return fputs("wika: --evidence f runs the program twice: give --profile out and --replay log (only a replay does the same work again)\n", stderr), 2;
    return profileRuns("evidence", profilePath, {"--name", evidenceName}, argc, argv, {"--evidence"});
  }
  if (!profilePassList.empty()) {  // several passes, each a run of its own (runs.wika's passes)
    if (std::count(profilePassList.begin(), profilePassList.end(), "time") && profileTimeNames.empty())
      return fputs("wika: --passes ...,time times the functions --time f,g names\n", stderr), 2;
    if (profilePath.empty() || replayLog.empty() || record)
      return fputs("wika: --passes runs the program once per pass: give --profile out and --replay log (only a replay does the same work again)\n", stderr), 2;
    std::string list;
    for (auto& p : profilePassList) list += (list.empty() ? "" : ",") + p;
    return profileRuns("passes", profilePath, {"--passes", list, "--repeat", std::to_string(profileRepeat), "--time", profileTimeNames}, argc, argv,
                       {"--passes", "--repeat", "--time"});
  }
  if (testFiles.size() > 1) {
    int result = 0;
    for (auto& file : testFiles) {
      fflush(nullptr);
      pid_t child = fork();
      if (child < 0) return perror("wika test: fork"), 2;
      if (!child) {
        path = file;
        rtInit();
        int status = runTests(topts);
        fflush(nullptr);
        _exit(status);
      }
      int status;
      while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return perror("wika test: waitpid"), 2;
      result = std::max(result, WIFEXITED(status) ? WEXITSTATUS(status) : 2);
    }
    return result;
  }
  if (!publishDir.empty()) {
    if (path.empty() || watch || asmMode || topts.isolates || !replayLog.empty() || !savePatch.empty() || !runPatch.empty())
      return fputs("wika: --publish dir file.wika (alone)\n", stderr), 2;
    return publish(publishDir, argv);
  }
  // --save-patch out: compile the program into a patch, which --patch runs without its sources (this binary only)
  if ((!savePatch.empty() || !runPatch.empty()) && (watch || asmMode || topts.isolates || !replayLog.empty() || (savePatch.empty() ? !path.empty() : path.empty() || !runPatch.empty())))
    return fputs("wika: --save-patch out file.wika, or --patch file (no -w, --asm, --isolates, --record or --replay)\n", stderr), 2;
  if (!savePatch.empty() || !runPatch.empty()) {
    if (!runPatch.empty()) return patchRun(runPatch, argv);
    patchLayout(), rtInit(), patchBegin();
    watched = {path};
    Compiled c = load(false);
    if (!c.chunk) return 1;
    if (!patchSave(savePatch, c)) return fprintf(stderr, "wika: cannot write %s\n", savePatch.c_str()), 1;
    return 0;
  }
  if (watch) isolateSeed = 0;  // -w: a reload stops pool isolates at their polls (seeded ones share the main thread)  // a test's isolates interleave the same way every run
  rtInit();
  if ((testMode || apiMode || mapMode) && path.empty()) return fputs(usage, stderr), 2;
  if (mapMode) return mapCommand(mapPub, mapJson, mapEffects, mapBudget, mapOnly);
  if (testMode) return runTests(topts);
  if (apiMode) return apiCommand(apiCheck);
  if (path.empty()) return repl();
  if (!replayLog.empty() && (watch || topts.isolates)) return fputs("wika: --record and --replay run one isolate, without -w\n", stderr), 2;
  if (keepIfSlower > 0 && (profilePath.empty() || !record))
    return fputs("wika: --keep-if-slower ms keeps a session's --record log and --profile only if a frame was that slow: give both\n", stderr), 2;
  if (!replayLog.empty() && !replayStart(replayLog.c_str(), record)) return 2;
  if (profilePassWanted == PASS_TIME && !profileWants("") && profilePath.empty()) return fputs("wika: --time f,g times those functions for --profile out\n", stderr), 2;
  if (!profilePath.empty()) {  // exact counts per function (profile.cpp), written as the program exits, however it exits
    static std::string out = profilePath;
    if (!std::ofstream(out)) return fprintf(stderr, "wika: cannot write %s\n", out.c_str()), 2;
    profileStart(profilePassWanted, 0);
    atexit([] {
      if (keepIfSlower > 0 && profileSlowestFrame() < keepIfSlower) return recordDrop(), (void)remove(out.c_str());
      std::ofstream(out) << profileReport();
    });
  }
  if (asmMode) return dumpAsm();
  watched = {path};
  watchTests = watch;
  Compiled c = load(false);
  if (topts.isolates && !watch) return c.chunk ? startIsolates(c, topts.isolates) : 1;
  if (watch) {  // started after the first load, so the baseline covers every imported file
    // The watcher only raises a flag; the main thread recompiles at its next safepoint.
    pollHook = hotReload, mainVM = vm;
    pthread_t th;
    pthread_create(&th, nullptr, [](void*) -> void* {
      for (long long t = stamp(), n;; usleep(100000))
        if ((n = stamp()) != t) usleep(30000), t = stamp(), __atomic_store_n(&fileChanged, 1, __ATOMIC_RELAXED),
                                    __atomic_fetch_or(&mainVM->poll, 1u, __ATOMIC_RELEASE), isolateNudge();
    }, nullptr);
    pthread_detach(th);
    pthread_create(&th, nullptr, [](void*) -> void* {  // a REPL into the running program: lines run at the next safepoint
      char* line = nullptr;
      size_t cap = 0;
      for (ssize_t n; (n = getline(&line, &cap, stdin)) > 0; __atomic_fetch_or(&mainVM->poll, 1u, __ATOMIC_RELEASE), isolateNudge())
        pthread_mutex_lock(&watchMu), inbox.emplace_back(line, n), pthread_mutex_unlock(&watchMu);
      return nullptr;
    }, nullptr);
    pthread_detach(th);
  }
  bool loaded = c.chunk;
  int st = loaded ? start(c) : 1;
  while (st && watch) {  // after an error: wait for a fix, patch it in, rerun main()
    fputs("[wika] waiting for changes...\n", stderr);
    waitChange();
    if ((c = load(loaded)).chunk) loaded = true, st = start(c);
  }
  fflush(stdout);
  return st ? 1 : 0;
}
