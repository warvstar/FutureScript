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
#include <mach-o/dyld.h>
#include <fcntl.h>
#include <spawn.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
extern char** environ;
int lspCommand();

// The standard library: $FUT_STD, else std/ beside the directory holding this binary (build/fut -> std/).
static void findStd() {
  if (const char* e = getenv("FUT_STD"); e && *e) return void(stdRoot = canonicalPath(e));
  char b[4096];
  uint32_t n = sizeof b;
  if (_NSGetExecutablePath(b, &n)) return;
  char real[PATH_MAX];
  if (!realpath(b, real)) return;
  std::string d = real;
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
    if (reload) fprintf(stderr, "[fut] %s (%.2f ms, %zu KB code)\n", c.log.c_str(), (now() - t0) * 1e3, jitLive() >> 10);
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
  jitRetire((u32*)c.chunk), inMain = true;
  for (Global* m; !st && (m = fnNamed(S_main)) && (st = run(m->stub)) == 2; st = 0) fputs("[fut] main() changed: restarting it\n", stderr);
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
  jitRetire((u32*)c.chunk);
  fwrite(jobs[0].out.data(), 1, jobs[0].out.size(), stdout), fflush(stdout);
  if (jobs[0].st) fprintf(stderr, "runtime error: %s", jobs[0].err.c_str());
  if (std::string d = differs(jobs); !d.empty()) return fprintf(stderr, "[fut] %s\n", d.c_str()), 1;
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
    run(c.chunk), jitRetire((u32*)c.chunk);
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
  jitRetire((u32*)c.chunk);
  if (st || !failed.empty()) {
    if (!failed.empty()) fprintf(stderr, "[fut] reload failed in %s\n", failed.c_str());
    rollbackReload(c.newVars);  // aborts the transaction, reverts the code, says how it went
    if (stopped) isolatesSync(), isolatesVerdict(false);
    return;
  }
  txnCommit();
  if (stopped) isolatesVerdict(true);
  if (c.mainChanged && inMain) c = {}, longjmp(*errJmp, 2);  // unwind and rerun main()
}
static long long stamp() {
  pthread_mutex_lock(&watchMu);
  long long s = 0;
  for (auto& f : watched) {
    struct stat st;
    if (!stat(f.c_str(), &st)) s = s * 31 + st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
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
struct TestSettings {
  int jobs = 1;
  bool deferred = false;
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
  if (pkg && readFile(pkg->dir + "/fut.test", config)) {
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
      }
      compileFail(pkg->dir + "/fut.test:" + std::to_string(n) + ": error: expected jobs auto, jobs <positive count>, or native-libraries on-call", false);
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
    uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n)) exe[0] = 0;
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
    return fputs("fut test: cannot start the native test process\n", stderr), 2;
  int st;
  while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return 2;
  if (!WIFEXITED(st)) return fputs("fut test: native initialization crashed\n", stderr), 2;
  return WEXITSTATUS(st);
}
struct TestProcess {
  size_t index;
  pid_t pid;
  int fd;
  double deadline;
};
struct TestResult {
  std::string report, error;
  bool done = false;
};
// Only the parent launches jobs. A forked test inherits the compiled program and top level as before.
static void runProcesses(const std::vector<TestCase>& tests, int limit, const TestRun& opts, bool fresh, void* nativeTop) {
  std::vector<TestProcess> active;
  std::vector<TestResult> results(tests.size());
  size_t next = 0, printed = 0;
  fflush(nullptr);
  while (printed < tests.size()) {
    while (next < tests.size() && active.size() < (size_t)limit) {
      size_t i = next++;
      const auto& t = tests[i];
      auto& result = results[i];
      result.done = true;
      if (!t.pending.empty() || t.name.find(opts.filter) == std::string::npos || traceCached(t)) continue;
      int p[2];
      if (pipe(p)) { result.error = "cannot create a pipe for the test process\n"; continue; }
      // Siblings have no write ends to each other's report pipes. Exec closes inherited read ends.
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
      } else pid = fork();
      if (pid < 0) { close(p[0]), close(p[1]); result.error = "cannot start the test process\n"; continue; }
      if (!pid) {
        close(p[0]);
        for (auto& sibling : active) close(sibling.fd);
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
      active.push_back({i, pid, p[0], now() + opts.timeout});
    }
    // Reports, pending tests and cache updates remain in declaration order, whatever order the children finish.
    while (printed < next && results[printed].done) {
      auto& r = results[printed];
      auto& t = tests[printed++];
      if (!testStart(t)) continue;
      if (!r.error.empty()) testFinish(t, true, r.error);
      else testRecord(r.report[0], r.report.substr(1));
      r = {};
    }
    if (active.empty()) continue;
    std::vector<pollfd> fds;
    double deadline = active[0].deadline;
    for (auto& j : active) {
      fds.push_back({j.fd, POLLIN, 0});
      deadline = std::min(deadline, j.deadline);
    }
    int ready = poll(fds.data(), fds.size(), (int)(std::max(0., deadline - now()) * 1000) + 1);
    if (ready < 0 && errno == EINTR) continue;
    for (size_t i = active.size(); i-- > 0;) {
      auto& j = active[i];
      auto& r = results[j.index];
      bool timeout = now() >= j.deadline;
      if (timeout) kill(j.pid, SIGKILL);
      else if (fds[i].revents) {
        char buf[8192];
        ssize_t n = read(j.fd, buf, sizeof buf);
        if (n > 0) { r.report.append(buf, n); continue; }
        if (n < 0 && errno == EINTR) continue;
      } else continue;
      close(j.fd);
      int st = 0;
      while (waitpid(j.pid, &st, 0) < 0 && errno == EINTR) {}
      char why[128] = {};
      if (timeout) snprintf(why, sizeof why, "timed out after %g s\n", opts.timeout);
      else if (WIFSIGNALED(st)) snprintf(why, sizeof why, "the test process crashed: %s\n", strsignal(WTERMSIG(st)));
      else if (r.report.empty() || WEXITSTATUS(st)) snprintf(why, sizeof why, "the test process exited (status %d) without a report\n", WEXITSTATUS(st));
      r.error = why, r.done = true;
      active.erase(active.begin() + i);
    }
  }
}
// fut test: the top level runs once, then each `test` block in order (main() is not called), each in its own process.
static int runTests(const TestRun& o) {
  testsBegin(o);
  // Keep native libraries and their constructors out of the forking process. A fresh exec validates
  // every binding and runs the real top level; a test that touches the host execs before doing so.
  TestSettings settings;
  Compiled c;
  try {
    if (childTest < 0 && !preflight && !o.isolates) settings = testSettings();
    deferTestLibraries = settings.deferred;
    c = compile(path, false, false, nullptr, true);
  } catch (std::exception& e) { return reportCompileError(e.what()), 2; }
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
    jitRetire((u32*)c.chunk);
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
  runProcesses(c.tests, settings.jobs, o, fresh, hasTestLibraries ? c.chunk : nullptr);
  jitRetire((u32*)c.chunk);
  errSink = nullptr;
  return api(testsEnd());
}
// fut api [--check] file.fut: write (or with --check, just report) the .api file of each file it compiles
static int apiCommand(bool check) {
  Compiled c;
  try {
    c = compile(path, false, false);
  } catch (std::exception& e) { return fflush(stdout), fprintf(stderr, "%s\n", e.what()), 2; }
  if (check) return reportInterfaces(checkInterfaces(c), false, path) ? 1 : 0;
  return writeInterfaces(c, path) < 0 ? 1 : 0;  // a breaking change without a version bump is held back
}
// fut init [dir]: a new package in dir (default: here), named after it: fut.pkg, <name>.fut with a pub function, main
// and a test, its .api, and .fut-cache/ in .gitignore. Nothing is overwritten: if a file it would write exists, it
// writes none. (.gitignore is appended to.)
static int initCommand(int argc, char** argv) {
  if (argc > 3 || (argc == 3 && argv[2][0] == '-')) return fputs("usage: fut init [dir]\n", stderr), 2;
  std::string dir = argc == 3 ? argv[2] : ".";
  while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
  for (size_t i = 1; i <= dir.size(); i++)  // make dir and its parents
    if ((i == dir.size() || dir[i] == '/') && mkdir(dir.substr(0, i).c_str(), 0755) && errno != EEXIST)
      return fprintf(stderr, "fut init: could not make %s: %s\n", dir.substr(0, i).c_str(), strerror(errno)), 1;
  std::string abs = canonicalPath(dir), name = abs.substr(abs.rfind('/') + 1);
  for (char& c : name) if (!isalnum((unsigned char)c) && c != '_') c = '_';  // my-app -> my_app: a name is an identifier
  if (name.empty() || isdigit((unsigned char)name[0])) name = "_" + name;
  std::string at = dir == "." ? "" : dir + "/", root = at + name + ".fut";
  for (std::string f : {at + "fut.pkg", root, at + name + ".api"})
    if (struct stat st; !stat(f.c_str(), &st)) return fprintf(stderr, "fut init: %s already exists, so nothing was written\n", f.c_str()), 1;
  std::string pkg = "name " + name + "\nversion 0.1.0\n";
  std::string src = "// " + name + ": `fut " + name + ".fut` runs main, `fut -w " + name + ".fut` reloads it on save, `fut test " + name +
                    ".fut` runs the tests.\n// pub names are the package's interface, kept in " + name + ".api: `fut api " + name +
                    ".fut` updates it when they change.\n\n"
                    "pub fn greet(who: str): str { return \"hello, {who}\" }\n\n"
                    "fn main() {\n  print(greet(\"world\"))\n}\n\n"
                    "test \"greet\" {\n  expect greet(\"fut\") == \"hello, fut\"\n}\n";
  if (!saveFile(at + "fut.pkg", &pkg) || !saveFile(root, &src)) return fprintf(stderr, "fut init: could not write in %s: %s\n", abs.c_str(), strerror(errno)), 1;
  printf("created %sfut.pkg\ncreated %s\n", at.c_str(), root.c_str());
  std::string ignore, gi = at + ".gitignore";
  bool had = readFile(gi, ignore);
  if (ignore.find(".fut-cache") == std::string::npos) {  // `fut test --changed` keeps its cache there
    ignore += (ignore.empty() || ignore.back() == '\n' ? "" : "\n") + std::string(".fut-cache/\n");
    if (saveFile(gi, &ignore)) printf("%s %s\n", had ? "added .fut-cache/ to" : "created", gi.c_str());
  }
  path = root;
  rtInit();
  try {
    for (auto& is : checkInterfaces(compile(path, false, false)))
      if (saveFile(is.api, &is.want)) printf("created %s%s\n", at.c_str(), is.api.substr(is.api.rfind('/') + 1).c_str());
  } catch (std::exception& e) { return fprintf(stderr, "%s\n", e.what()), 1; }
  printf("\n%s  fut %s.fut         run it\n  fut test %s.fut    test it\n", dir == "." ? "" : ("  cd " + dir + "\n").c_str(), name.c_str(), name.c_str());
  return 0;
}

// fut map [--pub] [--json] [--effects] [--gpu] [--profile run.prof] [--budget n] file.fut [name...]: the packages, files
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
    std::string note = "it doesn't compile (fut check " + path + " lists why), so this map is read from the source alone: it may miss files a broken import names" +
                       (effects ? ", and --effects needs a program that compiles" : "");
    if (json) fprintf(stderr, "fut map: %s\n", note.c_str());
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
  std::string listing = ".text\n", tmp = "/tmp/fut-asm-" + std::to_string(getpid());
  asmListing = &listing;
  Compiled c = load(false);
  asmListing = nullptr;
  if (!c.chunk) return 1;
  FILE* f = fopen((tmp + ".s").c_str(), "w");
  fputs(listing.c_str(), f), fclose(f);
  std::string cmd = "clang -c -arch arm64 " + tmp + ".s -o " + tmp + ".o && otool -tV " + tmp + ".o | tail -n +2; rm -f " + tmp + ".s " + tmp + ".o";
  return system(cmd.c_str()) ? 1 : 0;
}

// fut worker ...: Cloudflare Worker bundles, made by web/worker.mjs (Node) next to this binary's build/ directory
static int workerCommand(int argc, char** argv) {
  char exe[4096], real[4096];
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n) || !realpath(exe, real)) return fputs("fut worker: cannot find the fut binary\n", stderr), 2;
  std::string script = real;
  for (int up = 0; up < 2; up++) script = script.substr(0, script.rfind('/'));  // build/fut -> the repository
  script += "/web/worker.mjs";
  std::vector<char*> av{(char*)"node", script.data()};
  for (int i = 2; i < argc; i++) av.push_back(argv[i]);
  av.push_back(nullptr);
  execvp("node", av.data());
  return fprintf(stderr, "fut worker: cannot run node (%s): it runs %s\n", strerror(errno), script.c_str()), 2;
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

// fut --publish dir file.fut: compile the program into a chain of patches in dir, which fut-run dir (or fut --patch
// dir, or an app's fut-run) follows (patch.cpp): dir/chain, a new id each time this starts, then 0.patch, and another
// patch each time the program's files change (a failed compile's too: it changes state; the client runs nothing of
// it). Each lands whole (written beside, then renamed). If the first compile fails, this starts again, from nothing,
// once the files change: a chain starts from a program that compiled.
static int publish(const std::string& dir, char** argv) {
  namespace fs = std::filesystem;
  char self[PATH_MAX], exe[4096];
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n) || !realpath(exe, self)) return fputs("fut --publish: where is this binary?\n", stderr), 1;
  patchLayout(), rtInit(), patchBegin();
  watched = {path};
  auto changed = [] { for (long long t = stamp(); stamp() == t;) usleep(100000); usleep(30000); };
  Compiled c = load(false);
  if (!c.chunk) return fputs("[fut] waiting for changes...\n", stderr), changed(), execv(self, argv), perror("fut: execv"), 1;
  std::error_code ec;
  fs::create_directories(dir, ec);
  for (auto& e : fs::directory_iterator(dir, ec)) if (e.path().extension() == ".patch") fs::remove(e.path(), ec);
  auto land = [&](const std::string& name, const std::string& text) {  // whole, or not at all
    std::string at = dir + "/" + name, tmp = at + ".part";
    if (!saveFile(tmp, &text) || rename(tmp.c_str(), at.c_str())) fprintf(stderr, "fut --publish: cannot write %s\n", at.c_str()), exit(1);
  };
  uint8_t r[12];
  arc4random_buf(r, sizeof r);
  std::string id;
  for (uint8_t b : r) id += "0123456789abcdef"[b >> 4], id += "0123456789abcdef"[b & 15];
  land("chain", id);
  for (int k = 0;; k++) {
    std::string tmp = dir + "/" + std::to_string(k) + ".patch.part", text;
    if (!patchSave(tmp, c) || !readFile(tmp, text)) return fprintf(stderr, "fut --publish: cannot write %s\n", tmp.c_str()), 1;
    land(std::to_string(k) + ".patch", text);
    fprintf(stderr, "[fut] %s/%d.patch (%zu KB)%s\n", dir.c_str(), k, text.size() >> 10, c.chunk ? "" : ": a failed compile's state");
    changed();
    c = load(true);
  }
}

// fut bundle [-o App.app] file.fut: a macOS app that runs the program without its sources. Contents/MacOS has
// build/fut-run (as the app's name) and the libraries the program's externs use, each with its companions beside it
// (name_*.dylib, which a library may load itself: libfutgpu.dylib's libfutgpu_dawn.dylib); Contents/Resources has
// the program, compiled (app.patch: see patch.cpp). System libraries, and those the binary loads itself, stay out.
std::vector<std::string> patchLibraries();  // patch.cpp
static int bundleCommand(int argc, char** argv) {
  namespace fs = std::filesystem;
  std::string out;
  for (int i = 2; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-o" && i + 1 < argc) out = argv[++i];
    else if (a[0] == '-' || !path.empty()) return fputs("usage: fut bundle [-o App.app] file.fut\n", stderr), 2;
    else path = a;
  }
  if (path.empty()) return fputs("usage: fut bundle [-o App.app] file.fut\n", stderr), 2;
  char self[PATH_MAX], exe[4096];
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n) || !realpath(exe, self)) return fputs("fut bundle: where is this binary?\n", stderr), 1;
  fs::path me = self, runner = me.parent_path() / ("fut-run" + me.filename().string().substr(3));  // (fut-debug: fut-run-debug)
  if (!fs::exists(runner)) return fprintf(stderr, "fut bundle: no %s (python3 build.py builds it)\n", runner.c_str()), 1;
  std::string name = fs::path(path).stem().string();
  fs::path app = out.empty() ? fs::path(name + ".app") : fs::path(out);
  if (fs::exists(app) && !fs::exists(app / "Contents" / "Info.plist")) return fprintf(stderr, "fut bundle: %s exists and is no app\n", app.c_str()), 1;
  patchLayout(), rtInit(), patchBegin();
  watched = {path};
  Compiled c = load(false);
  if (!c.chunk) return 1;
  fs::path bin = app / "Contents" / "MacOS", res = app / "Contents" / "Resources";
  std::error_code ec;
  fs::create_directories(bin, ec), fs::create_directories(res, ec);
  if (ec) return fprintf(stderr, "fut bundle: %s: %s\n", app.c_str(), ec.message().c_str()), 1;
  if (!patchSave(res / "app.patch", c)) return fprintf(stderr, "fut bundle: cannot write %s\n", (res / "app.patch").c_str()), 1;
  auto copy = [&](const fs::path& from, const fs::path& to) {
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::permissions(to, fs::status(from).permissions(), ec);
    if (ec) fprintf(stderr, "fut bundle: %s: %s\n", from.c_str(), ec.message().c_str());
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
                      "<plist version=\"1.0\"><dict>\n  <key>CFBundleExecutable</key><string>" + name + "</string>\n  <key>CFBundleIdentifier</key><string>dev.fut." + id +
                      "</string>\n  <key>CFBundleName</key><string>" + name + "</string>\n  <key>CFBundlePackageType</key><string>APPL</string>\n"
                      "  <key>CFBundleShortVersionString</key><string>1.0</string>\n  <key>NSHighResolutionCapable</key><true/>\n</dict></plist>\n";
  if (!saveFile(app / "Contents" / "Info.plist", &plist)) return fprintf(stderr, "fut bundle: cannot write Info.plist\n"), 1;
  printf("%s: %s, its patch (%ju KB)%s\n", app.c_str(), name.c_str(), (uintmax_t)fs::file_size(res / "app.patch") >> 10, libs.empty() ? "" : " and its libraries:");
  for (auto& l : libs) printf("  %s\n", fs::path(l).filename().c_str());
  return 0;
}

// Both commands analyze the entry and its imports without executing the program.
static int inspectCommand(int argc, char** argv, bool refs) {
  bool writes = false;
  std::vector<std::string> args;
  for (int i = 2; i < argc; i++) {
    if (refs && std::string_view(argv[i]) == "--writes") writes = true;
    else if (argv[i][0] != '-') args.emplace_back(argv[i]);
    else return fprintf(stderr, "unknown option: %s\n", argv[i]), 2;
  }
  if (args.size() != (refs ? 2u : 1u))
    return fputs(refs ? "usage: fut refs file.fut Class.field [--writes]\n" : "usage: fut check file.fut\n", stderr), 2;
  rtInit();
  CompileCheck::Buffers buffers;
  CompileCheck check{buffers};
  check.referenceQuery = refs;
  auto diagnostics = compileDiagnostics(args[0], check);
  bool failed = false;
  for (const auto& d : diagnostics) {
    if (refs && d.severity > 1) continue;
    fprintf(stderr, "%s:%d:%d: %s: %s [%s]\n", d.file.c_str(), d.line, d.column, d.severity == 1 ? "error" : d.severity == 2 ? "warning" : "note", d.message.c_str(), d.code.c_str());
    failed |= d.severity == 1;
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


// fut --replay log --profile out --passes counts,samples,wall [--repeat n] file.fut: one run per pass (samples: n
// runs, summed), each from the same replay log, so each measures the same work with one instrument and none
// measures another's overhead. Their reports go to out, one after another; they must end in the same state (a
// profiler that changed the run would show here), else the exit status is 1.
namespace {
using Flat = std::vector<std::pair<std::string, std::string>>;  // a flat JSON object: key, raw value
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
// n sample reports as one: the counts summed, by function, line and stack (frames: the first run's)
std::string mergeSamples(const std::vector<std::string>& reports) {
  Flat head;
  std::vector<std::string> order;
  std::map<std::string, Flat> recs;
  std::string frames;
  static const std::set<std::string> sums = {"samples", "outside", "compile", "gc", "dropped", "self", "native", "total", "n", "seconds"};
  for (size_t r = 0; r < reports.size(); r++) {
    std::istringstream in(reports[r]);
    for (std::string l; std::getline(in, l);) {
      Flat f = flatJson(l);
      std::string t = field(f, "type");
      if (t == "\"frames\"" || t == "\"frame\"") { if (!r) frames += l + "\n"; continue; }
      std::string key = t == "\"profile\"" ? "" : t + field(f, "file") + field(f, "name") + field(f, "line") + field(f, "stack");
      Flat& into = t == "\"profile\"" ? head : recs[key];
      if (into.empty()) { into = f; if (t != "\"profile\"") order.push_back(key); continue; }
      for (auto& [k, v] : into)
        if (sums.count(k)) {
          double a = atof(v.c_str()) + atof(field(f, k).c_str());
          char b[64];
          snprintf(b, sizeof b, k == "seconds" ? "%.6f" : "%.0f", a);
          v = b;
        }
    }
  }
  head.push_back({"runs", std::to_string(reports.size())});
  std::string o = unflat(head) + "\n";
  for (auto& k : order) o += unflat(recs[k]) + "\n";
  return o + frames;
}
}  // namespace
static std::string profileTimeNames;  // --time f,g (the time pass of --passes)
static bool evidenceChild;            // --evidence-as: a run of evidenceRuns's
// this binary run with args, its profile (written to out + ".pass") read back; quiet: its output thrown away
static int profileChild(const std::vector<std::string>& args, const std::string& out, bool quiet, std::string& text, const char* what) {
  char exe[PATH_MAX];
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n)) return fprintf(stderr, "%s: where is this binary?\n", what), 2;
  std::string tmp = out + ".pass";
  std::vector<std::string> a = {exe, "--profile", tmp};
  a.insert(a.end(), args.begin(), args.end());
  std::vector<char*> av;
  for (auto& x : a) av.push_back(x.data());
  av.push_back(nullptr);
  pid_t pid;
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  if (quiet) posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  int e = posix_spawn(&pid, exe, &fa, nullptr, av.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  if (e) return errno = e, perror(what), 2;
  int st;
  while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return perror(what), 2;
  std::ifstream in(tmp);
  text.assign((std::istreambuf_iterator<char>(in)), {});
  unlink(tmp.c_str());
  if (text.empty()) return fprintf(stderr, "%s: a run wrote no profile (exit status %d)\n", what, WIFEXITED(st) ? WEXITSTATUS(st) : -1), 1;
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
// fut --replay log --profile out --evidence f file.fut: two runs of the replay, f's own results returned in one (each
// call's f32 translation's beside it: the evidence record) and the f32 ones in the other; out gets the first's report,
// then {"type":"parted","frame": the first frame whose end state differs between them, or -1}
static int evidenceRuns(const std::string& out, const std::vector<std::string>& rest) {
  std::string reports[2];
  bool left = false;  // the f32 run left the recording (it asked for other input than the recording has)
  for (int k = 0; k < 2; k++) {
    std::vector<std::string> a = {"--pass", "wall", "--evidence", evidenceName, "--evidence-as", std::to_string(k)};
    a.insert(a.end(), rest.begin(), rest.end());
    int st = profileChild(a, out, k > 0, reports[k], "fut --evidence");
    if (st && (!k || reports[k].empty())) return fprintf(stderr, "fut --evidence: the run with %s's %s results failed\n", evidenceName.c_str(), k ? "f32" : "own"), st;
    left = k && st;
  }
  std::vector<std::string> states[2];
  std::string ends[2], evidence32;
  for (int k = 0; k < 2; k++) {
    std::istringstream in(reports[k]);
    for (std::string l; std::getline(in, l);) {
      Flat f = flatJson(l);
      std::string t = field(f, "type");
      if (t == "\"frame\"") states[k].push_back(field(f, "state"));
      else if (t == "\"profile\"") ends[k] = field(f, "state");
      else if (t == "\"evidence\"" && k) evidence32 = l;
    }
  }
  long parted = -1;
  for (size_t i = 0; i < std::min(states[0].size(), states[1].size()) && parted < 0; i++) if (states[0][i] != states[1][i]) parted = (long)i;
  if (parted < 0 && states[0].size() != states[1].size()) parted = (long)std::min(states[0].size(), states[1].size());
  std::string o = reports[0] + "{\"type\":\"parted\",\"name\":\"" + evidenceName + "\",\"frame\":" + std::to_string(parted) + ",\"frames\":" + std::to_string(states[0].size()) +
                  ",\"sameEnd\":" + (ends[0] == ends[1] && !left ? "true" : "false") + (left ? ",\"leftRecording\":true" : "") + "}\n";
  if (!(std::ofstream(out) << o)) return fprintf(stderr, "fut: cannot write %s\n", out.c_str()), 2;
  return 0;
}
// fut --replay log --profile out --ablate f file.fut: two runs of the replay, one keeping f's results and one returning
// them in place of running f; out gets the first's report, then {"type":"ablation"}: what f's work cost, as wall time
// and frames, and whether the second run ended in the same state (f is pure: nothing but its result matters)
static std::string ablateFile;  // --ablate-file: where the first run keeps f's results for the second
static int ablateRuns(const std::string& out, const std::vector<std::string>& rest) {
  // reports[0]: the program as it is; then a run keeping f's results (f in tier 1, so not timed); reports[1]: returning them
  std::string reports[2], keeping, kept = out + ".kept";
  for (int k = -1; k < 2; k++) {
    std::vector<std::string> a = {"--pass", "wall"};
    if (k >= 0) a.insert(a.end(), {"--ablate", ablateName, "--ablate-as", std::to_string(k), "--ablate-file", kept});
    a.insert(a.end(), rest.begin(), rest.end());
    int st = profileChild(a, out, k >= 0, k == 0 ? keeping : reports[k < 0 ? 0 : 1], "fut --ablate");
    if (st && k == 1)
      return unlink(kept.c_str()), fprintf(stderr, "fut --ablate: the run returning %s's results failed: if it left the recording, %s does more than return its result (it isn't pure), and can't be ablated\n", ablateName.c_str(), ablateName.c_str()), st;
    if (st) return unlink(kept.c_str()), fprintf(stderr, "fut --ablate: the run %s failed\n", k < 0 ? "as it is" : "keeping f's results"), st;
  }
  unlink(kept.c_str());
  reports[0] += keeping.substr(keeping.find("{\"type\":\"ablated\""));  // (its calls)
  double secs[2] = {}, p50[2] = {}, mx[2] = {};
  std::string end[2];
  uint64_t calls = 0;
  for (int k = 0; k < 2; k++) {
    std::istringstream in(reports[k]);
    for (std::string l; std::getline(in, l);) {
      Flat f = flatJson(l);
      std::string t = field(f, "type");
      if (t == "\"profile\"") secs[k] = atof(field(f, "seconds").c_str()), end[k] = field(f, "state");
      else if (t == "\"frames\"") {
        Flat ms = flatJson(field(f, "ms"));
        p50[k] = atof(field(ms, "p50").c_str()), mx[k] = atof(field(ms, "max").c_str());
      }
      else if (t == "\"ablated\"" && !k && !calls) calls = strtoull(field(f, "calls").c_str(), nullptr, 10);
    }
  }
  char b[512];
  snprintf(b, sizeof b, "{\"type\":\"ablation\",\"name\":\"%s\",\"calls\":%llu,\"seconds\":[%.6f,%.6f],\"saved\":%.6f,\"share\":%.4f,\"frameP50\":[%.3f,%.3f],\"frameMax\":[%.3f,%.3f],\"sameEnd\":%s}\n",
           ablateName.c_str(), (unsigned long long)calls, secs[0], secs[1], secs[0] - secs[1], secs[0] > 0 ? (secs[0] - secs[1]) / secs[0] : 0, p50[0], p50[1], mx[0], mx[1],
           end[0] == end[1] ? "true" : "false");
  if (!(std::ofstream(out) << reports[0] + b)) return fprintf(stderr, "fut: cannot write %s\n", out.c_str()), 2;
  return 0;
}
// fut --profile out --causal f [--speedups 0,25,50,75,100] file.fut: a run for each speedup s, f's calls each making
// every other isolate wait s% of the call's time (Coz's virtual speedup); out gets the first run's report, then a
// {"type":"causal"} record for each: its frames per second of virtual time, and the gain over s = 0
static std::string causalSpeedups = "0,25,50,75,100";
static int causalRuns(const std::string& out, const std::vector<std::string>& rest) {
  std::vector<double> ss;
  for (size_t i = 0; i < causalSpeedups.size();) {
    size_t j = causalSpeedups.find(',', i);
    if (j == std::string::npos) j = causalSpeedups.size();
    double s = atof(causalSpeedups.substr(i, j - i).c_str());
    if (s < 0 || s > 100) return fputs("fut --speedups: each is a percent, 0 to 100\n", stderr), 2;
    ss.push_back(s / 100), i = j + 1;
  }
  if (ss.empty() || ss[0] != 0) ss.insert(ss.begin(), 0);  // (the baseline: f timed, nothing delayed)
  std::string first, recs;
  double fps0 = 0;
  for (double s : ss) {
    std::vector<std::string> a = {"--pass", "wall", "--causal", causalName, "--causal-as", std::to_string(s)};
    a.insert(a.end(), rest.begin(), rest.end());
    std::string text;
    if (int st = profileChild(a, out, true, text, "fut --causal")) return fprintf(stderr, "fut --causal: the run at %g%% failed\n", s * 100), st;
    double secs = 0, owed = 0;
    uint64_t frames = 0, calls = 0;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
      Flat f = flatJson(l);
      std::string t = field(f, "type");
      if (t == "\"profile\"") secs = atof(field(f, "seconds").c_str());
      else if (t == "\"frames\"") frames = strtoull(field(f, "n").c_str(), nullptr, 10);
      else if (t == "\"causal\"") owed = atof(field(f, "owed").c_str()), calls = strtoull(field(f, "calls").c_str(), nullptr, 10);
    }
    if (first.empty()) first = text.substr(0, text.find("{\"type\":\"causal\""));
    if (!frames) return fputs("fut --causal: the program marked no frames (frameMark, or g.frame()): progress is counted in frames\n", stderr), 2;
    double virt = secs - owed, fps = virt > 0 ? frames / virt : 0;
    if (s == 0) fps0 = fps;
    char b[400];
    snprintf(b, sizeof b, "{\"type\":\"causal\",\"name\":\"%s\",\"speedup\":%g,\"calls\":%llu,\"frames\":%llu,\"seconds\":%.6f,\"virtual\":%.6f,\"fps\":%.3f,\"gain\":%.4f}\n",
             causalName.c_str(), s * 100, (unsigned long long)calls, (unsigned long long)frames, secs, virt, fps, fps0 > 0 ? fps / fps0 - 1 : 0);
    recs += b;
  }
  if (!(std::ofstream(out) << first + recs)) return fprintf(stderr, "fut: cannot write %s\n", out.c_str()), 2;
  return 0;
}
// fut perf [--json] [--check] file.fut [args...]: what the program does in its hot code that it shouldn't, each
// finding with a code (fut explain hot-alloc: its rule and fix). Two runs: the counts pass (each function's calls and
// loop iterations, each allocation site), then one as the program runs unprofiled, where the optimizing tier notes
// what its code still does (gen_ir.h optNotes: by line, where it may allocate, arithmetic on values of unknown
// types; compile.cpp: checks that kept failing, functions it couldn't optimize). Hot: a function with 1% or more of
// the steps (calls and iterations), an allocation site with 1% or more of the allocations (and 1000 or more).
// --check: exit status 1 if there are any (CI).
static std::string unq(const std::string& raw) {  // a JSON string's text
  if (raw.size() < 2 || raw[0] != '"') return raw;
  std::string o;
  for (size_t i = 1; i + 1 < raw.size(); i++) o += raw[i] == '\\' && i + 2 < raw.size() ? raw[++i] : raw[i];
  return o;
}
static int perfCommand(bool json, bool check, const std::vector<std::string>& rest) {
  std::string tmp = "/tmp/fut-perf-" + std::to_string(getpid()), counts, wall;
  std::vector<std::string> a = {"--pass", "counts"};
  a.insert(a.end(), rest.begin(), rest.end());
  if (int st = profileChild(a, tmp, true, counts, "fut perf")) return fprintf(stderr, "fut perf: the counting run failed\n"), st;
  a[1] = "wall";
  if (int st = profileChild(a, tmp, true, wall, "fut perf")) return fprintf(stderr, "fut perf: the second run failed\n"), st;
  struct Fn { std::string file, name; int line = 0, end = 0; uint64_t steps = 0, calls = 0, iters = 0; };
  std::vector<Fn> fns;
  struct Site { std::string file, name, kind; int line; uint64_t count, survived; };
  std::vector<Site> sites;
  uint64_t steps = 0, allocs = 0;
  std::istringstream ci(counts);
  for (std::string l; std::getline(ci, l);) {
    Flat f = flatJson(l);
    std::string t = field(f, "type");
    auto n = [&](const char* k) { return strtoull(field(f, k).c_str(), nullptr, 10); };
    if (t == "\"profile\"") allocs = n("allocs");
    else if (t == "\"fn\"") {
      Fn x{unq(field(f, "file")), unq(field(f, "name")), (int)n("line"), (int)n("end"), n("calls") + n("iters"), n("calls"), n("iters")};
      steps += x.steps, fns.push_back(x);
    } else if (t == "\"allocsite\"")
      sites.push_back({unq(field(f, "file")), unq(field(f, "name")), unq(field(f, "kind")), (int)n("line"), n("count"), n("survived")});
  }
  using At = std::pair<std::string, int>;  // file, line
  std::set<At> code, alloc;
  std::map<At, std::set<std::string>> generic;
  std::map<std::string, std::string> unopt;  // function -> why
  std::map<std::string, std::pair<uint64_t, unsigned>> slow;  // function -> calls of its tier-1 body once hot, the arguments its optimized code took to be numbers
  struct Deopt { std::string file, name, in; int line, again; unsigned shape; };
  std::vector<Deopt> deopts;
  std::istringstream wi(wall);
  for (std::string l; std::getline(wi, l);) {
    Flat f = flatJson(l);
    std::string t = field(f, "type");
    At at{unq(field(f, "file")), atoi(field(f, "line").c_str())};
    if (t == "\"opt\"") {
      std::string w = unq(field(f, "what"));
      (w == "code" ? code : alloc).insert(at);
      if (w == "generic") generic[at].insert(unq(field(f, "op")));
    } else if (t == "\"unopt\"") { std::string w = unq(field(f, "why")); unopt[unq(field(f, "name"))] = field(f, "tier1") == "true" ? "it stays in tier 1" : w.starts_with("opt: ") ? "it has " + w.substr(5) : w; }
    else if (t == "\"slowcalls\"" && field(f, "none") != "true") slow[unq(field(f, "name"))] = {strtoull(field(f, "n").c_str(), nullptr, 10), (unsigned)atoi(field(f, "spec").c_str())};
    else if (t == "\"deopt\"") deopts.push_back({at.first, unq(field(f, "name")), unq(field(f, "in")), at.second, atoi(field(f, "again").c_str()), (unsigned)atoi(field(f, "shape").c_str())});
  }
  auto hot = [&](const Fn& f) { return f.steps * 100 >= steps && f.steps >= 1000; };
  auto fnAt = [&](const std::string& file, int line) -> const Fn* {  // the innermost function whose lines hold it
    const Fn* best = nullptr;
    for (auto& f : fns) if (f.file == file && f.line <= line && line <= f.end && (!best || f.line > best->line)) best = &f;
    return best;
  };
  auto named = [&](const std::string& name) -> const Fn* { for (auto& f : fns) if (f.name == name) return &f; return nullptr; };
  auto steps_ = [](const Fn* f) { return f ? "(" + std::to_string(f->calls) + " calls, " + std::to_string(f->iters) + " iterations)" : std::string(); };
  struct Finding { const char* code; std::string file; int line; double weight; std::string msg; };
  std::vector<Finding> out;
  uint64_t minAllocs = std::max<uint64_t>(1000, allocs / 100);
  std::string mainFile = rest[0];
  auto skipped = [&](const Fn* f) { auto it = f ? slow.find(f->name) : slow.end(); return it != slow.end() && it->second.first * 10 >= f->calls; };
  for (auto& s : sites) {
    if (s.count < minAllocs) continue;
    if (s.file.empty()) s.file = mainFile;  // (the program's top level: no function ran)
    At at{s.file, s.line};
    bool optimized = code.count(at) && !skipped(named(s.name));
    if (optimized && !alloc.count(at)) continue;  // (the optimizing tier's code makes none here)
    char pct[32];
    snprintf(pct, sizeof pct, "%.0f%%", 100.0 * s.count / std::max<uint64_t>(allocs, 1));
    out.push_back({"hot-alloc", s.file, s.line, (double)s.count, std::to_string(s.count) + " " + s.kind + " made here, in " + s.name + " (" + pct + " of all allocations), " +
                   std::to_string(s.survived) + " lived through a collection" +
                   (optimized ? "" : code.count(at) ? "; most calls ran its unoptimized code" : s.name == "(top)" ? "; the top level isn't optimized: move the loop into a function" : "; this line never ran optimized")});
  }
  for (auto& [at, ops] : generic) {
    const Fn* f = fnAt(at.first, at.second);
    if (!f || !hot(*f)) continue;
    std::string o;
    for (auto& op : ops) o += (o.empty() ? "`" : ", `") + op + "`";
    out.push_back({"hot-generic", at.first, at.second, (double)f->steps, o + " on values not always numbers: a call into the runtime each time, in " + f->name + " " + steps_(f)});
  }
  std::set<std::tuple<std::string, int, std::string>> said;
  for (auto& d : deopts) {
    if (!said.insert({d.file, d.line, d.in}).second) continue;
    const Fn* f = named(d.in);
    auto shape = [](unsigned s) { return s == 1 ? std::string("a number") : s >= 2 && s <= 4 ? "an f32s of " + std::to_string(s) : s == 15 ? std::string("of mixed types") : std::string(); };
    std::string why = shape(d.shape & 15).empty() ? "" : "; its operand was " + shape(d.shape & 15) + (shape(d.shape >> 4).empty() ? "" : " and " + shape(d.shape >> 4));
    out.push_back({"hot-deopt", d.file, d.line, f ? (double)f->steps : 0, "the optimized code for " + d.in + (d.name != d.in ? " (" + d.name + ", inlined there)" : "") + " kept failing a check here and was compiled again" + why + " " + steps_(f)});
  }
  for (auto& [name, n] : slow) {
    const Fn* f = named(name);
    if (!f || !hot(*f) || !skipped(f) || unopt.count(name)) continue;
    out.push_back({"hot-unoptimized", f->file, f->line, (double)f->steps, name + "'s optimized code is passed over on " + std::to_string(n.first) + " of its " +
                   std::to_string(f->calls) + " calls: it was compiled for " + (n.second ? "numbers as the arguments that were numbers then" : "the arguments it was called with first") +
                   ", and these calls pass something else"});
  }
  for (auto& [name, why] : unopt) {
    const Fn* f = named(name);
    if (!f || !hot(*f)) continue;
    out.push_back({"hot-unoptimized", f->file, f->line, (double)f->steps, name + " isn't optimized: " + why + " " + steps_(f)});
  }
  static const std::map<std::string, int> order = {{"hot-unoptimized", 0}, {"hot-alloc", 1}, {"hot-deopt", 2}, {"hot-generic", 3}};
  std::stable_sort(out.begin(), out.end(), [](auto& x, auto& y) { return order.at(x.code) != order.at(y.code) ? order.at(x.code) < order.at(y.code) : x.weight > y.weight; });
  char cwd[PATH_MAX];
  std::string here = getcwd(cwd, sizeof cwd) ? std::string(cwd) + "/" : "";
  auto shown = [&](const std::string& f) { return !here.empty() && f.starts_with(here) ? f.substr(here.size()) : f; };
  if (json) {
    for (auto& x : out)
      printf("{\"type\":\"finding\",\"code\":\"%s\",\"file\":%s,\"line\":%d,\"weight\":%.0f,\"message\":%s}\n", x.code, quoteJson(x.file).c_str(), x.line, x.weight, quoteJson(x.msg).c_str());
    printf("{\"type\":\"perf\",\"findings\":%zu,\"steps\":%llu,\"allocs\":%llu}\n", out.size(), (unsigned long long)steps, (unsigned long long)allocs);
  } else {
    for (auto& x : out) printf("%s:%d: %s [%s]\n", shown(x.file).c_str(), x.line, x.msg.c_str(), x.code);
    printf(out.empty() ? "nothing found in hot code (%llu steps, %llu allocations)\n" : "%zu in hot code: fut explain <code> for the rule and fix\n",
           out.empty() ? (unsigned long long)steps : (unsigned long long)out.size(), (unsigned long long)allocs);
  }
  return check && !out.empty() ? 1 : 0;
}
// fut --profile out --gpu-ablate fragment,quarter f.fut: the program as it is, then with std/gpu's render pipelines
// shading nothing (fragment) or the frame's draws covering a quarter of it (quarter); out gets the first run's
// report, then {"type":"gpuAblation"} for each: frame times (and the GPU's, where it times passes) with and without
static std::string gpuAblateModes;
static int gpuAblateRuns(const std::string& out, const std::vector<std::string>& rest) {
  std::vector<std::string> modes = {""};
  for (size_t i = 0; i < gpuAblateModes.size();) {
    size_t j = gpuAblateModes.find(',', i);
    if (j == std::string::npos) j = gpuAblateModes.size();
    std::string m = gpuAblateModes.substr(i, j - i);
    if (m != "fragment" && m != "quarter") return fprintf(stderr, "fut --gpu-ablate: fragment or quarter, not %s\n", m.c_str()), 2;
    modes.push_back(m), i = j + 1;
  }
  std::string first, recs;
  double p50[2] = {}, p95[2] = {}, gpu[2] = {}, secs[2] = {};
  for (size_t k = 0; k < modes.size(); k++) {
    std::vector<std::string> a = {"--pass", "wall"};
    a.insert(a.end(), rest.begin(), rest.end());
    if (k) setenv("FUT_GPU_ABLATE", modes[k].c_str(), 1);
    std::string text;
    int st = profileChild(a, out, k > 0, text, "fut --gpu-ablate");
    unsetenv("FUT_GPU_ABLATE");
    if (st) return fprintf(stderr, "fut --gpu-ablate: the run %s failed\n", k ? modes[k].c_str() : "as it is"), st;
    int i = k ? 1 : 0;
    gpu[i] = -1;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
      Flat f = flatJson(l);
      std::string t = field(f, "type");
      if (t == "\"profile\"") secs[i] = atof(field(f, "seconds").c_str());
      else if (t == "\"frames\"") {
        Flat ms = flatJson(field(f, "ms"));
        p50[i] = atof(field(ms, "p50").c_str()), p95[i] = atof(field(ms, "p95").c_str());
      } else if (t == "\"gpuFrames\"") gpu[i] = atof(field(flatJson(field(f, "us")), "p50").c_str()) / 1000;
    }
    if (!k) {
      first = text;
      continue;
    }
    char b[500];
    snprintf(b, sizeof b, "{\"type\":\"gpuAblation\",\"mode\":\"%s\",\"seconds\":[%.6f,%.6f],\"frameP50\":[%.3f,%.3f],\"frameP95\":[%.3f,%.3f],\"gpuP50\":[%.3f,%.3f],\"saved\":%.4f}\n",
             modes[k].c_str(), secs[0], secs[1], p50[0], p50[1], p95[0], p95[1], gpu[0], gpu[1], p50[0] > 0 ? (p50[0] - p50[1]) / p50[0] : 0);
    recs += b;
  }
  if (!(std::ofstream(out) << first + recs)) return fprintf(stderr, "fut: cannot write %s\n", out.c_str()), 2;
  return 0;
}
static int profilePasses(const std::vector<std::string>& passes, int repeat, const std::string& out, const std::vector<std::string>& rest) {
  char exe[PATH_MAX];
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n)) return fputs("fut --passes: where is this binary?\n", stderr), 2;
  std::string all, state0;
  int status = 0;
  for (auto& p : passes) {
    std::vector<std::string> reports;
    for (int k = 0; k < (p == "samples" ? repeat : 1); k++) {
      std::string tmp = out + ".pass";
      std::vector<std::string> a = {exe, "--profile", tmp, "--pass", p};
      if (p == "time") a.push_back("--time"), a.push_back(profileTimeNames);
      a.insert(a.end(), rest.begin(), rest.end());
      std::vector<char*> av;
      for (auto& x : a) av.push_back(x.data());
      av.push_back(nullptr);
      pid_t pid;
      posix_spawn_file_actions_t fa;
      posix_spawn_file_actions_init(&fa);
      if (!all.empty() || k) posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);  // (its output: the first run's)
      int e = posix_spawn(&pid, exe, &fa, nullptr, av.data(), environ);
      posix_spawn_file_actions_destroy(&fa);
      if (e) return errno = e, perror("fut --passes"), 2;
      int st;
      while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return perror("fut --passes"), 2;
      std::ifstream in(tmp);
      std::string text((std::istreambuf_iterator<char>(in)), {});
      unlink(tmp.c_str());
      if (text.empty()) return fprintf(stderr, "fut --passes: the %s pass wrote no profile (exit status %d)\n", p.c_str(), WIFEXITED(st) ? WEXITSTATUS(st) : -1), 1;
      reports.push_back(text);
    }
    std::string rep = reports.size() > 1 ? mergeSamples(reports) : reports[0];
    for (auto& r : reports) {
      std::string state = field(flatJson(r.substr(0, r.find('\n'))), "state");
      if (state0.empty()) state0 = state;
      else if (state != state0)
        fprintf(stderr, "fut --passes: the %s pass ended in another state (%s, not %s): it didn't do what the others did\n", p.c_str(), state.c_str(), state0.c_str()), status = 1;
    }
    all += rep;
  }
  if (!(std::ofstream(out) << all)) return fprintf(stderr, "fut: cannot write %s\n", out.c_str()), 2;
  return status;
}
int main(int argc, char** argv) {
  onCrash();
  findStd();
  if (argc > 1 && (std::string_view(argv[1]) == "check" || std::string_view(argv[1]) == "refs"))
    return inspectCommand(argc, argv, std::string_view(argv[1]) == "refs");
  if (argc > 1 && std::string(argv[1]) == "explain") return explain(argc > 2 ? argv[2] : nullptr);  // an error code's rule and fix
  if (argc > 1 && std::string(argv[1]) == "perf") {  // fut perf [--json] [--check] file.fut [args...]: bad patterns in hot code
    bool json = false, check = false;
    int i = 2;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++)
      if (std::string(argv[i]) == "--json") json = true;
      else if (std::string(argv[i]) == "--check") check = true;
      else return fprintf(stderr, "fut perf: unknown option %s\n", argv[i]), 2;
    if (i >= argc) return fputs("usage: fut perf [--json] [--check] file.fut [args...]\n", stderr), 2;
    return perfCommand(json, check, std::vector<std::string>(argv + i, argv + argc));
  }
  if (argc > 1 && std::string(argv[1]) == "worker") return workerCommand(argc, argv);
  if (argc > 1 && std::string(argv[1]) == "init") return initCommand(argc, argv);
  if (argc > 1 && std::string(argv[1]) == "profile" && argc == 6 && std::string(argv[2]) == "import" && std::string(argv[4]) == "-o")
    return profileImport(argv[3], argv[5]);  // fut profile import x.cpuprofile -o out.prof
  if (argc > 1 && std::string(argv[1]) == "profile") {  // fut profile diff a.prof b.prof [--json]
    bool json = argc > 5 && std::string(argv[5]) == "--json";
    if (argc < 5 || std::string(argv[2]) != "diff" || (argc > 5 && !json)) return fputs("usage: fut profile diff a.prof b.prof [--json]\n       fut profile import x.cpuprofile -o out.prof\n", stderr), 2;
    return profileDiff(argv[3], argv[4], json);
  }
  if (argc > 1 && std::string(argv[1]) == "bundle") return bundleCommand(argc, argv);
  bool watch = false, asmMode = false, testMode = argc > 1 && std::string(argv[1]) == "test";
  bool apiMode = argc > 1 && std::string(argv[1]) == "api", apiCheck = false;
  bool mapMode = argc > 1 && std::string(argv[1]) == "map", mapPub = false, mapJson = false, mapEffects = false;
  std::string mapOnly;
  long mapBudget = 64000;  // tokens: past it, fut map shows less (top-level declarations, files, packages)
  TestRun topts;
  std::vector<std::string> testFiles;
  std::string replayLog, savePatch, runPatch, publishDir, profilePath;
  int profilePassWanted = PASS_COUNTS, profileRepeat = 1;
  std::vector<std::string> profilePassList, passArgs;  // --passes; and the arguments each pass gets besides
  bool record = false;
  static double keepIfSlower = 0;  // a player's session: its log and profile kept only if a frame took this many ms
  const char* usage = "usage: fut [-w | -v | --asm | --isolates n | --seed n | --threads n | --record log | --replay log | --profile out [--pass counts|samples|wall | --time f,g] [--passes p,q --repeat n]] [--warm run.prof] [--keep-if-slower ms] [--ablate f] [--causal f [--speedups 0,25,..]] [--gpu-ablate fragment,quarter] [file.fut]   (no file: REPL)\n"
                      "       fut --save-patch out file.fut   (the program compiled: this binary runs it with fut --patch out)\n"
                      "       fut bundle [-o App.app] file.fut   (a macOS app that runs it without its sources)\n"
                      "       fut --publish dir file.fut   (a patch in dir each time it changes: fut-run dir follows them)\n"
                      "       fut test [--changed] [--json] [--filter text] [--timeout s] [--jobs n] [--isolates n] [--seed n] file.fut...\n"
                      "       fut check file.fut\n       fut refs file.fut Class.field [--writes]\n       fut init [dir]   (a new package)\n       fut api [--check] file.fut\n       fut map [--pub] [--json] [--effects] [--gpu] [--profile run.prof] [--budget n] file.fut [name...]\n       fut explain [code]\n       fut perf [--json] [--check] file.fut\n       fut profile diff a.prof b.prof [--json]\n       fut profile import x.cpuprofile -o out.prof\n"
                      "       fut fmt [--check] [--stdin] [file.fut | dir ...]\n"
                      "       fut lsp   (language server over stdio)\n       fut worker build ...   (Cloudflare Workers: node web/worker.mjs)\n";
  if (argc > 1 && std::string_view(argv[1]) == "fmt") return fmtCommand(argc - 2, argv + 2);
  if (argc > 1 && std::string_view(argv[1]) == "lsp") return argc == 2 ? lspCommand() : (fputs(usage, stderr), 2);
  for (int i = 1 + (testMode || apiMode || mapMode); i < argc; i++) {
    std::string a = argv[i];
    if (mapMode) {
      if (a == "--pub") mapPub = true;
      else if (a == "--json") mapJson = true;
      else if (a == "--effects") mapEffects = true;
      else if (a == "--gpu") gpuFitWanted = true;
      else if (a == "--profile" && i + 1 < argc) {
        if (!mapProfile(argv[++i])) return fprintf(stderr, "fut map: can't read the profile %s\n", argv[i]), 2;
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
      if (!seedProfile(argv[++i])) return fprintf(stderr, "fut: can't read the profile %s\n", argv[i]), 2;
    }
    else if (a == "--pass" && i + 1 < argc && !testMode) {  // what --profile measures: counts (exact), samples (time)
      std::string p = argv[++i];
      if (p == "counts") profilePassWanted = PASS_COUNTS;
      else if (p == "samples") profilePassWanted = PASS_SAMPLES;
      else if (p == "wall") profilePassWanted = PASS_WALL;
      else if (p == "time") profilePassWanted = PASS_TIME;
      else return fprintf(stderr, "fut: --pass counts, samples, wall or time, not %s\n", p.c_str()), 2;
    } else if (a == "--evidence" && i + 1 < argc && !testMode) evidenceName = argv[++i];
    else if (a == "--ablate" && i + 1 < argc && !testMode) ablateName = argv[++i];
    else if (a == "--causal" && i + 1 < argc && !testMode) causalName = argv[++i];
    else if (a == "--causal-as" && i + 1 < argc && !testMode) causalSpeedup = atof(argv[++i]);
    else if (a == "--speedups" && i + 1 < argc && !testMode) causalSpeedups = argv[++i];
    else if (a == "--gpu-ablate" && i + 1 < argc && !testMode) gpuAblateModes = argv[++i];
    else if (a == "--ablate-as" && i + 1 < argc && !testMode) ablateAs = atoi(argv[++i]);
    else if (a == "--ablate-file" && i + 1 < argc && !testMode) ablateFile = argv[++i];
    else if (a == "--evidence-as" && i + 1 < argc && !testMode) evidenceAs = atoi(argv[++i]), evidenceChild = noTier = true;  // (every call of f checked: tier 2 would inline it)
    else if (a == "--time" && i + 1 < argc && !testMode) {  // --pass time: these functions
      profileTime(profileTimeNames = argv[++i]), profilePassWanted = PASS_TIME;
    } else if (a == "--passes" && i + 1 < argc && !testMode) {
      std::stringstream ps(argv[++i]);
      for (std::string p; std::getline(ps, p, ',');)
        if (p == "counts" || p == "samples" || p == "wall" || p == "time") profilePassList.push_back(p);
        else return fprintf(stderr, "fut: --passes takes counts, samples, wall and time, not %s\n", p.c_str()), 2;
    } else if (a == "--repeat" && i + 1 < argc && atoi(argv[i + 1]) > 0 && !testMode) profileRepeat = atoi(argv[++i]);
    else if (a == "-w" && !testMode) watch = verbose = true;
    else if (a == "-v") verbose = true;
    else if (a == "--asm") asmMode = true;
    else if (a == "--" && !testMode && !path.empty()) { programArgs.assign(argv + i + 1, argv + argc); break; }
    else if (a[0] == '-') return fputs(usage, stderr), 2;
    else if (!testMode && !apiMode && !mapMode && !path.empty()) { programArgs.assign(argv + i, argv + argc); break; }  // args()
    else {
      path = a;
      if (testMode) testFiles.push_back(path);
    }
  }
  if (testMode && !isolateSeed) isolateSeed = 1;
  if (!ablateName.empty() && ablateAs < 0) {  // two runs, f's results kept and returned (ablateRuns)
    if (profilePath.empty() || replayLog.empty() || record)
      return fputs("fut: --ablate f runs the program twice: give --profile out and --replay log (only a replay does the same work again)\n", stderr), 2;
    std::vector<std::string> rest;
    for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      if ((a == "--profile" || a == "--pass" || a == "--ablate") && i + 1 < argc) i++;
      else rest.push_back(a);
    }
    return ablateRuns(profilePath, rest);
  }
  if (!gpuAblateModes.empty()) {  // the program as it is, then each mode (gpuAblateRuns)
    if (profilePath.empty() || record) return fputs("fut: --gpu-ablate fragment,quarter runs the program once for each: give --profile out\n", stderr), 2;
    std::vector<std::string> rest;
    for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      if ((a == "--profile" || a == "--pass" || a == "--gpu-ablate") && i + 1 < argc) i++;
      else rest.push_back(a);
    }
    return gpuAblateRuns(profilePath, rest);
  }
  if (!causalName.empty() && causalSpeedup < 0) {  // a run for each speedup (causalRuns)
    if (profilePath.empty() || record) return fputs("fut: --causal f runs the program once for each speedup: give --profile out\n", stderr), 2;
    std::vector<std::string> rest;
    for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      if ((a == "--profile" || a == "--pass" || a == "--causal" || a == "--speedups") && i + 1 < argc) i++;
      else rest.push_back(a);
    }
    return causalRuns(profilePath, rest);
  }
  if (ablateAs >= 0) {  // a run of ablateRuns': keep f's results, or return them
    static std::string kept = ablateFile;
    if (ablateAs == 0) atexit([] { std::ofstream(kept, std::ios::binary) << ablateDump(); });
    else if (std::string s; !readFile(kept, s) || !ablateLoad(s)) return fprintf(stderr, "fut --ablate: can't read %s's kept results\n", ablateName.c_str()), 2;
  }
  if (!evidenceName.empty() && !evidenceChild) {  // two runs, f's results and f32's (evidenceRuns)
    if (profilePath.empty() || replayLog.empty() || record)
      return fputs("fut: --evidence f runs the program twice: give --profile out and --replay log (only a replay does the same work again)\n", stderr), 2;
    std::vector<std::string> rest;
    for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      if ((a == "--profile" || a == "--pass" || a == "--evidence") && i + 1 < argc) i++;
      else rest.push_back(a);
    }
    return evidenceRuns(profilePath, rest);
  }
  if (!profilePassList.empty()) {  // several passes, each a run of its own (profilePasses)
    if (std::count(profilePassList.begin(), profilePassList.end(), "time") && profileTimeNames.empty())
      return fputs("fut: --passes ...,time times the functions --time f,g names\n", stderr), 2;
    if (profilePath.empty() || replayLog.empty() || record)
      return fputs("fut: --passes runs the program once per pass: give --profile out and --replay log (only a replay does the same work again)\n", stderr), 2;
    for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      if ((a == "--profile" || a == "--pass" || a == "--passes" || a == "--repeat" || a == "--time") && i + 1 < argc) i++;
      else passArgs.push_back(a);
    }
    return profilePasses(profilePassList, profileRepeat, profilePath, passArgs);
  }
  if (testFiles.size() > 1) {
    int result = 0;
    for (auto& file : testFiles) {
      fflush(nullptr);
      pid_t child = fork();
      if (child < 0) return perror("fut test: fork"), 2;
      if (!child) {
        path = file;
        rtInit();
        int status = runTests(topts);
        fflush(nullptr);
        _exit(status);
      }
      int status;
      while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return perror("fut test: waitpid"), 2;
      result = std::max(result, WIFEXITED(status) ? WEXITSTATUS(status) : 2);
    }
    return result;
  }
  if (!publishDir.empty()) {
    if (path.empty() || watch || asmMode || topts.isolates || !replayLog.empty() || !savePatch.empty() || !runPatch.empty())
      return fputs("fut: --publish dir file.fut (alone)\n", stderr), 2;
    return publish(publishDir, argv);
  }
  // --save-patch out: compile the program into a patch, which --patch runs without its sources (this binary only)
  if ((!savePatch.empty() || !runPatch.empty()) && (watch || asmMode || topts.isolates || !replayLog.empty() || (savePatch.empty() ? !path.empty() : path.empty() || !runPatch.empty())))
    return fputs("fut: --save-patch out file.fut, or --patch file (no -w, --asm, --isolates, --record or --replay)\n", stderr), 2;
  if (!savePatch.empty() || !runPatch.empty()) {
    if (!runPatch.empty()) return patchRun(runPatch, argv);
    patchLayout(), rtInit(), patchBegin();
    watched = {path};
    Compiled c = load(false);
    if (!c.chunk) return 1;
    if (!patchSave(savePatch, c)) return fprintf(stderr, "fut: cannot write %s\n", savePatch.c_str()), 1;
    return 0;
  }
  if (watch) isolateSeed = 0;  // -w: a reload stops pool isolates at their polls (seeded ones share the main thread)  // a test's isolates interleave the same way every run
  rtInit();
  if ((testMode || apiMode || mapMode) && path.empty()) return fputs(usage, stderr), 2;
  if (mapMode) return mapCommand(mapPub, mapJson, mapEffects, mapBudget, mapOnly);
  if (testMode) return runTests(topts);
  if (apiMode) return apiCommand(apiCheck);
  if (path.empty()) return repl();
  if (!replayLog.empty() && (watch || topts.isolates)) return fputs("fut: --record and --replay run one isolate, without -w\n", stderr), 2;
  if (keepIfSlower > 0 && (profilePath.empty() || !record))
    return fputs("fut: --keep-if-slower ms keeps a session's --record log and --profile only if a frame was that slow: give both\n", stderr), 2;
  if (!replayLog.empty() && !replayStart(replayLog.c_str(), record)) return 2;
  if (profilePassWanted == PASS_TIME && !profileWants("") && profilePath.empty()) return fputs("fut: --time f,g times those functions for --profile out\n", stderr), 2;
  if (!profilePath.empty()) {  // exact counts per function (profile.cpp), written as the program exits, however it exits
    static std::string out = profilePath;
    if (!std::ofstream(out)) return fprintf(stderr, "fut: cannot write %s\n", out.c_str()), 2;
    profileStart(profilePassWanted, 0);
    atexit([] {
      if (keepIfSlower > 0 && profileSlowestFrame() < keepIfSlower) return recordDrop(), (void)remove(out.c_str());
      std::ofstream(out) << profileReport();
    });
  }
  if (asmMode) return dumpAsm();
  watched = {path};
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
    fputs("[fut] waiting for changes...\n", stderr);
    waitChange();
    if ((c = load(loaded)).chunk) loaded = true, st = start(c);
  }
  fflush(stdout);
  return st ? 1 : 0;
}
