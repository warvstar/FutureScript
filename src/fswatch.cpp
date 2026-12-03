// Watching a directory tree for changes (watchFiles, fileChanges: src/serve.cpp), with macOS's FSEvents. FSEvents
// runs on libdispatch, which a forked process (wika test's) can't start, so the watching is a process of its own,
// this binary again (wika --watch-files dir, fsWatchRun): it writes each changed path as a line. Apart from serve.cpp
// because CoreServices' names clash with wika.h's.
#include <CoreServices/CoreServices.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

// ---- the watching process ----
namespace {
std::string watchReal, watchGiven;  // the directory as FSEvents names it (links resolved), and as it was asked for
void onEvents(ConstFSEventStreamRef, void*, size_t n, void* paths, const FSEventStreamEventFlags*, const FSEventStreamEventId*) {
  std::string out;
  for (size_t i = 0; i < n; i++) {
    std::string p = ((char**)paths)[i];
    if (p.compare(0, watchReal.size(), watchReal) == 0 && (p.size() == watchReal.size() || p[watchReal.size()] == '/')) {
      if (p.size() <= watchReal.size() + 1) continue;  // the directory itself
      p = watchGiven + p.substr(watchReal.size());
    }
    if (p.find('\n') == std::string::npos) out += p + "\n";
  }
  for (std::string_view s = out; !s.empty();) {
    ssize_t k = write(1, s.data(), s.size());
    if (k <= 0) _exit(0);  // (the program has gone)
    s.remove_prefix((size_t)k);
  }
}
}  // namespace

// wika --watch-files dir: "ready\n" (or "!why\n" and status 1), then the paths that change, a line each, until stdin
// closes (the program that started it has gone)
int fsWatchRun(const char* dir) {
  signal(SIGPIPE, SIG_IGN);
  char r[PATH_MAX];
  if (!realpath(dir, r)) return dprintf(1, "!%s\n", strerror(errno)), 1;
  struct stat st;
  if (stat(r, &st) || !S_ISDIR(st.st_mode)) return dprintf(1, "!not a directory\n"), 1;
  watchReal = r, watchGiven = dir;
  while (watchGiven.size() > 1 && watchGiven.back() == '/') watchGiven.pop_back();
  // CoreServices is loaded here, in this process only: linked, it would load into every wika process at its start.
  void* cs = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
  auto fn = [&](const char* name) { return cs ? dlsym(cs, name) : nullptr; };
  auto stringCreate = (decltype(&CFStringCreateWithCString))fn("CFStringCreateWithCString");
  auto arrayCreate = (decltype(&CFArrayCreate))fn("CFArrayCreate");
  auto callbacks = (const CFArrayCallBacks*)fn("kCFTypeArrayCallBacks");
  auto streamCreate = (decltype(&FSEventStreamCreate))fn("FSEventStreamCreate");
  auto setQueue = (decltype(&FSEventStreamSetDispatchQueue))fn("FSEventStreamSetDispatchQueue");
  auto start = (decltype(&FSEventStreamStart))fn("FSEventStreamStart");
  auto flush = (decltype(&FSEventStreamFlushSync))fn("FSEventStreamFlushSync");
  if (!stringCreate || !arrayCreate || !callbacks || !streamCreate || !setQueue || !start || !flush) return dprintf(1, "!could not load CoreServices\n"), 1;
  CFStringRef p = stringCreate(nullptr, r, kCFStringEncodingUTF8);
  CFArrayRef a = arrayCreate(nullptr, (const void**)&p, 1, callbacks);
  // 50 ms: the changes in that time come together (an editor's save can be several writes: truncate, then write)
  FSEventStreamRef s = streamCreate(nullptr, onEvents, nullptr, a, kFSEventStreamEventIdSinceNow, 0.05,
                                    kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer);
  setQueue(s, dispatch_queue_create("wika.watchFiles", nullptr));
  if (!start(s)) return dprintf(1, "!FSEvents would not start\n"), 1;
  flush(s);
  if (write(1, "ready\n", 6) != 6) return 0;
  char b[256];
  while (read(0, b, sizeof b) > 0) {}
  return 0;
}

// ---- the program's side ----
struct FsWatch {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::string> changed;  // since the last fsWatchNext, each once, in the order they came
  bool stopped = false;
  pid_t pid = -1;
  int in = -1, out = -1;  // the process's stdin (closed: it ends) and stdout
};

static void readChanges(FsWatch* w) {
  std::string buf;
  char b[65536];
  for (;;) {
    ssize_t k = read(w->out, b, sizeof b);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) break;
    buf.append(b, (size_t)k);
    std::lock_guard<std::mutex> l(w->mu);
    if (w->stopped) continue;  // (unwatchFiles: the rest is dropped)
    for (size_t e; (e = buf.find('\n')) != std::string::npos; buf.erase(0, e + 1)) {
      std::string p = buf.substr(0, e);
      bool seen = false;
      for (auto& c : w->changed) seen = seen || c == p;
      if (!seen) w->changed.push_back(p);
    }
    w->cv.notify_all();
  }
  close(w->out);
  int st;
  while (waitpid(w->pid, &st, 0) < 0 && errno == EINTR) {}
  std::lock_guard<std::mutex> l(w->mu);
  w->stopped = true, w->cv.notify_all();
}

FsWatch* fsWatchStart(const std::string& dir, std::string& why) {
  char exe[PATH_MAX];
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n)) return why = "where is this binary?", nullptr;
  int in[2], out[2];
  if (pipe(in)) return why = strerror(errno), nullptr;
  if (pipe(out)) return close(in[0]), close(in[1]), why = strerror(errno), nullptr;
  fcntl(in[1], F_SETFD, FD_CLOEXEC), fcntl(out[0], F_SETFD, FD_CLOEXEC);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, in[0], 0), posix_spawn_file_actions_adddup2(&fa, out[1], 1);
  const char* argv[] = {exe, "--watch-files", dir.c_str(), nullptr};
  pid_t pid;
  int e = posix_spawn(&pid, exe, &fa, nullptr, (char* const*)argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(in[0]), close(out[1]);
  if (e) return close(in[1]), close(out[0]), why = strerror(e), nullptr;
  std::string first;  // "ready", or "!why"
  for (char c; first.size() < 4096;) {
    ssize_t k = read(out[0], &c, 1);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0 || c == '\n') break;
    first += c;
  }
  if (first != "ready") {
    close(in[1]), close(out[0]);
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return why = first.size() > 1 && first[0] == '!' ? first.substr(1) : "the watching process failed", nullptr;
  }
  auto* w = new FsWatch;
  w->pid = pid, w->in = in[1], w->out = out[0];
  std::thread(readChanges, w).detach();
  return w;
}

// The paths changed since the last call (waiting for one); false once stopped, or when cancelled.
bool fsWatchNext(FsWatch* w, std::vector<std::string>& out, const std::atomic<bool>* cancel) {
  std::unique_lock<std::mutex> l(w->mu);
  for (;;) {
    if (!w->changed.empty()) return out.swap(w->changed), w->changed.clear(), true;
    if (w->stopped || (cancel && cancel->load())) return false;
    if (cancel) w->cv.wait_for(l, std::chrono::milliseconds(100));
    else w->cv.wait(l);
  }
}

void fsWatchWake(FsWatch* w) { std::lock_guard<std::mutex> l(w->mu); w->cv.notify_all(); }

// Stops watching (the process ends as its stdin closes); a waiting fsWatchNext returns false, as do later ones.
// (w stays: another thread may still be waiting on it.)
void fsWatchStop(FsWatch* w) {
  std::lock_guard<std::mutex> l(w->mu);
  if (w->in >= 0) close(w->in), w->in = -1;
  w->changed.clear(), w->stopped = true, w->cv.notify_all();
}
